#include "spelling.h"
#include "suggestions.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/filter.h>
#include <rime/gear/translator_commons.h>
#include <rime/registry.h>
#include <rime/schema.h>
#include <rime/translation.h>
#include <rime/translator.h>

namespace {
constexpr char property[] = "_lune_selected_spelling";
constexpr char candidateType[] = "lune_spelling";
using Spelling = std::pair<std::string_view, std::string_view>;
#include "spellings.inc"
#include "keyboard.inc"

bool isSyllable(std::string_view text) {
    return std::binary_search(std::begin(syllables), std::end(syllables), text);
}

// Mark offsets reachable using complete syllables from either end of the input.
// An explicit apostrophe is a boundary and survives the correction.
std::vector<bool> pinyinBoundaries(std::string_view raw, bool fromEnd) {
    const size_t n = raw.size();
    std::vector<bool> boundaries(n + 1, false);
    boundaries[fromEnd ? n : 0] = true;
    for (size_t i = 0; i < n; ++i) {
        const size_t at = fromEnd ? n - i : i;
        if (!boundaries[at]) {
            continue;
        }
        for (size_t len = 1; len <= std::min(maxSyllableLength, n - i); ++len) {
            const size_t start = fromEnd ? at - len : at;
            auto token = raw.substr(start, len);
            if (token == "'" || isSyllable(token)) {
                boundaries[fromEnd ? start : at + len] = true;
            }
        }
    }
    return boundaries;
}

// Removing [begin, end) either joins two complete syllables, or reconnects
// the two halves of one syllable. The rest of the phrase has already been checked.
bool joinsPinyin(std::string_view raw, size_t begin, size_t end,
                 const std::vector<bool> &prefix, const std::vector<bool> &suffix) {
    if (prefix[begin] && suffix[end]) {
        return true;
    }
    for (size_t left = 1; left < maxSyllableLength && left <= begin; ++left) {
        if (!prefix[begin - left]) {
            continue;
        }
        std::string syllable(raw.substr(begin - left, left));
        const size_t rightLimit = std::min(raw.size() - end, maxSyllableLength - left);
        for (size_t right = 1; right <= rightLimit; ++right) {
            syllable.push_back(raw[end + right - 1]);
            if (suffix[end + right] && isSyllable(syllable)) {
                return true;
            }
        }
    }
    return false;
}

// A single adjacent swap must be inside one syllable. Both surrounding
// fragments must already be valid pinyin. Different ways to segment the same
// repaired spelling are fine, but conflicting repairs should not take slot 2.
std::string correctSwap(std::string_view raw, const std::vector<bool> &prefix,
                        const std::vector<bool> &suffix) {
    std::string correction;
    for (size_t start = 0; start + 3 <= raw.size(); ++start) {
        if (!prefix[start]) continue;
        const size_t limit = std::min(start + maxSyllableLength, raw.size());
        for (size_t end = start + 3; end <= limit; ++end) {
            if (!suffix[end]) continue;
            // A final initial can be an intentional abbreviation, e.g.
            // zheng'ze'h (正则化). Keep this reading ahead of zheng'zhe.
            if (start > 0 && end == raw.size() && prefix[end - 1]) continue;
            auto part = raw.substr(start, end - start);
            auto it = std::lower_bound(std::begin(transpositions), std::end(transpositions), part,
                [](const Spelling &entry, std::string_view key) { return entry.first < key; });
            if (it == std::end(transpositions) || it->first != part) continue;
            std::string repaired(raw);
            repaired.replace(start, part.size(), it->second);
            if (!correction.empty() && correction != repaired) return {};
            correction = std::move(repaired);
        }
    }
    return correction;
}

bool protectedCode(std::string_view raw) {
    auto end = std::end(protectedOffsets);
    auto it = std::lower_bound(std::begin(protectedOffsets), end, raw,
        [](uint32_t offset, auto key) { return std::string_view(protectedCodes + offset) < key; });
    return it != end && raw == protectedCodes + *it;
}

// Index rows contain the unseparated spelling, negative log probability in
// hundredths, syllabified reading and common word. No per-keystroke dictionary scan.
struct Lexeme {
    int cost = 1000;
    std::string_view reading, word;
};

Lexeme lookupKey(std::string_view key) {
    auto end = std::end(keyboardOffsets);
    auto it = std::lower_bound(std::begin(keyboardOffsets), end, key,
        [](uint32_t offset, auto code) {
            std::string_view row(keyboardReadings + offset);
            return row.substr(0, row.find('\t')) < code;
        });
    if (it == end) return {};
    std::string_view row(keyboardReadings + *it);
    if (row.size() <= key.size() || row[key.size()] != '\t' || row.substr(0, key.size()) != key) return {};
    row.remove_prefix(key.size() + 1);
    int cost = 0;
    while (row.front() != '\t') {
        cost = 10 * cost + row.front() - '0';
        row.remove_prefix(1);
    }
    row.remove_prefix(1);
    auto sep = row.find('\t');
    return {cost, row.substr(0, sep), row.substr(sep + 1)};
}

bool respectsBreaks(std::string_view typed, std::string_view reading) {
    // Only the positions of explicit separators matter. The letter itself
    // can be different at the repaired key.
    for (char ch : typed) {
        if (reading.empty()) return false;
        if (ch == '\'' && reading.front() != '\'') return false;
        if (ch != '\'' && reading.front() == '\'') reading.remove_prefix(1);
        reading.remove_prefix(1);
    }
    return reading.empty();
}

struct Repair {
    std::string input;
    std::string_view word;
    int cost = 1000;
};

Repair neighborRepair(std::string_view raw, const std::vector<bool> &prefix) {
    constexpr size_t maxInput = 36;
    if (raw.size() < 4 || raw.size() > maxInput ||
        raw.find_first_not_of("abcdefghijklmnopqrstuvwxyz'") != raw.npos) return {};
    auto suffix = pinyinBoundaries(raw, true);
    Repair best;
    int runnerUp = 1000;
    // Costs are -100 * log10(probability), so a smaller number is better.
    // A known, common spelling must not lose its second choice to a repair.
    // This also protects words embedded inside a sentence, e.g. 我 + 发电.
    std::array<size_t, maxInput> protectedLength{};
    struct Span { size_t begin, end; int cost; };
    std::vector<Span> spans;
    for (size_t begin = 0; begin + 4 <= raw.size(); ++begin) {
        // A single leading initial (w + faxian) is often intentional.
        if (raw[begin] == '\'' || (!prefix[begin] && (begin != 1 || prefix.back()))) continue;
        std::string letters;
        for (size_t end = begin + 1; end <= raw.size(); ++end) {
            if (raw[end - 1] == '\'') continue;
            letters += raw[end - 1];
            if (letters.size() > 24) break;
            if (letters.size() < 4 || (!suffix[end] && (begin || end + 1 != raw.size()))) continue;
            if (!prefix[begin] && end != raw.size()) continue;
            auto literal = lookupKey(letters);
            if (!suffix[end] && literal.cost > 450) continue;
            if (literal.cost <= 510 && respectsBreaks(raw.substr(begin, end - begin), literal.reading)) {
                // Strong readings (e.g. 中国 in zhongguo + i) stay intact
                // even if an overlapping, longer correction is available.
                size_t length = literal.cost <= 490 ? raw.size() : end - begin;
                for (size_t i = begin; i < end; ++i)
                    protectedLength[i] = std::max(protectedLength[i], length);
                if (begin == 0 && end == raw.size()) return {};
            } else if (suffix[end]) {
                spans.push_back({begin, end, literal.cost});
            }
        }
    }
    // Bound the work on long strings of vowels with many possible splits.
    // Discard incomplete searches rather than biasing the first few spans.
    unsigned budget = 1536;
    for (auto [begin, end, literal] : spans) {
        auto part = raw.substr(begin, end - begin);
        std::string key(part);
        key.erase(std::remove(key.begin(), key.end(), '\''), key.end());
        size_t letter = 0;
        for (size_t i = begin; i < end; ++i) {
            if (raw[i] == '\'') continue;
            size_t at = letter++;
            if (protectedLength[i] >= end - begin) continue;
            for (char adjacent : neighbors[raw[i] - 'a']) {
                if (budget == 0) return {};
                --budget;
                key[at] = adjacent;
                auto match = lookupKey(key);
                if (match.cost > 550 || match.cost + 110 > literal) continue;
                int syllables = 1 + std::count(match.reading.begin(), match.reading.end(), '\'');
                if ((syllables == 2 && match.cost > 490) || !respectsBreaks(part, match.reading)) continue;
                // Prefer longer words and whole readings over incidental
                // substrings (e.g. 输入法 in shurudale, rather than 发了).
                int cost = match.cost - 65 * (syllables - 2) + (begin || end < raw.size() ? 45 : 0);
                std::string corrected(raw);
                corrected[i] = adjacent;
                if (corrected == best.input) {
                    if (cost < best.cost) best = {corrected, match.word, cost};
                } else if (cost < best.cost) {
                    runnerUp = best.cost;
                    best = {corrected, match.word, cost};
                } else {
                    runnerUp = std::min(runnerUp, cost);
                }
            }
            key[at] = raw[i];
        }
    }
    // Keep the original menu if two different replacement keys are close.
    return best.cost + 35 <= runnerUp ? best : Repair{};
}

std::string spellingHint(std::string_view raw, const std::vector<bool> &prefix) {
    if (prefix.back()) return {};
    const auto suffix = pinyinBoundaries(raw, true);
    auto first = std::adjacent_find(raw.begin(), raw.end());
    if (first == raw.end()) return correctSwap(raw, prefix, suffix);
    size_t bestEnd = std::string_view::npos;
    size_t fewestRemoved = raw.size();
    for (size_t start = first - raw.begin(); start < raw.size();) {
        size_t end = start + 1;
        while (end < raw.size() && raw[end] == raw[start]) {
            ++end;
        }
        if (raw[start] >= 'a' && raw[start] <= 'z') {
            for (size_t drop = 1; drop < end - start && drop <= fewestRemoved; ++drop) {
                if (joinsPinyin(raw, end - drop, end, prefix, suffix)) {
                    // Equally short repairs in different runs are ambiguous.
                    bestEnd = drop < fewestRemoved ? end : std::string_view::npos;
                    fewestRemoved = drop;
                    break;
                }
            }
        }
        start = end;
    }
    if (fewestRemoved == raw.size()) return correctSwap(raw, prefix, suffix);
    if (bestEnd == std::string_view::npos) return {};
    std::string corrected(raw);
    corrected.erase(bestEnd - fewestRemoved, fewestRemoved);
    return corrected;
}

// The Rime menu owns paging, highlighting, number keys and mouse selection.
// Interleave a hint after its first result without dropping any original word.
class WithSpellingHint : public rime::Translation {
public:
    WithSpellingHint(rime::an<rime::Translation> source, rime::an<rime::Candidate> hint,
                     bool replaceFirst = false)
        : source_(std::move(source)), hint_(std::move(hint)), atHint_(replaceFirst) {}

    rime::an<rime::Candidate> Peek() override {
        return atHint_ ? hint_ : source_->Peek();
    }

    bool Next() override {
        if (atHint_) {
            atHint_ = false;
            shown_ = true;
        } else {
            source_->Next();
            atHint_ = !shown_;
        }
        // Keep the ordinary spelling candidate when its commit action is
        // different from the hint (edit pinyin vs. commit literal text).
        while (hint_->type() != candidateType && !source_->exhausted()) {
            auto next = source_->Peek();
            if (!next || next->text() != hint_->text()) break;
            source_->Next();
        }
        set_exhausted(!atHint_ && source_->exhausted());
        return !exhausted();
    }

private:
    rime::an<rime::Translation> source_;
    rime::an<rime::Candidate> hint_;
    bool atHint_ = false, shown_ = false;
};

// A private context keeps ScriptTranslator's learning callbacks off the live
// composition. It uses the active schema's dictionary (including privacy mode)
// and only queries it, never sending keys, selecting or committing text.
class PhrasePreview : private rime::Engine {
public:
    explicit PhrasePreview(rime::Engine *owner) {
        auto *translator = rime::Translator::Require("script_translator");
        auto *simplifier = rime::Filter::Require("simplifier");
        if (!translator || !simplifier) return;
        auto *schema = owner->schema();
        schema_.reset(new rime::Schema(schema->schema_id(), new rime::Config));
        for (const auto *name : {"translator", "speller", "grammar"}) {
            if (auto item = schema->config()->GetItem(name))
                schema_->config()->SetItem(name, item);
        }
        translator_.reset(translator->Create(rime::Ticket(this, "translator")));
        simplifier_.reset(simplifier->Create(rime::Ticket(owner, "simplifier")));
    }

    rime::an<rime::Candidate> lookup(const std::string &raw, size_t start) {
        if (!translator_ || !simplifier_) return {};
        rime::Segment span(start, start + raw.size());
        span.tags.insert("abc");
        auto source = translator_->Query(raw, span);
        if (!source || source->exhausted()) return {};
        auto words = simplifier_->Apply(source, nullptr);
        auto item = words && !words->exhausted() ? words->Peek() : nullptr;
        if (!item || item->start() != start || item->end() != span.end) return {};
        auto genuine = rime::Candidate::GetGenuineCandidate(item);
        auto phrase = rime::As<rime::Phrase>(genuine);
        if (!phrase || phrase->code().size() < 2 || phrase->type() == "completion") return {};
        return item;
    }

private:
    std::unique_ptr<rime::Translator> translator_;
    std::unique_ptr<rime::Filter> simplifier_;
};

// Keep the real phonetic code for Rime learning. Showing a preview must not
// extend the editable segment or move the caret until this item is selected.
class WholePhrase : public rime::ShadowCandidate {
public:
    WholePhrase(const rime::an<rime::Candidate> &word, size_t caret)
        : ShadowCandidate(rime::Candidate::GetGenuineCandidate(word), "lune_whole",
                          word->text(), "", false) {
        set_end(caret);
    }
    std::string preedit() const override { return {}; }
};

void selectWholePhrase(rime::Context *ctx) {
    auto word = ctx->GetSelectedCandidate();
    if (!word || word->type() != "lune_whole" || word->end() != ctx->caret_pos()) return;
    auto &comp = ctx->composition();
    // Rime normally composes only up to the caret. Expand its backing text
    // before OnSelect checks the segment length and handles auto-commit.
    if (comp.empty() || ctx->input().compare(0, comp.input().size(), comp.input()) != 0) return;
    comp.Reset(ctx->input());
    auto &seg = comp.back();
    seg.end = ctx->input().size();
    seg.length = seg.end - seg.start;
    word->set_end(seg.end);
}

class LuneSpelling : public rime::Filter {
public:
    explicit LuneSpelling(const rime::Ticket &ticket) : Filter(ticket) {
        auto *config = engine_->schema()->config();
        config->GetBool("lune/spelling_hints", &enabled_);
        config->GetBool("lune/edit_phrase", &edit_);
        config->GetBool("lune/neighbor_hints", &neighbor_);
        if (engine_->schema()->page_size() < 2) enabled_ = edit_ = neighbor_ = false;
        if (edit_) {
            auto *ctx = engine_->context();
            whole_ = ctx->select_notifier().connect(selectWholePhrase, boost::signals2::at_front);
            // Delete on the right keeps the active prefix identical. Invalidate
            // its menu before Compose can reuse a now stale whole-phrase item.
            updated_ = ctx->update_notifier().connect([this](rime::Context *ctx) {
                if (!std::exchange(editing_, false)) return;
                auto &comp = ctx->composition();
                if (!comp.empty() && comp.back().status == rime::Segment::kGuess &&
                    comp.back().end == ctx->caret_pos() && comp.input().size() == ctx->caret_pos())
                    ctx->ClearNonConfirmedComposition();
            }, boost::signals2::at_front);
        }
        if (enabled_) {
            selected_ = engine_->context()->commit_notifier().connect([](rime::Context *ctx) {
                auto candidate = ctx->GetSelectedCandidate();
                if (candidate && candidate->type() == candidateType &&
                    ctx->GetCommitText() == candidate->text()) {
                    ctx->set_property(property, candidate->text());
                }
            });
        }
    }

    bool AppliesToSegment(rime::Segment *segment) override {
        auto *ctx = engine_->context();
        if (segment->end != ctx->caret_pos() || !segment->HasTag("abc")) return false;
        if (segment->end < ctx->input().size()) return edit_ && segment->start < segment->end;
        return segment->start == 0 && (enabled_ || neighbor_);
    }

    rime::an<rime::Translation> Apply(rime::an<rime::Translation> source,
                                      rime::CandidateList *) override {
        if (source->exhausted()) return source;
        auto *ctx = engine_->context();
        const auto &raw = ctx->input();
        if (ctx->caret_pos() < raw.size()) {
            editing_ = true;
            const auto start = ctx->composition().back().start;
            const auto text = raw.substr(start);
            auto first = source->Peek();
            if (!first || text.find_first_not_of("abcdefghijklmnopqrstuvwxyz'") != text.npos ||
                (protectedCode(text) && !pinyinBoundaries(text, false).back()))
                return source;
            auto word = preview().lookup(text, start);
            if (!word) return source;
            return rime::New<WithSpellingHint>(std::move(source),
                rime::New<WholePhrase>(word, ctx->caret_pos()), word->text() == first->text());
        }
        if (raw.size() < 3 || protectedCode(raw)) return source;
        auto prefix = pinyinBoundaries(raw, false);
        auto corrected = enabled_ ? spellingHint(raw, prefix) : std::string{};
        if (corrected.empty()) {
            if (!neighbor_ || isSyllable(raw) || ctx->composition().back().HasTag(luneSuggestedTag))
                return source;
            auto first = source->Peek();
            auto phrase = first ? rime::As<rime::Phrase>(rime::Candidate::GetGenuineCandidate(first)) : nullptr;
            if (!phrase || phrase->type() == "table" || phrase->type() == "user_phrase" ||
                (phrase->type() == "phrase" && first->end() == raw.size() && phrase->code().size() >= 3))
                return source;
            auto repair = neighborRepair(raw, prefix);
            if (repair.input.empty()) return source;
            auto word = preview().lookup(repair.input, 0);
            if (!word || word->text() == first->text() || word->text().find(repair.word) == std::string::npos)
                return source;
            auto hint = rime::New<rime::ShadowCandidate>(rime::Candidate::GetGenuineCandidate(word),
                "lune_neighbor", word->text(), "〔邻键〕", false);
            return rime::New<WithSpellingHint>(std::move(source), std::move(hint));
        }
        // An imported table may already put the proposed spelling first.
        // Preserve both its normal commit action and the next native choice.
        auto first = source->Peek();
        if (!first || first->text() == corrected) {
            return source;
        }
        auto hint = rime::New<rime::SimpleCandidate>(candidateType, 0, raw.size(),
            corrected, "〔纠错〕");
        return rime::New<WithSpellingHint>(std::move(source), std::move(hint));
    }

private:
    PhrasePreview &preview() {
        if (!preview_) preview_ = std::make_unique<PhrasePreview>(engine_);
        return *preview_;
    }

    bool enabled_ = true, edit_ = false, neighbor_ = false;
    bool editing_ = false;
    std::unique_ptr<PhrasePreview> preview_;
    boost::signals2::scoped_connection selected_, whole_, updated_;
};
} // namespace

void registerLuneSpelling() {
    rime::Registry::instance().Register(candidateType, new rime::Component<LuneSpelling>);
}

bool applyLuneSpelling(RimeApi *api, RimeSessionId session, const char *commit) {
    std::string spelling(std::strlen(commit) + 1, '\0');
    if (!api->get_property(session, property, spelling.data(), spelling.size())) {
        return false;
    }
    api->set_property(session, property, "");
    return std::strncmp(spelling.data(), commit, spelling.size()) == 0 && api->set_input(session, commit);
}
