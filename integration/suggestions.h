#pragma once

#include <cstdint>
#include <functional>
#include <string_view>

namespace fcitx { class InputContext; class SurroundingText; }

class LuneRevision;

// Rime filters run synchronously. Bind only the client that owns this operation.
class LuneInputScope {
public:
    using Fallback = std::function<const fcitx::SurroundingText *(const fcitx::SurroundingText *)>;
    using Selection = std::function<std::string_view(const fcitx::SurroundingText *)>;
    LuneInputScope(fcitx::InputContext *input, Fallback fallback, Selection selected = {},
                   const LuneRevision *revision = nullptr);
    ~LuneInputScope();
    LuneInputScope(const LuneInputScope &) = delete;
    LuneInputScope &operator=(const LuneInputScope &) = delete;
    static const LuneRevision *revision();
    static const fcitx::SurroundingText *surrounding();
    static std::string_view confirmedSelection(const fcitx::SurroundingText *);

private:
    const LuneInputScope *previous_;
    fcitx::InputContext *input_;
    Fallback fallback_;
    Selection selected_;
    const LuneRevision *revision_;
};

// Passed to later filters on the current segment, never across sessions.
inline constexpr char luneSuggestedTag[] = "lune_suggested";
void registerLuneSuggestions();
bool refreshLuneMenu(uintptr_t session);
bool luneWantsContext(uintptr_t session);
