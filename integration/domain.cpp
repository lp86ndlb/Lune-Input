#include "domain.h"
#include "typedwords.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <sys/stat.h>

#include <rime/config.h>
#include <rime/service.h>
#include <fcitx-utils/utf8.h>

namespace {
struct Entry {
    std::string word, reading;
    size_t pack;
    size_t length;
};
using Table = std::unordered_map<std::string, std::vector<Entry>>;

std::string spelling(std::string_view reading, bool initials) {
    std::string result;
    bool onset = true;
    for (char c : reading) {
        if (c != '\'' && (!initials || onset)) result += c;
        onset = c == '\'';
    }
    return result;
}

bool allHan(std::string_view word, std::vector<size_t> &offsets) {
    if (!fcitx::utf8::validate(word)) return false;
    const auto end = word.data() + word.size();
    for (auto p = word.data(); p < end;) {
        uint32_t cp;
        p = fcitx::utf8::getNextChar(p, end, &cp);
        if (!((cp >= 0x3400 && cp <= 0x9fff) || (cp >= 0x20000 && cp <= 0x323af))) return false;
        offsets.push_back(p - word.data());
    }
    return true;
}
} // namespace

struct LuneDomains::Index {
    Table suffix, shortCodes, stems;
    std::vector<Entry> terms;
    std::unordered_map<std::string, std::vector<size_t>> before;
    std::unordered_map<std::string, std::vector<size_t>> topics;
    size_t size = 0;

    void note(const std::string &word, size_t pack) {
        auto &ids = topics[word];
        if (ids.empty() || ids.back() != pack) ids.push_back(pack);
    }

    void add(const std::string &word, std::string code, size_t pack) {
        std::vector<size_t> ends;
        if (word.size() > 64 || code.empty() || code.size() > 95 ||
            code.front() == ' ' || code.back() == ' ' || code.find("  ") != code.npos ||
            code.find_first_not_of("abcdefghijklmnopqrstuvwxyz ") != code.npos ||
            !allHan(word, ends) || ends.size() < 2 || ends.size() > 12 ||
            std::count(code.begin(), code.end(), ' ') + 1 != int(ends.size())) return;
        std::replace(code.begin(), code.end(), ' ', '\'');
        note(word, pack);
        Entry full{word, code, pack, ends.size()};
        // Index by the actual suffix of the term, not by every possible
        // internal gap. Reuse the same row across all four context lengths.
        for (size_t n = 1; n <= 4 && n < ends.size(); ++n)
            before[word.substr(ends[ends.size() - n - 1])].push_back(terms.size());
        terms.push_back(full);
        if (ends.size() < 3) return;
        // Initials and exactly one untyped final syllable. Do not index a
        // one- or two-letter abbreviation as an entire technical phrase.
        if (ends.size() >= 4) {
            shortCodes[spelling(code, true)].push_back(full);
            stems[spelling(code.substr(0, code.rfind('\'')), false)].push_back(full);
        }
        size_t cut = code.find('\'');
        for (size_t n = 2; n < ends.size(); ++n) {
            cut = code.find('\'', cut + 1);
            const auto left = word.substr(0, ends[n - 1]);
            note(left, pack);
            if (ends.size() - n > 6) continue;
            auto rest = word.substr(ends[n - 1]);
            if (ends.size() - n >= 2) note(rest, pack);
            suffix[left + "\t" + code[cut + 1]].push_back(
                {std::move(rest), code.substr(cut + 1), pack, ends.size() - n});
        }
    }
};

std::shared_ptr<const LuneDomains> LuneDomains::load() {
    // The settings tool publishes the catalog atomically after the dictionaries.
    // Check its identity at schema creation only, never from the keystroke loop.
    static std::mutex mutex;
    static std::shared_ptr<LuneDomains> cached;
    static struct stat stamp{};
    const auto dir = rime::Service::instance().deployer().user_data_dir;
    const auto file = dir / "lune_lexicon.dict.yaml";
    struct stat st{};
    if (stat(file.c_str(), &st) != 0) return {};
    std::lock_guard<std::mutex> lock(mutex);
    if (cached && st.st_dev == stamp.st_dev && st.st_ino == stamp.st_ino &&
        st.st_mtim.tv_sec == stamp.st_mtim.tv_sec && st.st_mtim.tv_nsec == stamp.st_mtim.tv_nsec)
        return cached;
    rime::Config config;
    if (!config.LoadFromFile(file)) return {};
    auto tables = config.GetList("import_tables");
    if (!tables) return {};
    auto index = std::make_shared<Index>();
    // Keep pathological imports from using unbounded memory. Rime still serves
    // the complete dictionaries beyond this supplementary hint budget.
    size_t rows = 0;
    for (size_t i = 0; i < tables->size() && rows < 50000; ++i) {
        auto value = tables->GetValueAt(i);
        if (!value) continue;
        const auto &name = value->str();
        if ((name.find("lune_pack_") && name.find("lune_import_")) ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != name.npos) continue;
        std::ifstream stream(dir / (name + ".dict.yaml"));
        std::string line;
        bool body = false;
        auto pack = index->size++;
        while (rows < 50000 && std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!body) { body = line == "..."; continue; }
            if (line.empty() || line.front() == '#' || line.size() > 200) continue;
            auto tab = line.find('\t');
            if (tab == line.npos) continue;
            ++rows;
            index->add(line.substr(0, tab), line.substr(tab + 1, line.find('\t', tab + 1) - tab - 1), pack);
        }
    }
    auto result = std::make_shared<LuneDomains>();
    result->index_ = std::move(index);
    stamp = st;
    cached = result;
    return result;
}

std::vector<LuneTerm> LuneDomains::lookup(std::string_view input, std::string_view previous,
                                           const std::vector<std::string> &older) const {
    std::vector<LuneTerm> results;
    if (input.empty() || input.size() > 48 ||
        input.find_first_not_of("abcdefghijklmnopqrstuvwxyz'") != input.npos) return results;
    const auto &index = *index_;
    const auto raw = spelling(input, false);
    const auto key = previous.empty() || raw.empty() ? std::string{} : std::string(previous) + "\t" + raw.front();
    if ((key.empty() || !index.suffix.count(key)) &&
        (raw.size() < 4 || (!index.shortCodes.count(raw) && !index.stems.count(raw)))) return results;
    std::vector<double> weights(index.size, 0);
    auto boost = [&](const std::string &context, double weight) {
        auto it = index.topics.find(context);
        if (it == index.topics.end()) return;
        for (auto pack : it->second) weights[pack] += weight / it->second.size();
    };
    boost(std::string(previous), 1.0);
    for (size_t i = 0; i < older.size() && i < 2; ++i) boost(older[i], i ? .25 : .5);
    auto collect = [&](const Table &table, const std::string &key, double base) {
        auto it = table.find(key);
        if (it == table.end()) return;
        for (const auto &entry : it->second) {
            bool exact = &table == &index.suffix && spelling(entry.reading, false) == raw;
            results.push_back({entry.word, entry.reading,
                base + weights[entry.pack] + (exact ? 1.6 : 0.) - .19 * entry.length, exact});
        }
    };
    if (!key.empty()) collect(index.suffix, key, 6.0);
    if (raw.size() >= 4) {
        collect(index.shortCodes, raw, 3.3);
        collect(index.stems, raw, 4.2);
    }
    std::stable_sort(results.begin(), results.end(), [](const auto &a, const auto &b) {
        return a.score > b.score;
    });
    return results;
}

std::vector<LuneTerm> LuneDomains::insertions(std::string_view input,
                                               const std::vector<std::string_view> &left,
                                               const std::vector<std::string_view> &right,
                                               const LuneUmlaut &umlaut) const {
    std::vector<LuneTerm> results;
    if (input.empty() || input.size() > 48 || right.empty() ||
        input.find_first_not_of("abcdefghijklmnopqrstuvwxyz'") != input.npos) return results;
    const auto raw = spelling(input, false);
    if (raw.empty()) return results;
    const auto &index = *index_;
    for (size_t n = right.size(); n; --n) {
        const auto tail = right[n - 1];
        auto found = index.before.find(std::string(tail));
        if (found == index.before.end()) continue;
        for (auto id : found->second) {
            const auto &term = index.terms[id];
            std::string_view word(term.word), code(term.reading);
            word.remove_suffix(tail.size());
            for (size_t i = 0; i < n; ++i) code = code.substr(0, code.rfind('\''));
            // Prefer the longest matching left side, but allow insertion at
            // the beginning of a word even when unrelated text precedes it.
            for (size_t i = std::min(left.size(), term.length - n - 1) + 1; i; --i) {
                const auto head = i == 1 ? std::string_view{} : left[i - 2];
                if (word.substr(0, head.size()) != head) continue;
                auto missing = code;
                for (size_t j = 1; j < i; ++j) missing.remove_prefix(missing.find('\'') + 1);
                if (missing.front() != raw.front()) continue;
                const size_t chars = term.length - n - i + 1;
                const size_t nearby = n + i - 1;
                // One shared character is noisy. Never expand an initial
                // into a long phrase ahead of already committed text.
                if (nearby < 2 && chars < 2) continue;
                const bool complete = umlaut.fullReading(input, missing);
                if (!complete && (raw.size() < 2 || nearby < 2 || chars > 4)) continue;
                results.push_back({std::string(word.substr(head.size())), std::string(missing),
                                   (complete ? 7. : 3.5) + .45 * nearby - .12 * chars, complete});
            }
        }
    }
    std::stable_sort(results.begin(), results.end(), [](const auto &a, const auto &b) {
        return a.score > b.score;
    });
    return results;
}
