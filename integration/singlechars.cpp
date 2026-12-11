#include "typedwords.h"

#include <algorithm>
#include <functional>
#include <unordered_set>
#include <fcitx-utils/utf8.h>
#include <rime/algo/syllabifier.h>
#include <rime/context.h>
#include <rime/dict/dictionary.h>
#include <rime/engine.h>
#include <rime/filter.h>
#include <rime/gear/translator_commons.h>
#include <rime/language.h>
#include <rime/registry.h>
#include <rime/schema.h>

namespace {
using namespace rime;

bool isHan(uint32_t c) {
    return c == 0x3007 || (c >= 0x3400 && c <= 0x4dbf) || (c >= 0x4e00 && c <= 0x9fff) ||
           (c >= 0xf900 && c <= 0xfaff) || (c >= 0x20000 && c <= 0x323af);
}

bool singleHan(const std::string& text) {
    return !text.empty() && fcitx::utf8::length(text) == 1 && isHan(fcitx::utf8::getChar(text));
}

class OneSyllable : public PhraseSyllabifier {
public:
    OneSyllable(size_t start, size_t end) { span_.AddSpan(start, end); }
    Spans Syllabify(const Phrase*) override { return span_; }
private:
    Spans span_;
};

// Keep genuine dictionary entries and the consumed span so selecting one
// advances just one syllable and participates in Rime's normal phrase learning.
class Characters : public Translation {
public:
    Characters(DictEntryIterator entries, const Language* language, size_t start, std::string preedit)
        : entries_(std::move(entries)), language_(language), start_(start), preedit_(std::move(preedit)),
          span_(New<OneSyllable>(start_, start_ + preedit_.size())) { advance(); }
    an<Candidate> Peek() override { return current_; }
    bool Next() override { entries_.Next(); advance(); return !exhausted(); }
private:
    void advance() {
        current_.reset();
        while (!entries_.exhausted()) {
            auto entry = entries_.Peek();
            if (entry && entry->code.size() == 1 && singleHan(entry->text)) {
                entry->preedit = preedit_;
                auto phrase = New<Phrase>(language_, "phrase", start_, start_ + preedit_.size(), entry);
                phrase->set_syllabifier(span_);
                current_ = phrase;
                break;
            }
            entries_.Next();
        }
        set_exhausted(!current_);
    }
    DictEntryIterator entries_;
    const Language* language_;
    size_t start_;
    std::string preedit_;
    an<OneSyllable> span_;
    an<Candidate> current_;
};

class CharacterPages : public Translation {
public:
    using Open = std::function<an<Translation>(size_t)>;
    CharacterPages(an<Translation> source, size_t page, size_t quota, size_t start, Open open)
        : source_(std::move(source)), open_(std::move(open)), page_(page), quota_(quota), start_(start) {}
    an<Candidate> Peek() override {
        if (current_ || exhausted()) return current_;
        auto next = source_->Peek();
        if (!next) return nullptr;
        if (column_ >= page_ - quota_ && singles_ + page_ - column_ <= quota_ &&
            phrases_ * 2 >= page_ - quota_ && !singleHan(next->text())) {
            if (open_) {
                chars_ = open_(stop_);
                open_ = nullptr;
            }
            while (chars_ && !chars_->exhausted()) {
                auto ch = chars_->Peek();
                if (ch && singleHan(ch->text()) && !seen_.count(ch->text())) {
                    inserted_ = true;
                    return current_ = ch;
                }
                chars_->Next();
            }
        }
        return current_ = next;
    }
    bool Next() override {
        auto current = Peek();
        if (!current) { set_exhausted(true); return false; }
        const auto& text = current->text();
        if (singleHan(text)) {
            ++singles_;
            seen_.insert(text);
        } else if (!text.empty() && isHan(fcitx::utf8::getChar(text))) {
            ++phrases_;
        }
        if (!stop_ && open_) {
            auto phrase = As<Phrase>(Candidate::GetGenuineCandidate(current));
            if (phrase) {
                const auto spans = phrase->spans();
                if (spans.Count() && spans.start() == start_)
                    stop_ = spans.NextStop(start_) - start_;
            }
        }
        if (inserted_) {
            chars_->Next();
            inserted_ = false;
        } else {
            source_->Next();
        }
        // The upstream uniquifier might already have cached this candidate
        // before it was inserted here. Advance once its text was displayed.
        while (!source_->exhausted()) {
            auto front = source_->Peek();
            if (!front || !seen_.count(front->text())) break;
            source_->Next();
        }
        current_.reset();
        if (++column_ == page_) { column_ = singles_ = phrases_ = 0; }
        set_exhausted(source_->exhausted());
        return !exhausted();
    }
private:
    an<Translation> source_, chars_;
    Open open_;
    const size_t page_, quota_, start_;
    size_t column_ = 0, singles_ = 0, phrases_ = 0, stop_ = 0;
    bool inserted_ = false;
    an<Candidate> current_;
    std::unordered_set<std::string> seen_;
};

class SingleChars : public Filter {
public:
    explicit SingleChars(const Ticket& ticket) : Filter(ticket), options_(Ticket(engine_, "translator")) {
        auto config = engine_->schema()->config();
        config->GetInt("lune/single_char_slots", &quota_);
        quota_ = std::clamp(quota_, 0, std::clamp(engine_->schema()->page_size() - 2, 0, 3));
    }
    bool AppliesToSegment(Segment* seg) override { return quota_ && seg->HasTag("abc"); }
    an<Translation> Apply(an<Translation> source, CandidateList*) override {
        if (source->exhausted()) return source;
        auto ctx = engine_->context();
        const auto& seg = ctx->composition().back();
        auto raw = ctx->input().substr(seg.start, seg.end - seg.start);
        if (raw.size() < 2) return source;
        return New<CharacterPages>(std::move(source), engine_->schema()->page_size(), quota_, seg.start,
            [this, start = seg.start, raw = std::move(raw)](size_t stop) { return characters(raw, start, stop); });
    }
private:
    an<Translation> characters(const std::string& raw, size_t start, size_t stop) {
        if (stop >= raw.size()) return nullptr;  // the ordinary reading is one syllable
        if (!prepared_) {
            prepared_ = true;
            auto dicts = Dictionary::Require("dictionary");
            auto filters = Filter::Require("simplifier");
            if (dicts) dict_.reset(dicts->Create(Ticket(engine_, "translator")));
            if (filters) simplifier_.reset(filters->Create(Ticket(engine_, "simplifier")));
            if (dict_ && dict_->Load()) {
                auto name = dict_->name();
                engine_->schema()->config()->GetString("translator/user_dict", &name);
                language_ = std::make_unique<Language>(name);
            }
        }
        if (!language_ || !simplifier_) return nullptr;
        Syllabifier syllabifier(options_.delimiters(), false, options_.strict_spelling());
        if (!stop) {
            // Auxiliary phrase tables may not expose spans. Let the active
            // schema's prism resolve the start (including manual boundaries).
            SyllableGraph full;
            // A few leading syllables suffice to choose the first boundary.
            // Avoid re-syllabifying an entire long table alias on a keystroke.
            syllabifier.BuildSyllableGraph(raw.substr(0, 24), *dict_->prism(), &full);
            auto edges = full.edges.find(0);
            if (edges == full.edges.end() || edges->second.empty()) return nullptr;
            stop = edges->second.rbegin()->first;
            if (!stop || stop >= full.interpreted_length) return nullptr;
        }
        auto first = raw.substr(0, stop);
        SyllableGraph graph;
        syllabifier.BuildSyllableGraph(first, *dict_->prism(), &graph);
        auto entries = dict_->Lookup(graph, 0);
        if (!entries || !entries->count(stop)) return nullptr;
        auto chars = New<Characters>(std::move(entries->at(stop)), language_.get(), start, std::move(first));
        return simplifier_->Apply(chars, nullptr);
    }
    TranslatorOptions options_;
    int quota_ = 3;
    bool prepared_ = false;
    std::unique_ptr<Dictionary> dict_;
    std::unique_ptr<Language> language_;
    std::unique_ptr<Filter> simplifier_;
};
}  // namespace

void registerLuneSingleChars() {
    rime::Registry::instance().Register("lune_single_chars", new rime::Component<SingleChars>);
}
