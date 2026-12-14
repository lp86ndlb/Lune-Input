#include "luneprivacy.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string_view>
#include <fcntl.h>
#include <unistd.h>
#include <rime/context.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <xcb/xcb.h>

namespace {
std::string appName(std::string name) {
    const auto start = name.find_last_of('/');
    if (start != std::string::npos) name.erase(0, start + 1);
    for (char &c : name) c = std::tolower(static_cast<unsigned char>(c));
    if (name == "msedge" || name == "microsoft-edge-stable" || name == "com.microsoft.edge")
        return "microsoft-edge";
    if (name == "chrome" || name == "google-chrome-stable" || name == "com.google.chrome")
        return "google-chrome";
    if (name == "chromium-browser" || name == "org.chromium.chromium") return "chromium";
    if (name == "brave") return "brave-browser";
    if (name == "org.mozilla.firefox" || name == "firefox-bin") return "firefox";
    return name;
}

bool excluded(const std::string &name, const std::string &list) {
    if (name.empty() || list.empty()) return false;
    std::string token;
    std::istringstream apps(list);
    while (std::getline(apps, token, ',')) {
        const auto first = token.find_first_not_of(" \t");
        if (first != std::string::npos &&
            appName(token.substr(first, token.find_last_not_of(" \t") - first + 1)) == name)
            return true;
    }
    return false;
}

bool browser(const std::string &app) {
    return app == "microsoft-edge" || app == "google-chrome" || app == "chromium" ||
           app == "firefox" || app == "brave-browser";
}

bool privateTitle(std::string_view title) {
    for (std::string_view suffix : {"[InPrivate] - Microsoft\u200b Edge", "[InPrivate] - Microsoft Edge",
                                   " - Incognito", " - 隐身模式", " - 无痕模式",
                                   "(Private Browsing)", "（隐私浏览）", "(隐私浏览)"}) {
        if (title.size() >= suffix.size() && title.substr(title.size() - suffix.size()) == suffix)
            return true;
    }
    return false;
}

template <typename T>
auto reply(T *value) {
    return std::unique_ptr<T, decltype(&std::free)>(value, std::free);
}

// Older Fcitx clients can omit their program name. Read WM_CLASS from the
// focused X11 window in that case, and only read titles of known browsers.
class FocusWindow {
public:
    bool isPrivate(const std::string &program, const std::string &list) {
        if (!std::getenv("DISPLAY")) return false;
        if (!connection_ || xcb_connection_has_error(connection_.get())) {
            connection_.reset(xcb_connect(nullptr, nullptr));
            if (!connection_ || xcb_connection_has_error(connection_.get())) return false;
            auto *c = connection_.get();
            auto name = reply(xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, 12, "_NET_WM_NAME"), nullptr));
            if (!name) return false;
            titleAtom_ = name->atom;
        }
        auto *c = connection_.get();
        auto focus = reply(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), nullptr));
        if (!focus) return false;
        auto win = focus->focus;
        for (int depth = 0; win > XCB_INPUT_FOCUS_POINTER_ROOT && depth < 8; ++depth) {
            auto klass = property(win, XCB_ATOM_WM_CLASS, 256);
            if (!klass.empty()) {
                const auto end = klass.find('\0');
                if (end == klass.npos || end + 1 >= klass.size()) return false;
                auto name = appName(klass.c_str() + end + 1);
                if (excluded(name, list)) return true;
                if (browser(name) && (program.empty() || program == name))
                    return privateTitle(property(win, titleAtom_, 4096));
                return false;
            }
            auto tree = reply(xcb_query_tree_reply(c, xcb_query_tree(c, win), nullptr));
            if (!tree || tree->parent == tree->root) break;
            win = tree->parent;
        }
        return false;
    }
private:
    std::string property(xcb_window_t window, xcb_atom_t atom, uint32_t words) {
        auto *c = connection_.get();
        auto data = reply(xcb_get_property_reply(
            c, xcb_get_property(c, false, window, atom, XCB_GET_PROPERTY_TYPE_ANY, 0, words), nullptr));
        if (!data || data->format != 8 || data->bytes_after || !data->value_len) return {};
        return {static_cast<const char *>(xcb_get_property_value(data.get())), data->value_len};
    }
    std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)> connection_{nullptr, xcb_disconnect};
    xcb_atom_t titleAtom_ = XCB_ATOM_NONE;
};
} // namespace

bool lunePrivateApplication(const std::string &application, const std::string &exclusions) {
    const auto app = appName(application);
    // Searching or deleting learned words in the settings dialog must not
    // teach them back to the model. GTK3 identifies this app via g_set_prgname.
    if (app == "io.github.lp86ndlb.luneinput.settings" || excluded(app, exclusions)) return true;
    if (!app.empty() && !browser(app) && exclusions.empty()) return false;
    static FocusWindow window;
    return window.isPrivate(app, exclusions);
}

bool luneIsPrivateSchema(uintptr_t id) {
    auto session = rime::Service::instance().GetSession(id);
    bool enabled = true;
    return session && session->schema() && session->context() &&
           session->context()->get_option("_incognito_mode") &&
           session->schema()->config()->GetBool("translator/enable_user_dict", &enabled) && !enabled;
}

bool lunePrivateSchema(uintptr_t id) {
    auto session = rime::Service::instance().GetSession(id);
    if (!session || !session->schema()) return false;
    // Schema configs are shared in librime. Detach before changing options
    // so ordinary sessions keep their dictionary and context settings.
    auto schema = std::make_unique<rime::Schema>(session->schema()->schema_id());
    std::stringstream contents;
    auto copy = std::make_unique<rime::Config>();
    if (!schema->config()->SaveToStream(contents) || !copy->LoadFromStream(contents) ||
        !copy->SetBool("translator/enable_user_dict", false) ||
        !copy->SetBool("lune/personal_learning", false) ||
        !copy->SetBool("lune/context_candidates", false)) return false;
    schema->set_config(copy.release());
    session->ApplySchema(schema.release());
    session->context()->set_option("_incognito_mode", true);
    return luneIsPrivateSchema(id);
}

std::string luneBackupUserDb(const std::string &rimeDir) {
    namespace fs = std::filesystem;
    const fs::path root(rimeDir), source = root / "luna_pinyin.userdb";
    std::error_code error;
    if (!fs::is_directory(fs::symlink_status(source, error)) ||
        !fs::is_regular_file(fs::symlink_status(source / "CURRENT", error))) return {};
    // LevelDB locks LOCK with fcntl. Never move a live or symlinked database.
    int lock = open((source / "LOCK").c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (lock < 0) return {};
    std::string result;
    std::string backup = (root / ".lune-backup-XXXXXX").string();
    if (lockf(lock, F_TLOCK, 0) == 0 && mkdtemp(backup.data())) {
        const auto destination = fs::path(backup) / source.filename();
        fs::rename(source, destination, error);
        if (!error) result = destination.string();
        else fs::remove(backup, error);
    }
    close(lock);
    return result;
}
