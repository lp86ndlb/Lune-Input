#include "suggestions.h"
#include "typedwords.h"
#include "personal.h"
#include "domain.h"
#include "personal-rime.h"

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
#include <libime/core/prediction.h>
#include <rime/algo/syllabifier.h>
#include <rime/dict/dictionary.h>
#include <rime/dict/user_dictionary.h>
#include <rime/gear/translator_commons.h>
#include <rime/language.h>
#include <array>
#include <unordered_map>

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

// Keep feedback on the composition, so simplification and word learning still
// receive the original native candidates. Only confirmed choices earn credit.
constexpr char forecastProperty[] = "_lune_context_forecast";

std::string forecastPrefix(std::string_view previous, const std::string &input) {
    return std::string(previous) + "\t" + input + "\t";
}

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

// Quantified minutes and seconds have the same completion even when the
// whole numeral is absent from the language model (e.g. 三十七分钟).
bool endsInTimeQuantity(const fcitx::SurroundingText *text) {
    if (!text || !text->isValid() || text->cursor() != text->anchor() || text->cursor() < 2)
        return false;
    const char *base = text->text().data();
    const char *start = fcitx_utf8_get_nth_char(base, text->cursor() - 2);
    const char *end = fcitx_utf8_get_nth_char(start, 2);
    uint32_t numeral, unit;
    const char *middle = fcitx::utf8::getNextChar(start, end, &numeral);
    fcitx::utf8::getNextChar(middle, end, &unit);
    if (unit != U'分' && unit != U'秒') return false;
    static constexpr std::u32string_view numerals = U"零〇一二两兩三四五六七八九十百千万萬亿億半几幾";
    return (numeral >= U'0' && numeral <= U'9') || (numeral >= U'０' && numeral <= U'９') ||
           numerals.find(numeral) != numerals.npos;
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

// In a 把 construction a short object can be followed by a verb and
// result complement. A single word match (扒门) misses this longer cue.
bool objectAndAction(const Tokens &right) {
    if (right.size() < 3) return false;
    constexpr std::u32string_view verbs = U"打关拿放写做收弄带拉推删改装换移搬清擦洗整理";
    constexpr std::u32string_view results = U"开上走好下掉完回出进到成给在干净";
    const auto text = right.back();
    for (size_t i = 1; i + 1 < right.size(); ++i) {
        const auto verb = fcitx::utf8::getChar(text.substr(right[i-1].size()));
        const auto result = fcitx::utf8::getChar(text.substr(right[i].size()));
        if (verbs.find(verb) != verbs.npos && results.find(result) != results.npos) return true;
    }
    return false;
}

rime::an<rime::Candidate> contextualWord(const libime::LanguageModel &model, const Neighbors &context,
             size_t segmentEnd, rime::CandidateList &words) {
    const auto left = contextCuts(model, context.left, true);
    const auto right = contextCuts(model, context.right, false);
    const float baseline = model.wordsScore(model.nullState(), left.front().remaining) +
                           model.wordsScore(model.nullState(), right.front().remaining);
    struct Scored {
        float score = std::numeric_limits<float>::lowest();
        float gain = 0;
        size_t index = 0;
    } best, second;
    float original = best.score;
    bool firstIsExact = false;
    std::vector<std::string> seen;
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
        const float grammar = text == "把" && objectAndAction(context.right) ? 2.f : 0.f;
        const float raw = contextualScore(model, left, text, right) + grammar;
        const float unigram = model.singleWordScore(text);
        // Calibrate across candidates of different frequency without making a
        // rare word win just because its relative lift is large.
        const float gain = raw - baseline - unigram;
        const float penalty = !context.right.empty() && gain >= 2.f ? .035f : .07f;
        const float score = raw - .20f * unigram - penalty * i;
        if (i == 0) original = score;
        if (score > best.score) {
            second = best;
            best = {score, gain, i};
        } else if (score > second.score) {
            second = {score, gain, i};
        }
    }
    // The start of a field has no left history. A strongly supported
    // right context alone can disambiguate a deeper homophone (班|主任).
    const bool hasRight = !context.right.empty();
    const bool twoSided = hasRight && !context.left.empty();
    const auto [score, gain, index] = best;
    const float margin = score - second.score;
    // When both 实验 and 试验 are credible, do not waste one slot on 是验.
    if (firstIsExact && hasRight && gain >= 2.f && second.gain >= 2.f &&
        second.score - original >= 1.f && margin < 1.2f) {
        const auto length = fcitx::utf8::length(words.front()->text());
        auto alternate = words[second.index];
        if (fcitx::utf8::length(words[index]->text()) == length &&
            fcitx::utf8::length(alternate->text()) == length) {
            std::rotate(words.begin(), words.begin() + index, words.begin() + index + 1);
            return alternate;
        }
    }
    const bool confident = (index == 1 && margin >= .25f) ||
        (twoSided && index > 0 && gain >= .9f && margin >= .35f) ||
        (hasRight && index > 0 && gain >= 1.45f && margin >= .45f);
    if (gain >= .45f && confident && firstIsExact &&
        fcitx::utf8::length(words.front()->text()) == fcitx::utf8::length(words[index]->text())) {
        std::rotate(words.begin(), words.begin() + index, words.begin() + index + 1);
        return words.front();
    }
    return gain >= 0.45f ? words[index] : nullptr;
}

#include "prediction_readings.inc"


// A spelling can stop after any syllable prefix. Each typed run starts at a
// syllable boundary, so initialisms work without accepting arbitrary substrings.
bool matchesReading(std::string_view typed, std::string_view reading, const LuneUmlaut &umlaut) {
    if (typed.empty() || typed.size() > 48) return false;
    std::array<bool,49> starts{}, next{};
    starts[0] = true;
    while (!reading.empty()) {
        const size_t sep = reading.find('\'');
        auto syllable = reading.substr(0, sep);
        next.fill(false);
        for (size_t i = 0; i < typed.size(); ++i) {
            if (!starts[i]) continue;
            const bool alternate = umlaut.allows(typed.substr(i, 2), syllable);
            for (size_t j = 0; j < syllable.size() && i+j < typed.size(); ++j) {
                if (!alternate && syllable[j] != typed[i+j]) break;
                size_t at = i+j+1;
                if (at == typed.size()) return true;
                if (typed[at] == '\'') {
                    if (sep == reading.npos) continue;
                    if (++at == typed.size()) return true;
                }
                next[at] = true;
            }
        }
        if (sep == reading.npos) break;
        starts = next;
        reading.remove_prefix(sep+1);
    }
    return false;
}

std::string_view matchingReading(const std::string &word, const std::string &typed, const LuneUmlaut &umlaut) {
    const auto end = std::end(predictionOffsets);
    auto it = std::lower_bound(std::begin(predictionOffsets), end, word, [](uint32_t offset, const auto &key) {
        std::string_view row(predictionReadings + offset);
        return row.substr(0, row.find('\t')) < key;
    });
    for (; it != end; ++it) {
        std::string_view row(predictionReadings + *it);
        auto separator = row.find('\t');
        if (separator == row.npos || row.substr(0, separator) != word) break;
        auto reading = row.substr(separator + 1);
        if (matchesReading(typed, reading, umlaut)) return reading;
    }
    return {};
}

using Word = rime::an<rime::Candidate>;

// Compare each source on one scale. Keep alternatives until after first-place
// decisions and negative feedback, so a duplicate can never consume slot two.
class Alternatives {
public:
    void add(Word item, double score) {
        if (!item) return;
        for (auto &hit : hits_) {
            if (hit.word->text() != item->text()) continue;
            hit.score = std::max(score, hit.score);
            return;
        }
        hits_.push_back({item, score});
    }
    bool contains(const Word &word) const {
        return std::any_of(hits_.begin(), hits_.end(), [&](const auto &hit) {
            return hit.word->text() == word->text();
        });
    }
    Word best(const Word &first, const std::vector<std::string> &rejected) const {
        const Hit *best = nullptr;
        for (const auto &hit : hits_) {
            if (hit.word->text() == first->text() ||
                std::find(rejected.begin(), rejected.end(), hit.word->text()) != rejected.end()) continue;
            if (!best || hit.score > best->score) best = &hit;
        }
        return best ? best->word : nullptr;
    }
private:
    struct Hit { Word word; double score; };
    std::vector<Hit> hits_;
};

class NextWord {
public:
    NextWord(rime::Engine *engine, const LuneUmlaut &umlaut) : engine_(engine), umlaut_(umlaut) {}

    void match(const libime::LanguageModel &model, std::string_view last,
                                     const std::string &typed, const rime::Segment &segment,
                                     const rime::CandidateList &words, const std::function<void(Word, std::string_view, double)> &offer) {
        if (last.empty() || typed.empty() || typed.size() > 48 ||
            typed.find_first_not_of("abcdefghijklmnopqrstuvwxyz'") != typed.npos) return;
        std::string previous(last);
        // A selected phrase can span several tokens. Back off to its final
        // known token, using only the four adjacent characters for segmentation.
        if (model.index(previous) == model.unknown()) {
            auto text = last;
            while (fcitx::utf8::length(text) > windowChars) text.remove_prefix(fcitx::utf8::nextChar(text.data()) - text.data());
            auto tokens = segmentWords(model, text);
            if (tokens.empty() || model.index(tokens.back()) == model.unknown()) return;
            previous.assign(tokens.back());
        }
        libime::Prediction predictor;
        predictor.setLanguageModel(&model);
        auto possible = predictor.predict({previous}, 24);
        const auto prior = model.singleWordScore(previous);
        unsigned count = 0;
        for (const auto &word : possible) {
            auto reading = matchingReading(word, typed, umlaut_);
            if (reading.empty()) continue;
            const auto gain = model.wordsScore(model.nullState(), {previous, word}) - prior - model.singleWordScore(word);
            if (gain < 0.9f) continue;
            if (auto result = candidate(word, reading, segment, words)) {
                offer(result, reading, 5.3 - .15 * count);
                if (++count == 3) break;
            }
        }
        // The model treats frequent compounds (e.g. 天气预报) as one token.
        // Their pronunciation-checked suffixes supplement split-token predictions.
        const auto end = std::end(compoundOffsets);
        auto it = std::lower_bound(std::begin(compoundOffsets), end, previous, [](uint32_t at, const auto &k) {
            std::string_view row(compoundReadings + at);
            return row.substr(0,row.find('\t')) < k;
        });
        count = 0;
        for (; it != end; ++it) {
            std::string_view row(compoundReadings + *it);
            auto split = row.find('\t');
            if (split == row.npos || row.substr(0, split) != previous) break;
            row.remove_prefix(split+1);
            split = row.find('\t');
            auto reading = row.substr(split+1);
            if (matchesReading(typed, reading, umlaut_)) {
                auto result = candidate(std::string(row.substr(0,split)), reading, segment, words);
                if (result) {
                    offer(result, reading, 4.9 - .15 * count);
                    if (++count == 3) break;
                }
            }
        }
        return;
    }

    bool strictlyOutranksFuzzy(const rime::an<rime::Candidate> &old, const rime::an<rime::Candidate> &exact,
                              const std::string &typed) {
        if (!prepared_) prepare();
        if (!language_ || typed.empty() || typed.size()>6) return false;
        auto first = rime::As<rime::Phrase>(rime::Candidate::GetGenuineCandidate(old));
        auto match = rime::As<rime::Phrase>(rime::Candidate::GetGenuineCandidate(exact));
        if (!first || !match || first->type() != "phrase" || first->code().size() != 1 ||
            match->code().size() != 1) return false;
        auto table = dictionary_->primary_table();
        const auto canonical = table->GetSyllableById(first->code().front());
        if (canonical == typed || table->GetSyllableById(match->code().front()) != typed) return false;
        auto normalized = [](std::string syllable) {
            if (syllable.size() >= 3 && syllable.compare(syllable.size()-2,2,"ng") == 0)
                syllable.pop_back();
            if (syllable.size() > 2 && (syllable[0] == 's' || syllable[0] == 'c' || syllable[0] == 'z') &&
                syllable[1] == 'h') syllable.erase(1,1);
            return syllable;
        };
        if (normalized(canonical) != normalized(typed)) return false;
        // Confirm this is actually an enabled reading in the user's prism.
        int id;
        if (!dictionary_->prism()->GetValue(typed, &id)) return false;
        auto options = dictionary_->prism()->QuerySpelling(id);
        for (; !options.exhausted(); options.Next())
            if (options.syllable_id() == first->code().front()) return true;
        return false;
    }

    void learned(std::string_view previous, const std::string &typed, const rime::Segment &segment,
                 const rime::CandidateList &words, Alternatives &picks) {
        unsigned found = 0;
        for (const auto &hit : lunePersonalFollowers(previous)) {
            Word value;
            if (!hit.reading.empty()) {
                if (!matchesReading(typed, hit.reading, umlaut_)) continue;
                value = candidate(hit.word, hit.reading, segment, words, true);
            } else {
                for (const auto &word : words) {
                    auto genuine = rime::Candidate::GetGenuineCandidate(word);
                    if (word->end() == segment.end && word->text() == hit.word &&
                        (genuine->type() == "phrase" || genuine->type() == "user_phrase")) {
                        value = word;
                        break;
                    }
                }
            }
            if (value) {
                picks.add(value, 8.5 + 2 * (hit.contextWords - 1) + std::min(hit.strength / 4., 1.9));
                if (++found == 4) break;
            }
        }
    }

    rime::an<rime::Candidate> candidate(const std::string &word, std::string_view reading,
                                          const rime::Segment &seg, const rime::CandidateList &words,
                                          bool includeLearned = false, bool fromPack = false) {
        auto found = std::find_if(words.begin(), words.end(), [&](const auto &c) {
            return c->end() == seg.end && c->text() == word;
        });
        if (found != words.end()) return *found;
        // Supply the canonical native phrase even when the first pinyin
        // syllable alone has hundreds of more frequent one-character hits.
        return phrase(word, reading, seg, words.front()->preedit(), includeLearned, fromPack);
    }

private:
    void prepare() {
        prepared_ = true;
        auto *dictionaries = rime::Dictionary::Require("dictionary");
        auto *filters = rime::Filter::Require("simplifier");
        if (!dictionaries || !filters) return;
        dictionary_.reset(dictionaries->Create(rime::Ticket(engine_, "translator")));
        simplifier_.reset(filters->Create(rime::Ticket(engine_, "simplifier")));
        if (!dictionary_ || !dictionary_->Load()) return;
        auto table = dictionary_->primary_table();
        for (uint32_t id = 0; id < table->metadata()->num_syllables; ++id)
            codes_.emplace(table->GetSyllableById(id), id);
        auto lang = dictionary_->name();
        engine_->schema()->config()->GetString("translator/user_dict", &lang);
        language_ = std::make_unique<rime::Language>(lang);
    }

    rime::an<rime::Candidate> phrase(const std::string &target, std::string_view reading,
                                     const rime::Segment &segment, const std::string &preedit, bool includeLearned, bool fromPack) {
        if (!prepared_) prepare();
        if (!language_ || !simplifier_) return nullptr;
        rime::Code code;
        while (!reading.empty()) {
            auto sep = reading.find('\'');
            auto id = codes_.find(std::string(reading.substr(0,sep)));
            if (id == codes_.end()) return nullptr;
            code.push_back(id->second);
            if (sep == reading.npos) break;
            reading.remove_prefix(sep+1);
        }
        // A checked suffix may not be an independent Rime dictionary entry.
        // Preserve the full canonical code for selection, learning and undo.
        if (fromPack) {
            auto entry = rime::New<rime::DictEntry>();
            entry->text = target;
            entry->code = code;
            entry->preedit = preedit;
            return rime::New<rime::Phrase>(language_.get(), "phrase", segment.start, segment.end, entry);
        }
        auto candidates = rime::New<rime::FifoTranslation>();
        if (includeLearned) {
            if (!user_) {
                auto component = rime::UserDictionary::Require("user_dictionary");
                if (component) user_.reset(component->Create(rime::Ticket(engine_, "translator")));
                if (user_ && user_->Load()) user_->Attach(dictionary_->primary_table(), dictionary_->prism());
            }
            if (user_ && user_->loaded()) {
                // Query the stored full pronunciation; the untyped syllables do
                // not belong to the current composition's consumed key span.
                rime::SyllableGraph graph;
                graph.input_length = graph.interpreted_length = code.size();
                for (size_t i = 0; i < code.size(); ++i) {
                    auto &edge = graph.edges[i][i + 1][code[i]];
                    edge.type = rime::kNormalSpelling;
                    edge.end_pos = i + 1;
                    graph.indices[i][code[i]].push_back(&edge);
                }
                auto entries = user_->Lookup(graph, 0, code.size());
                if (entries) {
                    auto found = entries->find(code.size());
                    if (found != entries->end()) {
                        auto &hits = found->second;
                        for (unsigned n = 0; n < 64 && !hits.exhausted(); ++n, hits.Next()) {
                            auto entry = hits.Peek();
                            if (!entry || entry->code != code) continue;
                            entry->preedit = preedit;
                            candidates->Append(rime::New<rime::Phrase>(language_.get(), "user_phrase",
                                                                      segment.start, segment.end, entry));
                        }
                    }
                }
            }
        }
        for (const auto &table : dictionary_->tables()) {
            auto entries = table->QueryPhrases(code);
            for (unsigned n = 0; !entries.exhausted() && n < 64; ++n, entries.Next()) {
                if (entries.code() != code) continue;
                auto entry = rime::New<rime::DictEntry>();
                entry->text = table->GetEntryText(*entries.entry());
                entry->code = code;
                entry->weight = entries.entry()->weight;
                entry->preedit = preedit;
                candidates->Append(rime::New<rime::Phrase>(language_.get(), "phrase",
                                                          segment.start, segment.end, entry));
            }
        }
        if (candidates->exhausted()) return nullptr;
        rime::CandidateList prior;
        auto display = simplifier_->Apply(candidates, &prior);
        while (!display->exhausted()) {
            auto word = display->Peek();
            if (word && word->text() == target) return word;
            display->Next();
        }
        return nullptr;
    }

    rime::Engine* engine_;
    const LuneUmlaut &umlaut_;
    bool prepared_ = false;
    std::unique_ptr<rime::UserDictionary> user_;
    std::unique_ptr<rime::Dictionary> dictionary_;
    std::unique_ptr<rime::Filter> simplifier_;
    std::unique_ptr<rime::Language> language_;
    std::unordered_map<std::string, int> codes_;
};

// If the shorter word itself completes an established compound and all its
// syllables have been explicitly typed, keep it ahead of its longer extension.
rime::an<rime::Candidate> completedCompound(const libime::LanguageModel &model,
        std::string_view last, const std::string &typed, std::string_view reading,
        const rime::Segment &segment, const rime::CandidateList &words,
        const rime::an<rime::Candidate> &forecast) {
    const auto &predicted = forecast->text();
    for (const auto &candidate : words) {
        const auto &shortWord = candidate->text();
        if (candidate->end() != segment.end || shortWord.empty() || shortWord.size() >= predicted.size() ||
            predicted.compare(0,shortWord.size(),shortWord) != 0) continue;
        std::string normalized;
        std::string_view rest = reading;
        bool complete = true;
        for (size_t j = 0; j < fcitx::utf8::length(shortWord); ++j) {
            auto split = rest.find('\'');
            if (split == rest.npos) { complete = false; break; }
            normalized += rest.substr(0,split);
            rest.remove_prefix(split+1);
        }
        std::string raw;
        for (auto ch : typed) if (ch != '\'') raw += ch;
        if (!complete || raw != normalized) continue;
        std::string stem(last), whole = stem + shortWord;
        if (model.index(whole) == model.unknown() || model.index(stem) == model.unknown() ||
            model.index(shortWord) == model.unknown()) continue;
        const float shorter = model.singleWordScore(whole);
        const float ratio = shorter - model.singleWordScore(stem);
        const auto longer = stem + predicted;
        if (ratio >= -1.05f && ratio - model.singleWordScore(shortWord) >= 2.f &&
            (model.index(longer) == model.unknown() || shorter >= model.singleWordScore(longer))) {
            return candidate;
        }
    }
    return nullptr;
}

// A confirmed rewrite is local to one predecessor. An equally long phonetic
// alternative can take the rejected slot. Keep the old word within reach.
void applyRewrites(rime::CandidateList &words, const Word &suggested,
                   const std::vector<std::string> &rejected,
                   size_t end) {
    if (rejected.empty()) return;
    auto avoid = [&](const auto &word) {
        return word && std::find(rejected.begin(), rejected.end(), word->text()) != rejected.end();
    };
    for (size_t slot = 0; slot < std::min<size_t>(2, words.size()); ++slot) {
        if (!avoid(words[slot]) || words[slot]->end() != end) continue;
        auto length = fcitx::utf8::length(words[slot]->text());
        auto fits = [&](const auto &word) {
            auto genuine = rime::Candidate::GetGenuineCandidate(word);
            return !avoid(word) && word->end() == end && fcitx::utf8::length(word->text()) == length &&
                   (genuine->type() == "phrase" || genuine->type() == "user_phrase" || genuine->type() == "sentence");
        };
        auto first = words.begin() + slot + 1;
        auto last = words.begin() + std::min(words.size(), slot + 5);
        auto better = suggested && fits(suggested)
            ? std::find_if(first, words.end(), [&](const auto &word) { return word->text() == suggested->text(); })
            : words.end();
        if (better == words.end()) {
            better = std::find_if(first, last, fits);
            if (better == last) continue;
        }
        std::rotate(words.begin() + slot, better, better + 1);
    }
}

class LuneSuggestions : public rime::Filter {
public:
    explicit LuneSuggestions(const rime::Ticket &ticket)
        : Filter(ticket), umlaut_(ticket.schema->config()), next_(ticket.engine, umlaut_) {
        auto *config = engine_->schema()->config();
        config->GetBool("lune/symbol_candidates", &symbols_);
        config->GetBool("lune/context_candidates", &context_);
        std::string dictionary;
        if (context_ && config->GetString("translator/dictionary", &dictionary) && dictionary == "lune_lexicon")
            domains_ = LuneDomains::load();
    }

    bool AppliesToSegment(rime::Segment *segment) override {
        auto *ctx = engine_->context();
        return (symbols_ || context_) && engine_->schema()->page_size() >= 2 &&
               segment->end == ctx->input().size() && ctx->caret_pos() == segment->end &&
               segment->HasTag("abc");
    }

    rime::an<rime::Translation> Apply(rime::an<rime::Translation> source, rime::CandidateList *) override {
        auto *ctx = engine_->context();
        if (!ctx->get_property(forecastProperty).empty()) ctx->set_property(forecastProperty, "");
        if (source->exhausted()) {
            return source;
        }
        auto &segment = ctx->composition().back();
        segment.tags.erase(luneSuggestedTag);
        rime::an<rime::ConfigList> symbols;
        if (symbols_) {
            auto code = ctx->input().substr(segment.start);
            code.erase(std::remove(code.begin(), code.end(), '\''), code.end());
            if (!code.empty() && code.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos) {
                symbols = engine_->schema()->config()->GetList("lune/symbols/" + code);
            }
        }
        auto observed = context_ && segment.start == 0 ? LuneInputScope::surrounding() : nullptr;
        auto context = neighbors(observed);
        auto selection = context_ && segment.start == 0 ? LuneInputScope::confirmedSelection(observed) : std::string_view{};
        auto *model = selection.empty() && context.left.empty() && context.right.empty() ? nullptr : chineseModel();
        const bool personal = !selection.empty() && context.right.empty() && lunePersonalEnabled(engine_->schema(), ctx);
        constexpr std::string_view timeReading = "zhong";
        const auto &typed = ctx->input();
        const bool timeUnit = context.right.empty() && typed.size() >= 2 &&
            timeReading.substr(0, typed.size()) == typed && endsInTimeQuantity(observed);
        std::vector<LuneTerm> terms;
        if (domains_ && segment.start == 0 && context.right.empty() && (typed.size() >= 4 || !selection.empty())) {
            std::vector<std::string> history;
            if (personal && LuneInputScope::revision()) history = LuneInputScope::revision()->history(selection);
            terms = domains_->lookup(typed, selection, history);
        } else if (domains_ && segment.start == 0 && !context.right.empty()) {
            terms = domains_->insertions(typed, context.left, context.right, umlaut_);
        }
        if (!symbols && !model && !personal && !timeUnit && terms.empty()) {
            return source;
        }
        rime::CandidateList words;
        const size_t limit = (model || personal || timeUnit || !terms.empty()) ? candidateLimit : 1;
        while (words.size() < limit && !source->exhausted()) {
            if (auto word = source->Peek()) {
                words.push_back(word);
            }
            source->Next();
        }
        if (words.empty()) {
            return source;
        }
        Alternatives picks;
        if (model && (!context.left.empty() || !context.right.empty()))
            picks.add(contextualWord(*model, context, segment.end, words), 4.5);
        if (model && context.right.empty() && !selection.empty()) {
            next_.match(*model, selection, typed, segment, words, [&](Word word, std::string_view reading, double score) {
                picks.add(word, score);
                auto exact = completedCompound(*model, selection, typed, reading, segment, words, word);
                if (!exact || exact->text() == words.front()->text()) return;
                if (next_.strictlyOutranksFuzzy(words.front(), exact, typed)) {
                    auto pos = std::find(words.begin(), words.end(), exact);
                    std::rotate(words.begin(), pos, pos + 1);
                }
                picks.add(exact, score + .1);
            });
        }
        // A fully spelled word may win first place if it consumes the same
        // number of Han characters and no second spelling-compatible term ties.
        // Prefixes and initials can only compete for the alternative.
        Word exactTerm;
        bool ambiguous = false;
        unsigned offers = 0;
        for (const auto &term : terms) {
            if (!matchesReading(typed, term.reading, umlaut_)) continue;
            auto item = next_.candidate(term.word, term.reading, segment, words, false, true);
            if (!item) continue;
            if (term.complete && (fcitx::utf8::length(term.word) >= 2 || !context.right.empty())) {
                if (!exactTerm) exactTerm = item;
                else if (exactTerm->text() != item->text()) ambiguous = true;
            }
            // Resolve equal-domain matches by the native frequency order.
            auto position = std::find(words.begin(), words.end(), item);
            auto rank = std::distance(words.begin(), position);
            picks.add(item, term.score + (position == words.end() ? 0. : .12 / (1 + rank)));
            if (++offers == 4) break;
        }
        if (timeUnit) {
            auto unit = next_.candidate("钟", timeReading, segment, words);
            if (unit) {
                auto clock = std::find(words.begin(), words.end(), unit);
                if (typed == timeReading && clock != words.end() && words.front()->end() == segment.end &&
                    fcitx::utf8::length(words.front()->text()) == 1) {
                    std::rotate(words.begin(), clock, clock + 1);
                }
                picks.add(unit, 8.);
            }
        }
        std::vector<std::string> rejected;
        if (personal) {
            next_.learned(selection, typed, segment, words, picks);
            for (const auto &hit : lunePersonalRejected(selection)) {
                if (matchesReading(typed, hit.reading, umlaut_)) rejected.push_back(hit.word);
            }
        }
        const auto &first = words.front();
        if (exactTerm && !ambiguous && exactTerm->text() != first->text() &&
            first->end() == segment.end && !first->text().empty() && isHan(fcitx::utf8::getChar(first->text())) &&
            fcitx::utf8::length(first->text()) == fcitx::utf8::length(exactTerm->text()) &&
            std::find(rejected.begin(), rejected.end(), exactTerm->text()) == rejected.end()) {
            auto found = std::find(words.begin(), words.end(), exactTerm);
            if (found == words.end()) words.insert(words.begin(), exactTerm);
            else std::rotate(words.begin(), found, found + 1);
        }
        applyRewrites(words, picks.best(words.front(), rejected), rejected, segment.end);
        const auto suggested = picks.best(words.front(), rejected);
        // A contextual choice, dictionary match or symbol is stronger evidence
        // than guessing that the user pressed a neighboring key.
        if (suggested || !terms.empty() || symbols) segment.tags.insert(luneSuggestedTag);
        // Hide a predictive alias such as 太小了吧 when the user already
        // has 吧 to the right of 太小了. Explicitly typed words stay selectable.
        if (!context.right.empty() && words.front()->end() == segment.end) {
            const auto prefix = words.front()->text();
            const auto right = context.right.back();
            auto redundant = [&](const Word &candidate) {
                auto phrase = rime::As<rime::Phrase>(rime::Candidate::GetGenuineCandidate(candidate));
                if (!phrase || !phrase->language() || phrase->language()->name() != "local_terms") return false;
                const auto text = candidate->text();
                return text.size() > prefix.size() && text.compare(0, prefix.size(), prefix) == 0 &&
                       right.substr(0, text.size() - prefix.size()) == std::string_view(text).substr(prefix.size());
            };
            words.erase(std::remove_if(words.begin() + 1, words.end(), redundant), words.end());
        }
        auto head = rime::New<rime::FifoTranslation>();
        if (personal) {
            auto predictions = forecastPrefix(selection, typed);
            bool predictedFirst = picks.contains(words.front());
            if (predictedFirst) predictions += words.front()->text() + "\t";
            if (suggested) predictions += suggested->text() + "\t";
            if (predictedFirst || suggested) ctx->set_property(forecastProperty, predictions);
        }
        head->Append(words.front());
        if (suggested) head->Append(suggested);
        if (symbols) {
            for (size_t i = 0; i < symbols->size(); ++i) {
                auto value = symbols->GetValueAt(i);
                if (value && !value->str().empty() && value->str() != words.front()->text() &&
                    (!suggested || value->str() != suggested->text())) {
                    head->Append(rime::New<rime::SimpleCandidate>(
                        "lune_symbol", segment.start, segment.end, value->str()));
                }
            }
        }
        for (size_t i = 1; i < words.size(); ++i) {
            if (!suggested || words[i]->text() != suggested->text()) head->Append(words[i]);
        }
        auto result = rime::New<rime::UnionTranslation>();
        *result += head;
        *result += source;
        return result;
    }

private:
    LuneUmlaut umlaut_;
    NextWord next_;
    std::shared_ptr<const LuneDomains> domains_;
    bool symbols_ = false;
    bool context_ = false;
};
} // namespace

bool luneWasForecast(rime::Context *ctx, std::string_view previous, std::string_view word) {
    if (ctx->caret_pos() != ctx->input().size() || word.empty()) return false;
    const auto record = ctx->get_property(forecastProperty);
    const auto prefix = forecastPrefix(previous, ctx->input());
    return record.compare(0, prefix.size(), prefix) == 0 &&
           record.find("\t" + std::string(word) + "\t", prefix.size() - 1) != std::string::npos;
}

LuneInputScope::LuneInputScope(fcitx::InputContext *input, Fallback fallback, Selection selected, const LuneRevision *revision)
    : previous_(currentScope), input_(input), fallback_(std::move(fallback)), selected_(std::move(selected)),
      revision_(revision) { currentScope = this; }
const LuneRevision *LuneInputScope::revision() { return currentScope ? currentScope->revision_ : nullptr; }
LuneInputScope::~LuneInputScope() { currentScope = previous_; }

const fcitx::SurroundingText *LuneInputScope::surrounding() {
    auto *ic = currentScope ? currentScope->input_ : nullptr;
    if (!ic || !ic->hasFocus() || ic->capabilityFlags().testAny(fcitx::CapabilityFlag::PasswordOrSensitive)) {
        return nullptr;
    }
    if (ic->capabilityFlags().test(fcitx::CapabilityFlag::SurroundingText)) {
        const auto &native = ic->surroundingText();
        // GTK3 has only one cursor offset for both ends. Check for an
        // omitted selection when editing before existing text, never at
        // the end of a buffer or when a client withheld its native text.
        if (ic->capabilityFlags().test(fcitx::CapabilityFlag::ClientUnfocusCommit) &&
            native.isValid() && native.cursor() == native.anchor() &&
            native.cursor() < fcitx::utf8::length(native.text())) {
            return currentScope->fallback_(&native);
        }
        return &native;
    }
    return currentScope->fallback_(nullptr);
}

std::string_view LuneInputScope::confirmedSelection(const fcitx::SurroundingText *observed) {
    if (!currentScope || !currentScope->selected_ || !currentScope->input_ || !currentScope->input_->hasFocus() ||
        currentScope->input_->capabilityFlags().testAny(fcitx::CapabilityFlag::PasswordOrSensitive)) return {};
    return currentScope->selected_(observed);
}

bool luneWantsContext(uintptr_t session) {
    auto active = rime::Service::instance().GetSession(session);
    bool enabled = false;
    return active && active->schema()->config()->GetBool("lune/context_candidates", &enabled) && enabled;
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
