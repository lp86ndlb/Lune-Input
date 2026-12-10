#include "suggestions.h"
#include "typedwords.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <fcitx/inputcontext.h>
#include <fcitx/surroundingtext.h>
#include <fcitx-utils/utf8.h>
#include <libime/core/languagemodel.h>
#include <rime/config.h>
#include <rime/context.h>
#include <rime/engine.h>
#include <rime/filter.h>
#include <rime/menu.h>
#include <rime/registry.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/translation.h>

namespace {
thread_local const LuneInputScope *currentScope = nullptr;
constexpr unsigned windowChars = 4;
constexpr size_t candidateLimit = 32;

bool isHan(uint32_t code) {
    return (code >= 0x3400 && code <= 0x4dbf) || (code >= 0x4e00 && code <= 0x9fff) ||
           (code >= 0x20000 && code <= 0x323af);
}

struct Neighbors {
    std::vector<std::string_view> left;
    std::vector<std::string_view> right;
};

Neighbors neighbors(const fcitx::SurroundingText *surrounding) {
    Neighbors result;
    if (!surrounding || !surrounding->isValid() || surrounding->text().empty()) {
        return result;
    }
    const std::string &text = surrounding->text();
    const char *end = text.data() + text.size();
    const auto begin = std::min(surrounding->cursor(), surrounding->anchor());
    const auto finish = std::max(surrounding->cursor(), surrounding->anchor());
    const char *left = fcitx_utf8_get_nth_char(text.data(), begin);
    const char *right = fcitx_utf8_get_nth_char(left, finish - begin);
    const char *p = left;
    while (p > text.data() && result.left.size() < windowChars) {
        do { --p; } while ((static_cast<unsigned char>(*p) & 0xc0) == 0x80);
        if (!isHan(fcitx::utf8::getChar(p, left))) {
            break;
        }
        result.left.emplace_back(p, left - p);
    }
    p = right;
    while (p < end && result.right.size() < windowChars) {
        uint32_t code;
        p = fcitx::utf8::getNextChar(p, end, &code);
        if (!isHan(code)) {
            break;
        }
        result.right.emplace_back(right, p - right);
    }
    return result;
}

const libime::LanguageModel *chineseModel() {
    static const auto model = []() -> std::unique_ptr<libime::LanguageModel> {
        try {
            auto file = libime::DefaultLanguageModelResolver::instance().languageModelFileForLanguage("zh_CN");
            if (file) {
                return std::make_unique<libime::LanguageModel>(std::move(file));
            }
        } catch (const std::exception &) {
            // The model is optional. Rime still supplies the normal candidates.
        }
        return nullptr;
    }();
    return model.get();
}

// Each side contains at most four Han characters, so all of its word splits
// can be scored cheaply. Keep the most likely token sequence for each cut.
using Tokens = std::vector<std::string_view>;
struct Cut {
    std::string_view adjacent;
    Tokens remaining;
};

Tokens segmentWords(const libime::LanguageModel &model, std::string_view text) {
    if (text.empty()) {
        return {};
    }
    std::vector<size_t> ends;
    for (auto p = text.data(); p != text.data() + text.size();) {
        p = fcitx::utf8::nextChar(p);
        ends.push_back(p - text.data());
    }
    Tokens best;
    float high = std::numeric_limits<float>::lowest();
    for (size_t mask = 0; mask < (1u << (ends.size() - 1)); ++mask) {
        Tokens words;
        size_t start = 0;
        for (size_t i = 0; i < ends.size(); ++i) {
            if (i + 1 == ends.size() || (mask & (1u << i))) {
                words.push_back(text.substr(start, ends[i] - start));
                start = ends[i];
            }
        }
        float score = model.wordsScore(model.nullState(), words);
        if (score > high) {
            high = score;
            best = std::move(words);
        }
    }
    return best;
}

std::vector<Cut> contextCuts(const libime::LanguageModel &model, const Tokens &near, bool left) {
    auto all = near.empty() ? std::string_view{} : near.back();
    std::vector<Cut> cuts{{{}, segmentWords(model, all)}};
    for (auto adjacent : near) {
        auto remaining = left ? all.substr(0, all.size() - adjacent.size()) : all.substr(adjacent.size());
        cuts.push_back({adjacent, segmentWords(model, remaining)});
    }
    return cuts;
}

float contextualScore(const libime::LanguageModel &model, const std::vector<Cut> &left,
                      std::string_view candidate, const std::vector<Cut> &right) {
    float best = std::numeric_limits<float>::lowest();
    Tokens words;
    std::string compound;
    for (const auto &l : left) {
        for (const auto &r : right) {
            compound.assign(l.adjacent);
            compound += candidate;
            compound += r.adjacent;
            const bool joined = !l.adjacent.empty() || !r.adjacent.empty();
            if (joined && model.index(compound) == model.unknown()) {
                continue;
            }
            words = l.remaining;
            words.push_back(compound);
            words.insert(words.end(), r.remaining.begin(), r.remaining.end());
            // Prefer ordinary word boundaries unless a known compound across
            // the cursor (e.g. 走吧、一把) makes the whole sequence more likely.
            best = std::max(best, model.wordsScore(model.nullState(), words) - (joined ? 0.8f : 0.0f));
        }
    }
    return best;
}

void promote(const libime::LanguageModel &model, const Neighbors &context,
             size_t segmentEnd, rime::CandidateList &words) {
    const auto left = contextCuts(model, context.left, true);
    const auto right = contextCuts(model, context.right, false);
    const float baseline = model.wordsScore(model.nullState(), left.front().remaining) +
                           model.wordsScore(model.nullState(), right.front().remaining);
    float best = std::numeric_limits<float>::lowest(), runnerUp = best, gain = 0;
    size_t index = 0;
    bool firstIsExact = false;
    Tokens seen;
    for (size_t i = 0; i < words.size(); ++i) {
        const auto &word = words[i];
        const auto &text = word->text();
        const auto &type = rime::Candidate::GetGenuineCandidate(word)->type();
        // Table translators also supply predictive aliases that consume all the
        // keystrokes. Only the phonetically matched candidates can win here.
        if (word->end() != segmentEnd || (type != "phrase" && type != "user_phrase" && type != "sentence") ||
            text.empty() || !isHan(fcitx::utf8::getChar(text)) || model.index(text) == model.unknown() ||
            std::find(seen.begin(), seen.end(), text) != seen.end()) {
            continue;
        }
        seen.emplace_back(text);
        firstIsExact |= i == 0;
        const float raw = contextualScore(model, left, text, right);
        const float unigram = model.singleWordScore(text);
        // Calibrate across candidates of different frequency without making a
        // rare word win just because its relative lift is large.
        const float score = raw - 0.20f * unigram - 0.07f * i;
        if (score > best) {
            runnerUp = best;
            best = score;
            gain = raw - baseline - unigram;
            index = i;
        } else {
            runnerUp = std::max(runnerUp, score);
        }
    }
    if (!index || gain < 0.45f) {
        return;
    }
    // Swap the leading pair only for an unambiguous, same-length reading.
    // Entries coming from deeper in the dictionary get the suggestion slot.
    const bool replaceFirst = index == 1 && firstIsExact && best - runnerUp >= 0.25f &&
            fcitx::utf8::length(words.front()->text()) == fcitx::utf8::length(words[index]->text());
    std::rotate(words.begin() + (replaceFirst ? 0 : 1), words.begin() + index, words.begin() + index + 1);
}

class LuneSuggestions : public rime::Filter {
public:
    explicit LuneSuggestions(const rime::Ticket &ticket) : Filter(ticket) {
        auto *config = engine_->schema()->config();
        config->GetBool("lune/symbol_candidates", &symbols_);
        config->GetBool("lune/context_candidates", &context_);
    }

    bool AppliesToSegment(rime::Segment *segment) override {
        auto *ctx = engine_->context();
        return (symbols_ || context_) && engine_->schema()->page_size() >= 2 &&
               segment->end == ctx->input().size() && ctx->caret_pos() == segment->end &&
               segment->HasTag("abc");
    }

    rime::an<rime::Translation> Apply(rime::an<rime::Translation> source, rime::CandidateList *) override {
        if (source->exhausted()) {
            return source;
        }
        auto *ctx = engine_->context();
        const auto &segment = ctx->composition().back();
        rime::an<rime::ConfigList> symbols;
        if (symbols_) {
            auto code = ctx->input().substr(segment.start);
            code.erase(std::remove(code.begin(), code.end(), '\''), code.end());
            if (!code.empty() && code.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos) {
                symbols = engine_->schema()->config()->GetList("lune/symbols/" + code);
            }
        }
        auto context = context_ && segment.start == 0 ? neighbors(LuneInputScope::surrounding()) : Neighbors{};
        auto *model = context.left.empty() && context.right.empty() ? nullptr : chineseModel();
        if (!symbols && !model) {
            return source;
        }
        rime::CandidateList words;
        const size_t limit = model ? candidateLimit : 1;
        while (words.size() < limit && !source->exhausted()) {
            if (auto word = source->Peek()) {
                words.push_back(word);
            }
            source->Next();
        }
        if (words.empty()) {
            return source;
        }
        if (model) {
            promote(*model, context, segment.end, words);
        }
        auto head = rime::New<rime::FifoTranslation>();
        head->Append(words.front());
        if (symbols) {
            for (size_t i = 0; i < symbols->size(); ++i) {
                auto value = symbols->GetValueAt(i);
                if (value && !value->str().empty() && value->str() != words.front()->text()) {
                    head->Append(rime::New<rime::SimpleCandidate>(
                        "lune_symbol", segment.start, segment.end, value->str()));
                }
            }
        }
        for (size_t i = 1; i < words.size(); ++i) {
            head->Append(words[i]);
        }
        auto result = rime::New<rime::UnionTranslation>();
        *result += head;
        *result += source;
        return result;
    }

private:
    bool symbols_ = false;
    bool context_ = false;
};
} // namespace

LuneInputScope::LuneInputScope(fcitx::InputContext *input, Fallback fallback)
    : previous_(currentScope), input_(input), fallback_(std::move(fallback)) { currentScope = this; }
LuneInputScope::~LuneInputScope() { currentScope = previous_; }

const fcitx::SurroundingText *LuneInputScope::surrounding() {
    auto *ic = currentScope ? currentScope->input_ : nullptr;
    if (!ic || !ic->hasFocus() || ic->capabilityFlags().testAny(fcitx::CapabilityFlag::PasswordOrSensitive)) {
        return nullptr;
    }
    if (ic->capabilityFlags().test(fcitx::CapabilityFlag::SurroundingText)) {
        return &ic->surroundingText();
    }
    return currentScope->fallback_();
}

void registerLuneSuggestions() {
    registerLuneTypedWords();
    rime::Registry::instance().Register("lune_suggestions", new rime::Component<LuneSuggestions>);
}

bool refreshLuneMenu(uintptr_t session) {
    auto active = rime::Service::instance().GetSession(session);
    auto *ctx = active ? active->context() : nullptr;
    // Refresh one untouched candidate menu. A delayed reply must never move a
    // highlight the user has already positioned or reopen a finished segment.
    if (!ctx || !ctx->IsComposing() || ctx->caret_pos() != ctx->input().size() ||
        ctx->composition().size() != 1 || ctx->composition().back().selected_index != 0 ||
        ctx->composition().back().status >= rime::Segment::kSelected) {
        return false;
    }
    auto nearby = neighbors(LuneInputScope::surrounding());
    if (nearby.left.empty() && nearby.right.empty()) {
        return false;
    }
    auto visible = [&]() {
        std::vector<std::string> words;
        if (!ctx->composition().empty()) {
            if (auto menu = ctx->composition().back().menu) {
                std::unique_ptr<rime::Page> page(menu->CreatePage(active->schema()->page_size(), 0));
                if (page) {
                    for (const auto &word : page->candidates) {
                        words.push_back(word->text());
                    }
                }
            }
        }
        return words;
    };
    auto before = visible();
    return ctx->RefreshNonConfirmedComposition() && visible() != before;
}
