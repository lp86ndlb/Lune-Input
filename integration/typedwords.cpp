#include "typedwords.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <fcitx-utils/utf8.h>
#include <rime/algo/syllabifier.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/table.h>
#include <rime/dict/user_dictionary.h>
#include <rime/engine.h>
#include <rime/filter.h>
#include <rime/gear/translator_commons.h>
#include <rime/language.h>
#include <rime/registry.h>
#include <rime/schema.h>
#include <rime/translation.h>

namespace {
using namespace rime;

an<Phrase> phraseOf(const an<Candidate>& candidate) {
    return As<Phrase>(Candidate::GetGenuineCandidate(candidate));
}

bool hanWord(const std::string& word, size_t& count) {
    count = 0;
    const char *end = word.data() + word.size();
    for (auto p = word.data(); p < end;) {
        uint32_t ch;
        p = fcitx::utf8::getNextChar(p, end, &ch);
        if (!((ch >= 0x3400 && ch <= 0x9fff) || (ch >= 0x20000 && ch <= 0x323af))) return false;
        ++count;
    }
    return count > 0;
}

// Keep native phrases intact. Their syllable spans drive cursor navigation,
// and their dictionary codes are what Rime and the personal model learn from.
an<Translation> prepend(CandidateList& front, const an<Translation>& source) {
    auto head = New<FifoTranslation>();
    for (auto& word : front) head->Append(word);
    auto result = New<UnionTranslation>();
    *result += head;
    *result += source;
    return result;
}

bool isAlias(const an<Candidate>& word) {
    auto phrase = phraseOf(word);
    return phrase && phrase->language() && phrase->language()->name() == "local_terms";
}

// The table may supply an exact literal prefix, although it adds untyped
// characters. Preserve the first complete native alternative in that case.
// After simplification, two visually identical forms (機器人學 and 机器人学)
// can also be resolved to the native phrase, even past a different homophone.
void preferTyped(CandidateList& front, const an<Translation>& source, const Segment& segment) {
    size_t chars = 0;
    if (!hanWord(front.front()->text(), chars)) return;
    bool compared = false;
    while (front.size() < 40 && !source->exhausted()) {
        auto next = source->Peek();
        if (!next || next->end() != segment.end) break;
        front.push_back(next);
        source->Next();
        auto word = phraseOf(next);
        if (!word || word->type() == "table" || word->type() == "completion" ||
            word->code().size() < 2 || word->spans().Count() == 0) continue;
        const auto& text = next->text();
        const auto& winner = front.front()->text();
        if (winner == text) {
            front.front() = next;
            front.pop_back();
            return;
        }
        if (compared || (word->type() == "sentence" && winner.compare(0, text.size(), text) != 0))
            continue;
        if (chars > word->code().size()) {
            std::rotate(front.begin(), front.end() - 1, front.end());
            return;
        }
        compared = true;
    }
}

class LearnedSyllables : public PhraseSyllabifier {
public:
    explicit LearnedSyllables(Spans spans) : spans_(std::move(spans)) {}
    Spans Syllabify(const Phrase*) override { return spans_; }
private:
    Spans spans_;
};

// Different partial syllables can consume the same letters. The DB returns a
// canonical sequence of syllable IDs, so recover a complete path for *that*
// sequence, preferring the longest valid spelling at each step.
bool spellingPath(const SyllableGraph& graph, const Code& code, std::vector<size_t>& stops) {
    std::vector<std::vector<bool>> failed(code.size(), std::vector<bool>(graph.input_length + 1));
    auto visit = [&](auto&& self, size_t depth, size_t pos) -> bool {
        if (depth == code.size()) return pos == graph.input_length;
        if (failed[depth][pos] || graph.input_length - pos < code.size() - depth) return false;
        auto start = graph.indices.find(pos);
        if (start != graph.indices.end()) {
            auto syllable = start->second.find(code[depth]);
            if (syllable != start->second.end()) {
                for (auto edge : syllable->second) {
                    if (self(self, depth + 1, edge->end_pos)) {
                        stops[depth] = edge->end_pos;
                        return true;
                    }
                }
            }
        }
        failed[depth][pos] = true;
        return false;
    };
    return visit(visit, 0, 0);
}

class LearnedPrefixes {
public:
    explicit LearnedPrefixes(const Ticket& ticket) : options_(ticket) {
        bool enabled = true;
        ticket.schema->config()->GetBool("translator/enable_user_dict", &enabled);
        if (!enabled) return;
        auto *users = UserDictionary::Require("user_dictionary");
        auto *dicts = Dictionary::Require("dictionary");
        if (!users || !dicts) return;
        dictionary_.reset(dicts->Create(ticket));
        users_.reset(users->Create(ticket));
        if (!users_ || !dictionary_ || !dictionary_->Load() || !users_->Load()) return;
        auto table = dictionary_->primary_table();
        users_->Attach(table, dictionary_->prism());
        language_ = std::make_unique<Language>(users_->name());
        for (uint32_t i = 0; i < table->metadata()->num_syllables; ++i) {
            auto syllable = table->GetSyllableById(i);
            for (size_t n = 1; n <= syllable.size(); ++n) {
                auto prefix = syllable.substr(0, n);
                prefixes_[prefix].push_back(i);
                if (n > 1 && n < syllable.size() && !isInitial(prefix)) partials_.insert(prefix);
            }
        }
    }

    // Query only pronunciations in the user's existing database. Keep the
    // normal spelling graph (and independent fuzzy settings) for all other words.
    CandidateList find(const std::string& input, const Segment& segment) const {
        CandidateList result;
        if (!language_ || input.size() < 3 || input.size() > 48 ||
            options_.IsUserDictDisabledFor(input) || !canContainPartial(input)) return result;
        SyllableGraph graph;
        graph.input_length = graph.interpreted_length = input.size();
        for (size_t i = input.size(); i-- > 0;) {
            for (size_t n = 1; n <= 6 && i + n <= input.size(); ++n) {
                auto it = prefixes_.find(input.substr(i, n));
                if (it == prefixes_.end()) break;
                size_t end = i + n;
                if (end < input.size() && input[end] == '\'') ++end;
                if (end < input.size() && !graph.indices.count(end)) continue;
                for (int id : it->second) {
                    auto& edge = graph.edges[i][end][id];
                    edge.end_pos = end;
                    // UserDictionary::Lookup only backtracks for normal or
                    // fuzzy edges. These edges are private to personal lookup,
                    // so enable that traversal without changing Rime's prism.
                    edge.type = kFuzzySpelling;
                    graph.indices[i][id].insert(graph.indices[i][id].begin(), &edge);
                }
            }
        }
        if (!graph.indices.count(0)) return result;
        auto matches = users_->Lookup(graph, 0, 12);
        if (!matches) return result;
        auto last = matches->find(input.size());
        if (last == matches->end()) return result;
        auto& entries = last->second;
        std::unordered_set<std::string> emitted;
        for (size_t i = 0; !entries.exhausted() && i < 128 && result.size() < 32; entries.Next(), ++i) {
            auto entry = entries.Peek();
            if (!entry || entry->code.size() < 2 || emitted.count(entry->text)) continue;
            std::vector<size_t> stops(entry->code.size());
            if (!spellingPath(graph, entry->code, stops)) continue;
            size_t pos = 0;
            bool hasPartial = false;
            Spans spans;
            std::string preedit;
            for (size_t j = 0; j < entry->code.size(); ++j) {
                const auto id = entry->code[j];
                const auto end = stops[j];
                auto typed = input.substr(pos, end - pos);
                if (typed.back() == '\'') typed.pop_back();
                if (partials_.count(typed) && typed != dictionary_->primary_table()->GetSyllableById(id))
                    hasPartial = true;
                spans.AddSpan(segment.start + pos, segment.start + end);
                if (!preedit.empty()) preedit += options_.delimiters().front();
                preedit += typed;
                pos = end;
            }
            if (!hasPartial) continue;
            emitted.insert(entry->text);
            entry->preedit = preedit;
            auto phrase = New<Phrase>(language_.get(), "user_phrase", segment.start, segment.end, entry);
            phrase->set_syllabifier(New<LearnedSyllables>(std::move(spans)));
            result.push_back(std::move(phrase));
        }
        return result;
    }
private:
    static bool isInitial(const std::string& prefix) {
        return prefix == "zh" || prefix == "ch" || prefix == "sh";
    }
    bool canContainPartial(const std::string& input) const {
        // The first two letters of a proper prefix are also a prefix. For
        // zh/ch/sh test the third letter, since the initial itself is native.
        for (size_t pos = 0; pos + 1 < input.size(); ++pos) {
            auto prefix = input.substr(pos, 2);
            if (isInitial(prefix) && pos + 2 < input.size()) prefix += input[pos + 2];
            if (partials_.count(prefix)) return true;
        }
        return false;
    }

    TranslatorOptions options_;
    std::unique_ptr<Dictionary> dictionary_;
    std::unique_ptr<UserDictionary> users_;
    std::unique_ptr<Language> language_;
    std::unordered_map<std::string, std::vector<int>> prefixes_;
    std::unordered_set<std::string> partials_;
};

// User-dictionary entries are stored in the native script. Insert them
// before simplification so partial and full spellings are displayed alike.
class LearnedWords : public Filter {
public:
    explicit LearnedWords(const Ticket& ticket) : Filter(ticket), learned_(Ticket(ticket.engine, "translator")) {}
    bool AppliesToSegment(Segment* seg) override { return seg->HasTag("abc"); }
    an<Translation> Apply(an<Translation> source, CandidateList*) override {
        if (source->exhausted()) return source;
        auto ctx = engine_->context();
        if (ctx->get_option("incognito_mode") || ctx->get_option("_incognito_mode")) return source;
        const auto& seg = ctx->composition().back();
        auto learned = learned_.find(ctx->input().substr(seg.start, seg.end - seg.start), seg);
        if (learned.empty()) return source;
        auto first = source->Peek();
        if (!first) return source;
        source->Next();
        learned.insert(learned.begin(), first);
        return prepend(learned, source);
    }
private:
    LearnedPrefixes learned_;
};

class TypedWords : public Filter {
public:
    explicit TypedWords(const Ticket& ticket) : Filter(ticket), umlaut_(ticket.schema->config()) {
        if (!umlaut_.lu && !umlaut_.nu) return;
        auto *dicts = Dictionary::Require("dictionary");
        if (!dicts) return;
        std::unique_ptr<Dictionary> dict(dicts->Create(Ticket(ticket.engine, "translator")));
        if (dict && dict->Load()) table_ = dict->primary_table();
    }
    bool AppliesToSegment(Segment* seg) override { return seg->HasTag("abc"); }
    an<Translation> Apply(an<Translation> source, CandidateList*) override {
        if (source->exhausted()) return source;
        auto first = source->Peek();
        if (!first) return source;
        auto *ctx = engine_->context();
        const auto& segment = ctx->composition().back();
        auto input = std::string_view(ctx->input()).substr(segment.start, segment.end - segment.start);
        const bool alias = isAlias(first);
        const bool umlaut = table_ && first->end() == segment.end &&
            ((umlaut_.lu && input.find("lu") != input.npos) || (umlaut_.nu && input.find("nu") != input.npos));
        if (!alias && !umlaut) return source;
        CandidateList front{first};
        source->Next();
        if (alias) preferTyped(front, source, segment);
        if (umlaut) preferExact(front, source, input);
        return prepend(front, source);
    }
private:
    // Use dictionary codes, not the displayed spelling: both 锅炉 and 过滤
    // display guo'lu when the latter is reached through a fuzzy reading.
    enum class Reading { Other, Exact, Umlaut };
    Reading reading(const an<Phrase>& word, std::string_view input) const {
        if (!word || (word->type() != "phrase" && word->type() != "user_phrase"))
            return Reading::Other;
        // The preceding syllable can itself be fuzzy (ping → pin in
        // ping'lu → 频率). Follow the actual input spans, not the length of
        // the dictionary spelling. Only a wholly exact word may move up.
        const auto spans = word->spans();
        if (spans.Count() != word->code().size()) return Reading::Other;
        auto pos = word->start();
        auto result = Reading::Exact;
        for (auto id : word->code()) {
            const auto next = spans.NextStop(pos);
            if (next <= pos || next - pos > input.size()) return Reading::Other;
            auto typed = input.substr(0, next - pos);
            input.remove_prefix(typed.size());
            pos = next;
            if (typed.back() == '\'') typed.remove_suffix(1);
            const auto token = table_->GetSyllableById(id);
            if (umlaut_.allows(typed, token)) result = Reading::Umlaut;
            else if (typed != token && result == Reading::Exact) result = Reading::Other;
        }
        return input.empty() ? result : Reading::Other;
    }

    // An exact whole word keeps slot 1, the fuzzy winner stays in slot 2.
    // A composed sentence such as 锅炉其 must not displace 过滤器.
    void preferExact(CandidateList& front, const an<Translation>& source, std::string_view input) const {
        auto winner = phraseOf(front.front());
        if (reading(winner, input) != Reading::Umlaut) return;
        for (size_t i = 1; i < 24; ++i) {
            if (i == front.size()) {
                if (source->exhausted()) break;
                auto next = source->Peek();
                if (!next || next->end() != front.front()->end()) break;
                front.push_back(next);
                source->Next();
            }
            auto word = phraseOf(front[i]);
            if (word && word->code().size() == winner->code().size() &&
                reading(word, input) == Reading::Exact) {
                std::rotate(front.begin(), front.begin() + i, front.begin() + i + 1);
                break;
            }
        }
    }

    LuneUmlaut umlaut_;
    an<Table> table_;
};
}  // namespace

LuneUmlaut::LuneUmlaut(rime::Config *config) {
    auto rules = config->GetList("speller/algebra");
    for (size_t i = 0; rules && i < rules->size(); ++i) {
        auto rule = rules->GetValueAt(i);
        if (!rule) continue;
        if (rule->str() == "fuzz/^lv$/lu/") lu = true;
        if (rule->str() == "fuzz/^nv$/nu/") nu = true;
    }
}

bool LuneUmlaut::fullReading(std::string_view typed, std::string_view reading) const {
    while (!reading.empty()) {
        auto split = reading.find('\'');
        auto syllable = reading.substr(0, split);
        auto prefix = typed.substr(0, syllable.size());
        if (prefix != syllable && !allows(prefix, syllable)) return false;
        typed.remove_prefix(syllable.size());
        if (split == reading.npos) break;
        if (!typed.empty() && typed.front() == '\'') typed.remove_prefix(1);
        reading.remove_prefix(split + 1);
    }
    return typed.empty();
}

void registerLuneTypedWords() {
    registerLuneSingleChars();
    rime::Registry::instance().Register("lune_learned_words", new rime::Component<LearnedWords>);
    rime::Registry::instance().Register("lune_typed_words", new rime::Component<TypedWords>);
}
