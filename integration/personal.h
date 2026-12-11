#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fcitx { class SurroundingText; }
struct LuneDesktopSnapshot;
struct LuneFollower {
    std::string word;
    std::string reading;
};

// Both queries use the background worker's latest published model.
std::vector<LuneFollower> lunePersonalFollowers(std::string_view previous);
std::vector<LuneFollower> lunePersonalRejected(std::string_view previous);

struct LuneTextPoint {
    int position = -1;
    std::string field, left, right;
};

struct LunePersonalChoice {
    std::string previous;
    LuneFollower selected;
    std::string spelling;
    double credit = 1;
    LuneTextPoint anchor;
};

// Per-input-context evidence. This data never leaves memory.
class LuneRevision {
public:
    void clear();
    bool active() const;
    void witness(const fcitx::SurroundingText *, const LuneDesktopSnapshot *);
    void erase(const fcitx::SurroundingText *, const LuneDesktopSnapshot *);
    bool selectedRange(const fcitx::SurroundingText *, const LuneDesktopSnapshot *, LuneTextPoint * = nullptr) const;
    void selectionGesture();
    bool selected() const { return active() && erasing_ && selecting_; }
    void beginSelection(const fcitx::SurroundingText *, const LuneDesktopSnapshot *);
    bool keepClientReset(const fcitx::SurroundingText *, const LuneDesktopSnapshot *) const;
    std::string_view previous(const LuneTextPoint &) const;
    void commit(const LunePersonalChoice &, const char *text);
private:
    LunePersonalChoice old_;
    std::chrono::steady_clock::time_point expiry_;
    bool witnessed_ = false, erasing_ = false, selecting_ = false;
};

// Capture the actual visible choice before Rime clears its composition.
LunePersonalChoice lunePersonalChoice(uintptr_t session, int index, bool global,
                                     LuneRevision &, const LuneDesktopSnapshot *);
