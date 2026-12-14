#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct LuneUmlaut;
struct LuneTerm {
    std::string word, reading;
    double score;
    bool complete;
};

// Shared between schema instances. No input or previous words are cached.
class LuneDomains {
public:
    static std::shared_ptr<const LuneDomains> load();
    std::vector<LuneTerm> lookup(std::string_view input, std::string_view previous,
                                 const std::vector<std::string> &older) const;

    // Fill only the gap before an existing right-hand fragment. Both
    // vectors contain progressively longer Han fragments next to the caret.
    std::vector<LuneTerm> insertions(std::string_view input,
                                     const std::vector<std::string_view> &left,
                                     const std::vector<std::string_view> &right,
                                     const LuneUmlaut &umlaut) const;

private:
    struct Index;
    std::shared_ptr<Index> index_;
};
