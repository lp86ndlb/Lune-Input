#pragma once

#include <string_view>

namespace rime { class Config; }

// Only accept the enabled syllables. A literal v is never expanded to u.
struct LuneUmlaut {
    explicit LuneUmlaut(rime::Config *config);
    bool allows(std::string_view typed, std::string_view syllable) const {
        return (lu && syllable == "lv" && typed == "lu") ||
               (nu && syllable == "nv" && typed == "nu");
    }
    bool fullReading(std::string_view typed, std::string_view reading) const;
    bool lu = false, nu = false;
};

void registerLuneTypedWords();
void registerLuneSingleChars();
