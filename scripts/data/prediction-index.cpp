// Build compact phonetic indexes from the dictionaries installed on this machine.
#include <algorithm>
#include <cstdint>
#include <tuple>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <fcitx-utils/utf8.h>
#include <libime/core/languagemodel.h>

struct Continuation {
    float likelihood;
    std::string word;
    std::string reading;
};

void emitIndex(const char *prefix, const std::vector<std::string> &rows) {
    std::cout << "static constexpr char " << prefix << "Readings[] =\n\"\"\n";
    std::vector<size_t> offsets;
    size_t offset = 0;
    for (const auto &row : rows) {
        offsets.push_back(offset);
        offset += row.size() + 1;
        std::cout << '"';
        for (char ch : row) {
            if (ch == '"' || ch == '\\') std::cout << '\\';
            if (ch == '\t') std::cout << "\\t";
            else std::cout << ch;
        }
        std::cout << "\\0\"\n";
    }
    std::cout << ";\nstatic constexpr uint32_t " << prefix << "Offsets[] = {\n";
    for (auto at : offsets) std::cout << at << ", ";
    std::cout << "\n};\n";
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    libime::LanguageModel model(argv[1]);
    const auto &trie = model.languageModelFile()->predictionTrie();
    std::set<std::string> predicted;
    trie.foreach([&](auto, size_t size, auto cursor) {
        std::string key;
        trie.suffix(key, size, cursor);
        auto split = key.find('|');
        if (split != key.npos) predicted.insert(key.substr(split + 1));
        return true;
    });
    std::set<std::string> readings;
    std::map<std::string, std::vector<Continuation>> compounds;
    for (std::string line; std::getline(std::cin, line);) {
        std::istringstream in(line);
        std::string word, code;
        if (!(in >> word >> code) || code.find_first_not_of("abcdefghijklmnopqrstuvwxyz'") != code.npos)
            continue;
        auto length = fcitx::utf8::lengthValidated(word);
        if (length == 0 || length > 16) continue;
        if (predicted.count(word) && length <= 8) readings.insert(word + "\t" + code);
        // Retain lexical completions even if the model stores the expression
        // as separate tokens. Rank those behind strongly supported compounds.
        if (length < 4 || length > 9) continue;
        size_t syllable = 0;
        auto at = word.c_str();
        for (size_t n = 1; n <= 4 && n + 2 <= length; ++n) {
            at = fcitx::utf8::nextChar(at);
            syllable = code.find('\'', syllable);
            if (syllable == code.npos) break;
            ++syllable;
            if (n < 2) continue;
            auto prefix = word.substr(0, at - word.c_str());
            auto suffix = word.substr(at - word.c_str());
            if (model.index(prefix) == model.unknown() || model.index(suffix) == model.unknown()) continue;
            const bool known = model.index(word) != model.unknown();
            const float ratio = known ? model.singleWordScore(word) - model.singleWordScore(prefix) : -100.f;
            if (ratio >= -1.05f && ratio - model.singleWordScore(suffix) >= 2.0f)
                compounds[prefix].push_back({ratio, suffix, code.substr(syllable)});
            else if (n + 2 == length && model.singleWordScore(suffix) > -6.f)
                compounds[prefix].push_back({-10.f + model.singleWordScore(suffix), suffix, code.substr(syllable)});
        }
    }
    std::vector<std::string> entries;
    for (auto &[prefix, hits] : compounds) {
        std::sort(hits.begin(), hits.end(), [](const auto &a, const auto &b) {
            if (a.likelihood != b.likelihood) return a.likelihood > b.likelihood;
            return std::tie(a.word, a.reading) < std::tie(b.word, b.reading);
        });
        std::set<std::string> seen;
        for (const auto &hit : hits) {
            if (seen.insert(hit.word).second) entries.push_back(prefix + "\t" + hit.word + "\t" + hit.reading);
            if (seen.size() == 12) break;
        }
    }
    emitIndex("prediction", {readings.begin(), readings.end()});
    emitIndex("compound", entries);
}
