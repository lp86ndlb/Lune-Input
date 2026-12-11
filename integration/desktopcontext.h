#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <string_view>
#include <fcitx/surroundingtext.h>

namespace fcitx {
class EventDispatcher;
class InputContext;
class SurroundingText;
}

struct LuneDesktopSnapshot {
    fcitx::SurroundingText nearby;
    std::string field;
    int begin = -1, end = -1;
};

// Only the input context that produced this explicit commit owns this state.
class LuneSelection {
public:
    void remember(std::string_view word, const fcitx::SurroundingText *native,
                  const LuneDesktopSnapshot *desktop);
    std::string_view confirm(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop);
private:
    std::string word_, field_;
    std::string right_;
    int expected_ = -1;
};

// One worker per engine, started on the first request from a client without
// native surrounding text. Only the most recent composition needs an answer.
class LuneDesktopReader {
public:
    explicit LuneDesktopReader(fcitx::EventDispatcher &dispatcher) : dispatcher_(dispatcher) {}
    ~LuneDesktopReader();
    void request(fcitx::InputContext &input, std::weak_ptr<LuneDesktopSnapshot> target,
                 std::function<void()> refresh);

private:
    struct Request {
        std::string busAddress;
        std::string sender;
        std::weak_ptr<LuneDesktopSnapshot> target;
        std::function<void()> refresh;
    };
    void run();
    fcitx::EventDispatcher &dispatcher_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::optional<Request> pending_;
    std::thread worker_;
    bool stopping_ = false;
};
