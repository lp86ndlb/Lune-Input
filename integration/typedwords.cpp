#include "typedwords.h"

#include <algorithm>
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

// The long-word table stores literal prefixes, so Rime calls those exact table
// hits. A native phrase covering the input can distinguish typed syllables
// from extra characters supplied by this table.
void preferTyped(CandidateList& front, an<Translation>& source, const Segment& segment) {
    auto first = phraseOf(front.front());
    size_t chars = 0;
    if (!first || !first->language() || first->language()->name() != "local_terms" ||
        !hanWord(first->text(), chars)) return;
    while (front.size() < 40 && !source->exhausted()) {
        auto candidate = source->Peek();
        if (!candidate || candidate->end() != segment.end) break;
        source->Next();
        front.push_back(candidate);
        auto word = phraseOf(candidate);
        if (!word || word->type() == "table" || word->type() == "completion" ||
            word->code().size() < 2 || word->spans().Count() == 0) continue;
        // An automatically assembled sentence is weaker evidence. It may just
        // be an unrelated homophone of a common technical term.
        if (word->type() == "sentence" &&
            first->text().compare(0, word->text().size(), word->text()) != 0) continue;
        if (chars > word->code().size() || candidate->text() == front.front()->text()) {
            std::rotate(front.begin(), front.end() - 1, front.end());
        }
        break;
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

class TypedWords : public Filter {
public:
    explicit TypedWords(const Ticket& ticket) : Filter(ticket), learned_(Ticket(ticket.engine, "translator")) {}
    bool AppliesToSegment(Segment* seg) override { return seg->HasTag("abc"); }
    an<Translation> Apply(an<Translation> source, CandidateList*) override {
        if (source->exhausted()) return source;
        auto ctx = engine_->context();
        const auto& seg = ctx->composition().back();
        CandidateList front{source->Peek()};
        if (!front.front()) return source;
        source->Next();
        preferTyped(front, source, seg);
        const auto input = ctx->input().substr(seg.start, seg.end - seg.start);
        auto learned = learned_.find(input, seg);
        // Preserve the native winner and any continuation that was just moved
        // to second place. The schema's uniquifier handles overlapping aliases.
        front.insert(front.begin() + std::min<size_t>(front.size(), 2), learned.begin(), learned.end());
        auto head = New<FifoTranslation>();
        for (auto& word : front) head->Append(word);
        auto result = New<UnionTranslation>();
        *result += head;
        *result += source;
        return result;
    }
private:
    LearnedPrefixes learned_;
};
}  // namespace

void registerLuneTypedWords() {
    registerLuneSingleChars();
    rime::Registry::instance().Register("lune_typed_words", new rime::Component<TypedWords>);
}
