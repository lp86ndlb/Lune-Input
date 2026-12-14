#include "desktopcontext.h"

#include <algorithm>
#include <chrono>
#include <tuple>
#include <utility>
#include <vector>
#include <fcitx-utils/dbus/bus.h>
#include <fcitx-utils/dbus/message.h>
#include <fcitx-utils/dbus/objectvtable.h>
#include <fcitx-utils/dbus/variant.h>
#include <fcitx-utils/eventdispatcher.h>
#include <fcitx-utils/utf8.h>
#include <fcitx/inputcontext.h>
#include <fcitx/surroundingtext.h>

namespace {
using namespace fcitx::dbus;
using Clock = std::chrono::steady_clock;
using Object = DBusStruct<std::string, ObjectPath>;
using Selection = DBusStruct<Object, int32_t, Object, int32_t, bool>;
using Attributes = std::vector<DictEntry<std::string, std::string>>;
using Integers = std::vector<int32_t>;
using Rule = DBusStruct<Integers, int32_t, Attributes, int32_t, Integers, int32_t,
                        std::vector<std::string>, int32_t, bool>;
constexpr char accessible[] = "org.a11y.atspi.Accessible";
constexpr char textInterface[] = "org.a11y.atspi.Text";
constexpr char root[] = "/org/a11y/atspi/accessible/root";
constexpr char dbusName[] = "org.freedesktop.DBus";
constexpr char dbusPath[] = "/org/freedesktop/DBus";
// AT-SPI wire constants for focused + editable, canonical order, MATCH_ALL.
constexpr uint32_t focusedEditable = (1u << 12) | (1u << 7);
constexpr uint32_t passwordRole = 40;
constexpr uint32_t paragraphRole = 73;
constexpr uint32_t sectionRole = 85;
constexpr uint32_t staticRole = 116;
constexpr uint32_t webDocumentRole = 95;
constexpr int32_t windowSize = 4;

struct Span {
    std::string left, right, field;
    int32_t begin = -1, end = -1, length = -1;
};

// All calls run off the input thread. Bound the whole lookup, including an
// unresponsive application, and abandon it when the composition goes away.
class Lookup {
public:
    Lookup(std::weak_ptr<LuneDesktopSnapshot> target, bool selectionOnly)
        : target_(std::move(target)), selectionOnly_(selectionOnly) {}

    template<typename... Args>
    Message call(Bus &bus, const std::string &owner, const std::string &path,
                 const char *iface, const char *method, const Args &...args) const {
        using namespace std::chrono;
        auto remaining = duration_cast<microseconds>(until_ - Clock::now()).count();
        if (target_.expired() || remaining <= 0) {
            return {};
        }
        auto msg = bus.createMethodCall(owner.c_str(), path.c_str(), iface, method);
        (msg << ... << args);
        return msg.call(std::min<int64_t>(remaining, 100000));
    }

    uint32_t pid(Bus &bus, const std::string &owner) const {
        uint32_t result = 0;
        call(bus, dbusName, dbusPath, dbusName, "GetConnectionUnixProcessID", owner) >> result;
        return result;
    }

    // Some Chromium versions report a collapsed Text.GetSelection after a
    // non-BMP character. The document exposes both endpoints in code points.
    bool documentSelection(Bus &bus, const std::string &owner, const std::string &field,
                           int32_t &begin, int32_t &end) const {
        std::string path = field;
        for (int depth = 0; depth < 24; ++depth) {
            Object parent;
            auto reply = call(bus, owner, path, "org.freedesktop.DBus.Properties", "Get", accessible, "Parent");
            if (reply.type() != MessageType::Reply ||
                !(reply >> Container(Container::Type::Variant, Signature("(so)")) >> parent) ||
                std::get<0>(parent.data()) != owner) {
                return false;
            }
            path = std::get<1>(parent.data()).path();
            uint32_t role = 0;
            call(bus, owner, path, accessible, "GetRole") >> role;
            if (!role || path == root) {
                return false;
            }
            if (role == webDocumentRole) {
                std::vector<Selection> ranges;
                call(bus, owner, path, "org.a11y.atspi.Document", "GetTextSelections") >> ranges;
                if (ranges.size() != 1) {
                    return false;
                }
                const auto &[first, start, last, finish, reversed] = ranges[0].data();
                if (std::get<0>(first.data()) != owner || std::get<1>(first.data()).path() != field ||
                    std::get<0>(last.data()) != owner || std::get<1>(last.data()).path() != field) {
                    return false;
                }
                begin = start;
                end = finish;
                return true;
            }
        }
        return false;
    }

    // Chromium exposes some contenteditable nodes as a single U+FFFC.
    // Follow only the link at the caret, and only to a direct, non-focusable
    // text child of this editor. Never walk other controls or paragraphs.
    std::string embeddedText(Bus &bus, const std::string &owner, const std::string &field,
                             int32_t offset, bool &isInline) const {
        constexpr char hypertext[] = "org.a11y.atspi.Hypertext";
        int32_t index = -1;
        call(bus, owner, field, hypertext, "GetLinkIndex", offset) >> index;
        if (index < 0) return {};
        Object link, object, parent;
        if (!(call(bus, owner, field, hypertext, "GetLink", index) >> link) ||
            std::get<0>(link.data()) != owner) return {};
        const auto &target = std::get<1>(link.data()).path();
        if (!(call(bus, owner, target, "org.a11y.atspi.Hyperlink", "GetObject", int32_t(0)) >> object) ||
            std::get<0>(object.data()) != owner) return {};
        const auto &child = std::get<1>(object.data()).path();
        auto reply = call(bus, owner, child, "org.freedesktop.DBus.Properties", "Get", accessible, "Parent");
        if (!(reply >> Container(Container::Type::Variant, Signature("(so)")) >> parent) ||
            std::get<0>(parent.data()) != owner || std::get<1>(parent.data()).path() != field) return {};
        uint32_t role = 0;
        call(bus, owner, child, accessible, "GetRole") >> role;
        if (role != paragraphRole && role != staticRole) return {};
        std::vector<uint32_t> state;
        call(bus, owner, child, accessible, "GetState") >> state;
        constexpr uint32_t editable = 1u << 7, focusable = 1u << 11;
        if (state.empty() || (state[0] & (editable | focusable)) != editable) return {};
        isInline = role == staticRole;
        return child;
    }

    std::optional<Span> read(Bus &bus, const std::string &owner, const ObjectPath &app) const {
        // Asking the active application's root about its attributes lets
        // Chromium publish its accessibility tree on demand.
        if (!selectionOnly_) call(bus, owner, app.path(), accessible, "GetAttributes");
        const Rule rule{Integers{static_cast<int32_t>(focusedEditable), 0}, 1, Attributes{}, 1,
                        Integers(4, 0), 1, std::vector<std::string>{}, 1, false};
        std::vector<Object> hits;
        for (int i = 0; i < 5; ++i) {
            auto reply = call(bus, owner, app.path(), "org.a11y.atspi.Collection", "GetMatches",
                              rule, uint32_t(1), int32_t(2), true);
            if (reply.type() != MessageType::Reply) {
                return {};
            }
            reply >> hits;
            if (selectionOnly_ || !hits.empty()) {
                break;
            }
            if (i != 4) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
        }
        if (hits.size() != 1 || std::get<0>(hits[0].data()) != owner) {
            return {};
        }
        const auto &path = std::get<1>(hits[0].data()).path();
        uint32_t role = 0;
        call(bus, owner, path, accessible, "GetRole") >> role;
        if (!role || role == passwordRole) {
            return {};
        }
        auto focused = [&]() {
            std::vector<uint32_t> state;
            call(bus, owner, path, accessible, "GetState") >> state;
            return !state.empty() && (state[0] & focusedEditable) == focusedEditable;
        };
        auto property = [&](const std::string &object, const char *name) {
            Variant value;
            call(bus, owner, object, "org.freedesktop.DBus.Properties", "Get", textInterface, name) >> value;
            return value.signature() == "i" ? value.dataAs<int32_t>() : -2;
        };
        if (!focused()) {
            return {};
        }
        int32_t selections = -1;
        call(bus, owner, path, textInterface, "GetNSelections") >> selections;
        // Native clients already gave us text. A collapsed GTK cursor is
        // ambiguous only when this same field actually has a selection.
        if (selectionOnly_ && selections != 1) return {};
        int32_t length = property(path, "CharacterCount");
        int32_t caret = property(path, "CaretOffset");
        int32_t begin = caret, end = caret;
        if (selections == 1) {
            auto selection = call(bus, owner, path, textInterface, "GetSelection", int32_t(0));
            if ((selection.type() != MessageType::Reply || !(selection >> begin >> end) ||
                 begin == end || (caret != begin && caret != end)) &&
                !documentSelection(bus, owner, path, begin, end)) {
                return {};
            }
            if (begin == end || (caret != begin && caret != end)) {
                return {};
            }
            if (begin > end) {
                std::swap(begin, end);
            }
        }
        if (selections < 0 || selections > 1 || length < 0 || begin < 0 || end > length || end < begin) {
            return {};
        }
        if (selectionOnly_ && end == length) return {};
        Span span;
        span.field = owner + path;
        span.begin = begin;
        span.end = end;
        span.length = length;
        // A failed read is not an empty suffix. Keep both sides from the
        // same caret, counting Unicode code points just like AT-SPI.
        auto readText = [&](const std::string &object, int32_t start, int32_t stop, std::string &value) {
            if (start == stop) return true;
            auto reply = call(bus, owner, object, textInterface, "GetText", start, stop);
            return reply.type() == MessageType::Reply && (reply >> value) &&
                   fcitx::utf8::lengthValidated(value) == static_cast<size_t>(stop - start);
        };
        // Resolve one visible formatting boundary, without expanding the
        // four-code-point budget or retaining a neighbouring paragraph.
        std::string child;
        int32_t childCaret = -2;
        const std::string *left = &path, *right = &path;
        if (role == sectionRole && !selections && caret < length) {
            int32_t ch = -1;
            call(bus, owner, path, textInterface, "GetCharacterAtOffset", caret) >> ch;
            if (ch == 0xfffc) {
                bool isInline = false;
                child = embeddedText(bus, owner, path, caret, isInline);
                if (child.empty()) return {};
                int32_t selected = -1;
                call(bus, owner, child, textInterface, "GetNSelections") >> selected;
                childCaret = property(child, "CaretOffset");
                length = property(child, "CharacterCount");
                if (selected != 0 || length < 0 || childCaret > length) return {};
                right = &child;
                if (childCaret >= 0) {
                    // The caret belongs to this paragraph. Offsets and
                    // correction evidence must stay local to its object.
                    left = &child;
                    begin = end = childCaret;
                    span.field = owner + child;
                    span.begin = span.end = childCaret;
                    span.length = length;
                } else if (isInline && childCaret == -1) {
                    // A bold/italic run immediately follows the editor caret.
                    end = 0;
                } else {
                    return {};
                }
            }
        }
        if (!readText(*left, std::max(0, begin - windowSize), begin, span.left) ||
            !readText(*right, end, end + std::min(windowSize, length - end), span.right) ||
            (!child.empty() && property(child, "CaretOffset") != childCaret) ||
            property(path, "CaretOffset") != caret || !focused()) {
            return {};
        }
        return span;
    }

private:
    std::weak_ptr<LuneDesktopSnapshot> target_;
    bool selectionOnly_;
    Clock::time_point until_ = Clock::now() + std::chrono::milliseconds(320);
};

std::optional<Span> readClient(const Lookup &lookup, const std::string &busAddress,
                               const std::string &sender) {
    Bus session(busAddress);
    if (!session.isOpen()) {
        return {};
    }
    auto client = lookup.pid(session, sender);
    if (!client) {
        return {};
    }
    std::string address;
    lookup.call(session, "org.a11y.Bus", "/org/a11y/bus", "org.a11y.Bus", "GetAddress") >> address;
    if (address.empty()) {
        return {};
    }
    Bus bus(address);
    if (!bus.isOpen()) {
        return {};
    }
    std::vector<Object> apps;
    lookup.call(bus, "org.a11y.atspi.Registry", root, accessible, "GetChildren") >> apps;
    for (const auto &app : apps) {
        const auto &[owner, path] = app.data();
        // Match the actual sender of this key, even with several profiles or
        // applications that report the same program name.
        if (!owner.empty() && owner.front() == ':' && lookup.pid(bus, owner) == client) {
            return lookup.read(bus, owner, path);
        }
    }
    return {};
}
} // namespace

void LuneDesktopReader::request(fcitx::InputContext &input, std::weak_ptr<LuneDesktopSnapshot> target,
                                std::function<void()> refresh, bool selectionOnly) {
    auto *object = dynamic_cast<fcitx::dbus::ObjectVTableBase *>(&input);
    if (!object || !object->bus() || !object->currentMessage()) {
        return;
    }
    auto sender = object->currentMessage()->sender();
    if (sender.empty() || sender.front() != ':') {
        return;
    }
    std::lock_guard lock(mutex_);
    pending_ = Request{object->bus()->address(), std::move(sender), std::move(target), std::move(refresh), selectionOnly};
    if (!worker_.joinable()) {
        worker_ = std::thread([this] { run(); });
    }
    wake_.notify_one();
}

LuneDesktopReader::~LuneDesktopReader() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        pending_.reset();
    }
    wake_.notify_one();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void LuneDesktopReader::run() {
    for (;;) {
        Request job;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stopping_ || pending_.has_value(); });
            if (stopping_) {
                return;
            }
            job = std::move(*pending_);
            pending_.reset();
        }
        try {
            if (job.target.expired()) {
                continue;
            }
            if (auto span = readClient(Lookup{job.target, job.selectionOnly}, job.busAddress, job.sender)) {
                dispatcher_.schedule([job = std::move(job), span = std::move(*span)] {
                    if (auto text = job.target.lock()) {
                        auto at = fcitx::utf8::length(span.left);
                        text->nearby.setText(span.left + span.right, at, at);
                        text->field = span.field;
                        text->begin = span.begin;
                        text->end = span.end;
                        text->length = span.length;
                        job.refresh();
                    }
                });
            }
        } catch (const std::exception &) {
            // This client or its accessibility service may have exited.
        }
    }
}

namespace {
// Keep at most four characters on the right to detect an edit at the same offset.
std::string rightEdge(const fcitx::SurroundingText &text, unsigned offset) {
    const char *first = fcitx_utf8_get_nth_char(text.text().data(), offset);
    const char *end = text.text().data() + text.text().size();
    const char *p = first;
    for (int i = 0; i < windowSize && p < end; ++i) {
        uint32_t ch;
        p = fcitx::utf8::getNextChar(p, end, &ch);
    }
    return std::string(first, p);
}
}

// GTK3 can expose only the active end of a selection. Trust the AT-SPI
// range only while the native buffer still agrees at both of its edges.
bool LuneDesktopSnapshot::matchesSelection(const fcitx::SurroundingText &native) const {
    if (begin < 0 || end <= begin || end >= length || !nearby.isValid() ||
        !native.isValid() || native.cursor() != native.anchor() ||
        (native.cursor() != static_cast<unsigned>(begin) && native.cursor() != static_cast<unsigned>(end)) ||
        fcitx::utf8::length(native.text()) != static_cast<size_t>(length)) return false;
    const char *start = fcitx_utf8_get_nth_char(native.text().data(), std::max(0, begin - windowSize));
    const char *stop = fcitx_utf8_get_nth_char(start, std::min(windowSize, begin));
    return std::string(start, stop) + rightEdge(native, end) == nearby.text();
}

void LuneSelection::remember(std::string_view word, const fcitx::SurroundingText *native,
                             const LuneDesktopSnapshot *desktop) {
    *this = {};
    if (word.empty() || word.size() > 64 || fcitx::utf8::lengthValidated(word) > 16) return;
    const char *end = word.data() + word.size();
    int length = 0;
    for (auto p = word.data(); p < end; ++length) {
        uint32_t ch;
        p = fcitx::utf8::getNextChar(p, end, &ch);
        if (!((ch >= 0x3400 && ch <= 0x4dbf) || (ch >= 0x4e00 && ch <= 0x9fff) ||
              (ch >= 0x20000 && ch <= 0x323af))) return;
    }
    word_ = word;
    if (native && native->isValid()) {
        expected_ = std::min(native->cursor(), native->anchor()) + length;
        right_ = rightEdge(*native, std::max(native->cursor(), native->anchor()));
    } else if (desktop && desktop->begin >= 0) {
        expected_ = desktop->begin + length;
        field_ = desktop->field;
        right_ = rightEdge(desktop->nearby, desktop->nearby.cursor());
    } else {
        // A subsequent matching suffix alone cannot establish the same field.
        word_.clear();
    }
}

std::string_view LuneSelection::confirm(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop) {
    if (word_.empty() || !nearby || !nearby->isValid()) return {};
    const unsigned at = nearby->cursor();
    const bool isDesktop = desktop && &desktop->nearby == nearby;
    const int position = isDesktop ? desktop->begin : static_cast<int>(at);
    const char *caret = fcitx_utf8_get_nth_char(nearby->text().data(), at);
    std::string_view prefix(nearby->text().data(), caret - nearby->text().data());
    std::string_view suffix = word_;
    // AT-SPI returns the nearest four characters; full selection identity
    // comes from its field and absolute caret, not the truncated text alone.
    if (isDesktop && !field_.empty() && suffix.size() > prefix.size()) {
        suffix.remove_prefix(suffix.size() - prefix.size());
    }
    if (nearby->anchor() != at || (isDesktop && desktop->begin != desktop->end) ||
        (expected_ >= 0 && (isDesktop != !field_.empty() || position != expected_ ||
         (isDesktop && field_ != desktop->field) || right_ != rightEdge(*nearby, at))) ||
        suffix.empty() || suffix.size() > prefix.size() ||
        prefix.substr(prefix.size() - suffix.size()) != suffix) {
        *this = {};
        return {};
    }
    return word_;
}
