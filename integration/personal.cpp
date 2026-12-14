#include "personal.h"
#include "personal-rime.h"
#include "suggestions.h"
#include "desktopcontext.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <glib.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sqlite3.h>
#include <fcitx-utils/utf8.h>
#include <rime/context.h>
#include <rime/dict/dictionary.h>
#include <rime/gear/translator_commons.h>
#include <rime/language.h>
#include <rime/schema.h>
#include <rime/service.h>
#include <rime/ticket.h>

namespace {
using Clock = std::chrono::steady_clock;
using Followers = std::vector<LuneFollower>;
using Keys = std::vector<std::string>;
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

struct Observation {
    Keys keys;
    LuneFollower selected, replaced;
    double credit, revoked;
    bool correctedReplacement;
};
using Batch = std::deque<Observation>;
std::atomic<uint64_t> generation = 1;

Keys contextKeys(std::string_view previous, const Keys &earlier) {
    Keys result{std::string(previous)};
    std::string prefix;
    for (const auto &word : earlier) {
        // A delimiter preserves word boundaries. Only the most recent word
        // stays readable, so the same pair can be managed across all contexts.
        prefix += word + "\t";
        auto digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, prefix.c_str(), prefix.size());
        result.push_back(result.front() + "\t" + digest);
        g_free(digest);
    }
    return result;
}

bool hanWord(std::string_view word) {
    if (word.empty() || word.size() > 64 || fcitx::utf8::lengthValidated(word) > 16) return false;
    auto end = word.data() + word.size();
    for (auto p = word.data(); p < end;) {
        uint32_t c;
        p = fcitx::utf8::getNextChar(p, end, &c);
        if (!((c >= 0x3400 && c <= 0x4dbf) || (c >= 0x4e00 && c <= 0x9fff) ||
              (c >= 0x20000 && c <= 0x323af))) return false;
    }
    return true;
}

std::filesystem::path storagePath() {
    if (auto data = std::getenv("XDG_DATA_HOME"); data && *data == '/')
        return std::filesystem::path(data) / "fcitx5/lune/personal/word-pairs.sqlite3";
    if (auto home = std::getenv("HOME"); home && *home == '/')
        return std::filesystem::path(home) / ".local/share/fcitx5/lune/personal/word-pairs.sqlite3";
    return {};
}

bool execute(sqlite3 *db, const char *sql) {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

Database openDatabase(const std::filesystem::path &path) {
    Database db(nullptr, sqlite3_close_v2);
    if (path.empty()) return db;
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error || chmod(path.parent_path().c_str(), 0700) != 0) return db;
    const int file = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) return db;
    bool privateFile = fchmod(file, 0600) == 0;
    close(file);
    if (!privateFile) return db;
    sqlite3 *raw = nullptr;
    int rc = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr);
    db.reset(raw);
    if (rc == SQLITE_OK) {
        sqlite3_busy_timeout(db.get(), 500);
        if (execute(db.get(), "PRAGMA secure_delete=ON") && execute(db.get(), "BEGIN IMMEDIATE") &&
            execute(db.get(), "CREATE TABLE IF NOT EXISTS pairs (previous TEXT NOT NULL, word TEXT NOT NULL,"
                "reading TEXT NOT NULL, hits INTEGER NOT NULL, strength REAL NOT NULL, updated INTEGER NOT NULL,"
                "mistakes INTEGER NOT NULL DEFAULT 0,aversion REAL NOT NULL DEFAULT 0,replacements INTEGER NOT NULL DEFAULT 0,avoid_reading TEXT NOT NULL DEFAULT '',"
                "PRIMARY KEY(previous,word)) WITHOUT ROWID")) {
            bool ready = true;
            // Upgrade personal data written by the initial count-only model.
            for (const auto &column : {"mistakes INTEGER", "aversion REAL", "replacements INTEGER", "prior_aversion REAL"}) {
                std::string definition(column), name = definition.substr(0, definition.find(' '));
                if (sqlite3_table_column_metadata(db.get(), nullptr, "pairs", name.c_str(), nullptr, nullptr,
                                                   nullptr, nullptr, nullptr) != SQLITE_OK) {
                    ready &= execute(db.get(), ("ALTER TABLE pairs ADD COLUMN " + definition + " NOT NULL DEFAULT 0").c_str());
                }
            }
            if (sqlite3_table_column_metadata(db.get(), nullptr, "pairs", "avoid_reading", nullptr, nullptr,
                                               nullptr, nullptr, nullptr) != SQLITE_OK)
                ready &= execute(db.get(), "ALTER TABLE pairs ADD COLUMN avoid_reading TEXT NOT NULL DEFAULT ''");
            if (ready && execute(db.get(), "CREATE INDEX IF NOT EXISTS pairs_recent ON pairs(updated DESC)") &&
                execute(db.get(), "COMMIT")) return db;
            execute(db.get(), "ROLLBACK");
        }
    }
    db.reset();
    return db;
}

Statement prepare(sqlite3 *db, const char *sql) {
    sqlite3_stmt *raw = nullptr;
    sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    return Statement(raw, sqlite3_finalize);
}

bool updateCounts(sqlite3 *db, const Batch &batch) {
    // Keep the physical hit count separate from accepted support. Save the
    // previous aversion so an immediate correction also rolls back forgiveness.
    auto insert = prepare(db, "INSERT INTO pairs(previous,word,reading,hits,strength,updated,replacements) "
        "VALUES(?1,?2,?3,1,?4,unixepoch(),?5) ON CONFLICT(previous,word) DO UPDATE SET "
        "reading=CASE WHEN excluded.reading='' THEN reading ELSE excluded.reading END,hits=hits+1,"
        "strength=excluded.strength+strength/(1.0+max(0,excluded.updated-updated)/3888000.0),"
        "replacements=replacements+excluded.replacements,"
        "prior_aversion=aversion/(1.0+max(0,excluded.updated-updated)/604800.0),"
        "aversion=max(0,aversion/(1.0+max(0,excluded.updated-updated)/604800.0)-1),updated=excluded.updated");
    auto deduct = prepare(db, "UPDATE pairs SET mistakes=mistakes+1, avoid_reading=?3, "
        "strength=max(0,(strength-?4)/(1.0+max(0,unixepoch()-updated)/3888000.0)-0.5),"
        "replacements=max(0,replacements-?5),"
        "aversion=min(3,1+prior_aversion/(1.0+max(0,unixepoch()-updated)/604800.0)),updated=unixepoch() "
        "WHERE previous=?1 AND word=?2 AND hits>mistakes");
    if (!insert || !deduct || !execute(db, "BEGIN IMMEDIATE")) return false;
    for (const auto &item : batch) {
        for (const auto &key : item.keys) {
            auto apply = [&](sqlite3_stmt *stmt, const LuneFollower &word, double credit, bool correction) {
                sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 2, word.word.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 3, word.reading.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_double(stmt, 4, credit);
                sqlite3_bind_int(stmt, 5, correction);
                bool done = sqlite3_step(stmt) == SQLITE_DONE;
                sqlite3_reset(stmt);
                return done;
            };
            const bool revised = !item.replaced.word.empty();
            if ((revised && !apply(deduct.get(), item.replaced, item.revoked, item.correctedReplacement)) ||
                !apply(insert.get(), item.selected, item.credit, revised)) {
                execute(db, "ROLLBACK");
                return false;
            }
        }
    }
    if (execute(db, "COMMIT")) return true;
    execute(db, "ROLLBACK");
    return false;
}

struct Context {
    Followers accepted, rejected;
    Clock::time_point refreshAfter = Clock::now() + std::chrono::minutes(30);
};

// Each query is local to one changed or newly requested context. The worker
// uses the primary key and never sorts the entire history after a keystroke.
Statement readStatement(sqlite3 *db) {
    return prepare(db, "SELECT word,reading,strength/(1.0+max(0,unixepoch()-updated)/3888000.0) AS score,"
        "aversion/(1.0+max(0,unixepoch()-updated)/604800.0) AS avoid,avoid_reading FROM pairs "
        "WHERE previous=?1 AND (((hits-mistakes>=2 OR (hits>mistakes AND replacements>0)) AND score>=1.25) "
        "OR avoid>=0.60) ORDER BY score DESC,updated DESC,word LIMIT 64");
}

struct Maintenance {
    std::string action, previous, word;
    std::promise<bool> finished;
};

bool removeHistory(sqlite3 *db, const Maintenance &command) {
    if (command.action == "clear") return execute(db, "DELETE FROM pairs");
    // A TAB starts the hash for longer contexts. The range excludes all
    // other whole words that happen to start with the same characters.
    auto stmt = prepare(db, "DELETE FROM pairs WHERE word=?2 AND "
        "(previous=?1 OR (previous>=?1||char(9) AND previous<?1||char(10)))");
    if (!stmt) return false;
    sqlite3_bind_text(stmt.get(), 1, command.previous.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 2, command.word.c_str(), -1, SQLITE_TRANSIENT);
    return sqlite3_step(stmt.get()) == SQLITE_DONE;
}

class PersonalModel {
public:
    PersonalModel() : worker_([this] { run(); }) {}
    ~PersonalModel() {
        { std::lock_guard lock(mutex_); stopping_ = true; }
        wake_.notify_one();
        worker_.join();
    }

    Followers lookup(const Keys &keys, bool rejected) {
        Followers result;
        std::unordered_set<std::string> decided;
        std::lock_guard lock(mutex_);
        if (!pending_.empty()) idle_ = Clock::now();
        // The longest confirmed history wins ties for a particular word.
        // A confidently accepted long context can override a generic rejection.
        for (auto depth = keys.size(); depth > 0; --depth) {
            const auto &key = keys[depth-1];
            auto it = cache_.find(key);
            if ((it == cache_.end() || it->second.refreshAfter <= Clock::now()) &&
                misses_.size() < 256 && misses_.insert(key).second) wake_.notify_one();
            if (it == cache_.end()) continue;
            const auto &group = it->second;
            for (const auto &hit : rejected ? group.rejected : group.accepted) {
                if (decided.insert(hit.word).second) {
                    result.push_back(hit);
                    result.back().contextWords = static_cast<unsigned>(depth);
                }
            }
            for (const auto &hit : rejected ? group.accepted : group.rejected) decided.insert(hit.word);
        }
        return result;
    }

    void learn(const LunePersonalChoice &choice, const LunePersonalChoice *replaced) {
        Observation item{contextKeys(choice.previous, choice.earlier), choice.selected,
                         replaced ? replaced->selected : LuneFollower{}, choice.credit,
                         replaced ? replaced->credit : 0.0, replaced && replaced->corrected};
        {
            std::lock_guard lock(mutex_);
            pending_.push_back(std::move(item));
            if (pending_.size() > 4096) pending_.pop_front();
            idle_ = Clock::now();
        }
        wake_.notify_one();
    }

    bool maintain(Maintenance request) {
        auto finished = request.finished.get_future();
        {
            std::lock_guard lock(mutex_);
            if (stopping_ || command_) return false;
            command_ = std::make_unique<Maintenance>(std::move(request));
        }
        wake_.notify_one();
        return finished.get();
    }

private:
    void refresh(sqlite3_stmt *stmt, const std::string &key) {
        Context context;
        if (stmt) {
            sqlite3_bind_text(stmt, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            int rc;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                auto text = [&](int i) {
                    auto value = reinterpret_cast<const char *>(sqlite3_column_text(stmt, i));
                    return value ? value : "";
                };
                if (!hanWord(text(0))) continue;
                double avoid = sqlite3_column_double(stmt, 3);
                if (avoid >= 0.60) context.rejected.push_back({text(0), text(4), avoid});
                else if (context.accepted.size() < 32)
                    context.accepted.push_back({text(0), text(1), sqlite3_column_double(stmt, 2)});
            }
            sqlite3_reset(stmt);
            if (rc != SQLITE_DONE) return;
        }
        std::lock_guard lock(mutex_);
        if (!cache_.count(key)) {
            if (order_.size() >= 8192) {
                cache_.erase(order_.front());
                order_.pop_front();
            }
            order_.push_back(key);
        }
        cache_[key] = std::move(context);
        misses_.erase(key);
    }

    void run() {
        const auto path = storagePath();
        Database db(nullptr, sqlite3_close_v2);
        std::error_code error;
        if (std::filesystem::is_regular_file(path, error)) db = openDatabase(path);
        auto query = db ? readStatement(db.get()) : Statement(nullptr, sqlite3_finalize);
        if (query) {
            // Prewarm recent contexts. Older rows remain available on demand.
            auto recent = prepare(db.get(), "SELECT previous FROM pairs ORDER BY updated DESC LIMIT 512");
            std::unordered_set<std::string> warmed;
            while (recent && sqlite3_step(recent.get()) == SQLITE_ROW) {
                auto key = reinterpret_cast<const char *>(sqlite3_column_text(recent.get(), 0));
                if (key && warmed.insert(key).second) refresh(query.get(), key);
            }
        }
        for (;;) {
            Batch batch;
            std::unordered_set<std::string> dirty;
            std::unique_ptr<Maintenance> command;
            bool stop;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return stopping_ || command_ || !pending_.empty() || !misses_.empty(); });
                while (!stopping_ && !command_ && misses_.empty() && pending_.size() < 256 &&
                       Clock::now() < idle_ + std::chrono::milliseconds(650))
                    wake_.wait_until(lock, idle_ + std::chrono::milliseconds(650));
                stop = stopping_;
                command = std::move(command_);
                dirty.swap(misses_);
                if (stop || command || pending_.size() >= 256 ||
                    Clock::now() >= idle_ + std::chrono::milliseconds(650))
                    batch.swap(pending_);
            }
            const bool clear = command && command->action == "clear";
            const bool forget = command && command->action == "forget";
            // An absent file means an empty profile. A locked or inaccessible
            // database is different: retry on the next miss, never cache emptiness.
            bool absent = !db && std::filesystem::symlink_status(path, error).type()
                                    == std::filesystem::file_type::not_found;
            if (!db && (!absent || (!clear && !batch.empty()))) {
                db = openDatabase(path);
                if (db) absent = false;
            }
            if (db && !query) query = readStatement(db.get());
            bool success = clear || batch.empty() || (db && updateCounts(db.get(), batch));
            if (success && !clear) {
                for (const auto &item : batch) dirty.insert(item.keys.begin(), item.keys.end());
                batch.clear();
            }
            if (clear || forget) {
                // A clear should not briefly persist unflushed input. On failure
                // keep all pending observations so the user can safely retry.
                success = success && (absent || (db && removeHistory(db.get(), *command)));
                if (success) {
                    std::lock_guard lock(mutex_);
                    ++generation;
                    if (clear) {
                        cache_.clear();
                        order_.clear();
                        dirty.clear();
                    } else {
                        const auto prefix = command->previous + "\t";
                        for (auto &[key, context] : cache_) {
                            if (key != command->previous && key.compare(0, prefix.size(), prefix)) continue;
                            for (auto *list : {&context.accepted, &context.rejected}) {
                                list->erase(std::remove_if(list->begin(), list->end(), [&](const auto &hit) {
                                    return hit.word == command->word;
                                }), list->end());
                            }
                        }
                    }
                }
            }
            if (!success && !stop && !batch.empty()) {
                std::lock_guard lock(mutex_);
                pending_.insert(pending_.begin(), std::make_move_iterator(batch.begin()),
                                std::make_move_iterator(batch.end()));
                while (pending_.size() > 4096) pending_.pop_front();
            }
            if (query || absent) {
                for (const auto &key : dirty) refresh(query.get(), key);
            }
            if (command) command->finished.set_value(success && (db || absent));
            if (stop) return;
            if (!success || (!query && !absent)) {
                std::unique_lock lock(mutex_);
                wake_.wait_for(lock, std::chrono::seconds(2), [&] { return stopping_ || command_; });
            }
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::unordered_map<std::string, Context> cache_;
    std::unordered_set<std::string> misses_;
    std::deque<std::string> order_;
    Batch pending_;
    std::unique_ptr<Maintenance> command_;
    Clock::time_point idle_;
    bool stopping_ = false;
    std::thread worker_;
};

PersonalModel &model() {
    static PersonalModel instance;
    return instance;
}

Keys predictionKeys(std::string_view previous) {
    auto revision = LuneInputScope::revision();
    return contextKeys(previous, revision ? revision->history(previous) : Keys{});
}
} // namespace

bool lunePersonalMaintain(std::string_view action, std::string_view previous, std::string_view word) {
    if (action == "forget") {
        if (!hanWord(previous) || !hanWord(word)) return false;
    } else if (action != "flush" && action != "clear") return false;
    return model().maintain({std::string(action), std::string(previous), std::string(word), {}});
}

std::vector<LuneFollower> lunePersonalFollowers(std::string_view previous) {
    return previous.empty() ? Followers{} : model().lookup(predictionKeys(previous), false);
}

std::vector<LuneFollower> lunePersonalRejected(std::string_view previous) {
    return previous.empty() ? Followers{} : model().lookup(predictionKeys(previous), true);
}

namespace {
std::string letters(std::string_view spelling) {
    std::string result;
    for (char c : spelling) if (c >= 'a' && c <= 'z') result += c;
    return result;
}

LuneTextPoint textPoint(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop, bool allowSelection=false) {
    LuneTextPoint out;
    if (!nearby || !nearby->isValid() || (!allowSelection && nearby->cursor() != nearby->anchor())) return out;
    const bool remote = desktop && &desktop->nearby == nearby;
    if (remote && (desktop->begin < 0 || (!allowSelection && desktop->begin != desktop->end) || desktop->field.empty())) return out;
    size_t position = std::min(nearby->cursor(),nearby->anchor()), finish = std::max(nearby->cursor(),nearby->anchor());
    size_t length = fcitx::utf8::length(nearby->text());
    if (finish > length) return out;
    const char *start = nearby->text().data();
    const char *caret = fcitx_utf8_get_nth_char(start, position);
    // A native client can witness a whole word (16 Han characters) plus its
    // immediate context. AT-SPI deliberately returns at most four each side.
    const char *left = fcitx_utf8_get_nth_char(start, position > 20 ? position - 20 : 0);
    const char *end = fcitx_utf8_get_nth_char(caret,finish-position);
    const char *right = fcitx_utf8_get_nth_char(end, std::min<size_t>(4, length-finish));
    out.left.assign(left, caret);
    out.right.assign(end, right);
    out.position = remote ? desktop->begin : static_cast<int>(position);
    if (remote) out.field = desktop->field;
    return out;
}

bool sameAnchor(const LuneTextPoint &a, const LuneTextPoint &b) {
    return a.position >= 0 && a.position == b.position && a.field == b.field &&
           a.left == b.left && a.right == b.right;
}

bool atPrefix(const LunePersonalChoice &old, const LuneTextPoint &now, bool entire) {
    const int typed = now.position - old.anchor.position;
    const int total = static_cast<int>(fcitx::utf8::length(old.selected.word));
    if (old.anchor.position < 0 || now.position < 0 || now.field != old.anchor.field ||
        old.anchor.right != now.right || typed <= 0 || typed > total || (entire && typed != total)) return false;
    auto begin = old.selected.word.data();
    std::string prefix(begin, static_cast<size_t>(fcitx_utf8_get_nth_char(begin, typed)-begin));
    if (now.left.size() < prefix.size()) return false; // A truncated remote view cannot prove a long word.
    auto expected = old.anchor.left + prefix;
    if (expected.size() < now.left.size()) return false;
    return expected.compare(expected.size()-now.left.size(), now.left.size(), now.left) == 0;
}

// GTK3's IMContext can collapse a selection to either endpoint. The native
// buffer can still establish the original word and both sides at its absolute offset.
bool nativeWordVisible(const LunePersonalChoice &choice, const fcitx::SurroundingText *nearby) {
    if (!nearby || !nearby->isValid() || !choice.anchor.field.empty() || choice.anchor.position < 0) return false;
    const auto start = static_cast<unsigned>(choice.anchor.position);
    const auto end = start + fcitx::utf8::length(choice.selected.word);
    const auto cursor = nearby->cursor();
    if (cursor < start || cursor > end || nearby->anchor()!=cursor || end > fcitx::utf8::length(nearby->text())) return false;
    const char *first=fcitx_utf8_get_nth_char(nearby->text().data(), start);
    if (nearby->text().compare(first-nearby->text().data(),choice.selected.word.size(),choice.selected.word)!=0) return false;
    const auto offset=static_cast<size_t>(first-nearby->text().data());
    const auto after=offset+choice.selected.word.size();
    if (offset<choice.anchor.left.size() ||
        nearby->text().compare(offset-choice.anchor.left.size(),choice.anchor.left.size(),choice.anchor.left)!=0 ||
        nearby->text().compare(after,choice.anchor.right.size(),choice.anchor.right)!=0) return false;
    return fcitx::utf8::length(choice.anchor.right)==4 || after+choice.anchor.right.size()==nearby->text().size();
}

bool accessibleCommit(const LunePersonalChoice &choice, const LuneDesktopSnapshot &snapshot) {
    if (snapshot.field.empty() || snapshot.begin!=snapshot.end || !snapshot.nearby.isValid()) return false;
    auto expected=choice;
    expected.anchor.field=snapshot.field;
    return atPrefix(expected,textPoint(&snapshot.nearby,&snapshot),true);
}

bool nearSpelling(std::string a, std::string b) {
    if (a.empty() || b.empty()) return false;
    if (a == b) return true;
    if (a.size() > b.size()) std::swap(a, b);
    if (a.size() < 3 || b.size()-a.size() > 1) return false;
    auto i = std::mismatch(a.begin(), a.end(), b.begin()).first-a.begin();
    size_t pos = static_cast<size_t>(i);
    if (a.size() != b.size()) return a.substr(pos) == b.substr(pos+1);
    if (a.substr(pos+1) == b.substr(pos+1)) return true;
    return pos+1<a.size() && a[pos]==b[pos+1] && a[pos+1]==b[pos] && a.substr(pos+2)==b.substr(pos+2);
}

// A shortened spelling must account for every syllable of the other reading.
bool abbreviated(std::string_view raw, std::string_view reading) {
    if (raw.empty() || raw.size()>64 || reading.empty()) return false;
    std::vector<bool> possible(raw.size()+1);
    possible[0] = true;
    while (!reading.empty()) {
        auto split = reading.find('\'');
        auto syllable = reading.substr(0, split);
        std::vector<bool> next(raw.size()+1);
        for (size_t i=0; i<raw.size(); ++i) if (possible[i]) {
            for (size_t j=0; j<syllable.size() && i+j<raw.size() && raw[i+j]==syllable[j]; ++j) {
                size_t end = i+j+1;
                if (end<raw.size() && raw[end]=='\'') ++end;
                next[end] = true;
            }
        }
        possible.swap(next);
        if (split==reading.npos) break;
        reading.remove_prefix(split+1);
    }
    return possible.back();
}

bool related(const LunePersonalChoice &old, const LunePersonalChoice &next) {
    const auto earlier = letters(old.spelling), later = letters(next.spelling);
    if (nearSpelling(letters(old.selected.reading), letters(next.selected.reading)) ||
        (std::min(earlier.size(),later.size()) >= 3 && nearSpelling(earlier,later)) ||
        (earlier.size() >= 3 && abbreviated(old.spelling,next.selected.reading)) ||
        (later.size() >= 3 && abbreviated(next.spelling,old.selected.reading))) return true;
    // Three or more Han characters with one substituted character allow e.g.
    // 机械臂 → 机械手. An unrelated two-character word sharing one character cannot qualify.
    const auto &a=old.selected.word, &b=next.selected.word;
    auto length=fcitx::utf8::length(a);
    if (length<3 || length!=fcitx::utf8::length(b)) return false;
    auto p=a.data(), q=b.data();
    unsigned differences=0;
    while (p!=a.data()+a.size()) {
        uint32_t x,y;
        p=fcitx::utf8::getNextChar(p,a.data()+a.size(),&x);
        q=fcitx::utf8::getNextChar(q,b.data()+b.size(),&y);
        if (x!=y && ++differences>1) return false;
    }
    return differences==1;
}
} // namespace

void LuneRevision::clear() { *this = {}; }
bool LuneRevision::active() const {
    return !old_.previous.empty() && old_.generation == generation && Clock::now() < expiry_;
}

std::vector<std::string> LuneRevision::history(std::string_view previous) const {
    if (!active()) return {};
    if (erasing_ && old_.previous == previous) return old_.earlier;
    if (old_.selected.word != previous) return {};
    Keys result{old_.previous};
    if (!old_.earlier.empty()) result.push_back(old_.earlier.front());
    return result;
}

bool LuneRevision::canObserveNative() const {
    // The accessibility reader exposes at most four characters of each side.
    return active() && fcitx::utf8::length(old_.selected.word)<=4;
}

void LuneRevision::considerNative(LunePersonalChoice &choice, const fcitx::SurroundingText *native) const {
    if (!native || !knownNativeField() || choice.selected.word==old_.selected.word || !related(old_,choice)) return;
    if (!nativeWordVisible(old_,native) && !(collapsedErase_ && sameAnchor(old_.anchor,choice.anchor))) return;
    choice.nativeTrial=true;
    choice.regularPrevious=std::move(choice.previous);
    choice.regularAnchor=std::move(choice.anchor);
    choice.previous=old_.previous;
    choice.anchor=old_.anchor;
}

void LuneRevision::observeNative(const LuneDesktopSnapshot &snapshot) {
    if (!active()) return;
    if (!pendingNative()) {
        if (accessibleCommit(old_,snapshot)) field_=snapshot.field;
        return;
    }
    // Compare two completed application edits in the same accessibility
    // object. Merely seeing a selection, or a collapsed GTK caret, earns nothing.
    if (snapshot.field!=field_) { clear(); return; }
    auto chosen=std::move(replacement_);
    if (accessibleCommit(chosen,snapshot)) {
        chosen.earlier = old_.earlier;
        chosen.credit += 1.0;
        chosen.corrected = true;
        model().learn(chosen, &old_);
    } else {
        // The similar word was typed consecutively as regular text.
        chosen.previous=chosen.regularPrevious;
        chosen.anchor=chosen.regularAnchor;
        if (chosen.previous.empty() || !accessibleCommit(chosen,snapshot)) { clear(); return; }
        model().learn(chosen, nullptr);
    }
    clear();
    chosen.nativeTrial=false;
    chosen.regularPrevious.clear();
    chosen.regularAnchor={};
    old_=std::move(chosen);
    field_=snapshot.field;
    expiry_=Clock::now()+std::chrono::seconds(20);
}

void LuneRevision::witness(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop) {
    if (active() && !erasing_ && atPrefix(old_, textPoint(nearby,desktop), true)) witnessed_=true;
}

bool LuneRevision::selectedRange(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop,
                                 LuneTextPoint *anchor) const {
    if (!active() || !nearby || !nearby->isValid()) return false;
    auto point = textPoint(nearby, desktop, true);
    if (!sameAnchor(old_.anchor, point)) return false;
    auto count = fcitx::utf8::length(old_.selected.word);
    if (desktop && &desktop->nearby == nearby) {
        // The AT-SPI snapshot omits selected text. Require that the original
        // full word was witnessed before accepting the identical field/range.
        if (!witnessed_ || desktop->end - desktop->begin != static_cast<int>(count)) return false;
    } else {
        auto begin=std::min(nearby->cursor(),nearby->anchor()), end=std::max(nearby->cursor(),nearby->anchor());
        if (end-begin != count) return false;
        const char *p=fcitx_utf8_get_nth_char(nearby->text().data(),begin);
        const char *q=fcitx_utf8_get_nth_char(p,count);
        if (std::string_view(p,q-p)!=old_.selected.word) return false;
    }
    if (anchor) *anchor=std::move(point);
    return true;
}

void LuneRevision::selectionGesture() {
    if (active()) selecting_=true;
}

void LuneRevision::beginSelection(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop) {
    if (selectedRange(nearby,desktop)) selecting_=witnessed_=erasing_=true;
}

bool LuneRevision::keepClientReset(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop) const {
    if (!active()) return false;
    if (!field_.empty() && (nativeWordVisible(old_,nearby) ||
        (pendingNative() && nativeWordVisible(replacement_,nearby)) ||
        (collapsedErase_ && sameAnchor(old_.anchor,textPoint(nearby,desktop))))) return true;
    if (selecting_ && nearby && nearby->isValid() && (!desktop || nearby!=&desktop->nearby)) {
        auto start=std::min(nearby->cursor(),nearby->anchor()), end=std::max(nearby->cursor(),nearby->anchor());
        auto length=fcitx::utf8::length(old_.selected.word);
        if (start<end && static_cast<int>(start)>=old_.anchor.position &&
            end==old_.anchor.position+length) {
            auto point=textPoint(nearby,desktop,true);
            if (start==static_cast<unsigned>(old_.anchor.position) ? sameAnchor(old_.anchor,point)
                                                                   : atPrefix(old_,point,false))
                return true;
        }
    }
    if (!witnessed_ || !erasing_) return false;
    auto point=textPoint(nearby,desktop);
    return sameAnchor(old_.anchor,point) || atPrefix(old_,point,false) || selectedRange(nearby,desktop);
}

void LuneRevision::erase(const fcitx::SurroundingText *nearby, const LuneDesktopSnapshot *desktop) {
    if (selectedRange(nearby,desktop)) { selecting_=witnessed_=erasing_=true; return; }
    if (!field_.empty() && nativeWordVisible(old_,nearby) && (selecting_ || !atPrefix(old_,textPoint(nearby,desktop),true))) {
        collapsedErase_=true;
        return;
    }
    if (selecting_ && (!erasing_ || (nearby && nearby->isValid()))) { clear(); return; }
    if (active()) {
        auto now=textPoint(nearby, desktop);
        if (now.position>=0) {
            if (!atPrefix(old_,now,!erasing_)) { clear(); return; }
            witnessed_=true;
        }
        if (witnessed_) { erasing_=true; return; }
    }
    clear();
}

std::string_view LuneRevision::previous(const LuneTextPoint &anchor) const {
    return active() && erasing_ && witnessed_ && sameAnchor(old_.anchor,anchor) ? old_.previous : std::string_view{};
}

void LuneRevision::commit(const LunePersonalChoice &choice, const char *text) {
    if (!text || choice.previous.empty() || choice.selected.word!=text || !hanWord(choice.selected.word)) {
        clear(); return;
    }
    if (choice.nativeTrial) {
        replacement_=choice;
        return;
    }
    bool revised=previous(choice.anchor)==choice.previous && old_.selected.word!=text && related(old_,choice);
    // An unrelated text inserted after deletion is not evidence for either
    // direction of a revision. Ordinary adjacency is learned separately.
    auto accepted = choice;
    if (revised) {
        accepted.earlier = old_.earlier;
        accepted.credit += 1.0;
        accepted.corrected = true;
    }
    if (!erasing_ || revised || old_.selected.word == text)
        model().learn(accepted, revised ? &old_ : nullptr);
    else {
        clear();
        return;
    }
    clear();
    if (choice.anchor.position>=0) {
        old_ = std::move(accepted);
        expiry_=Clock::now()+std::chrono::seconds(20);
    }
}

bool lunePersonalEnabled(rime::Schema *schema, rime::Context *context) {
    if (!schema || !context || context->get_option("incognito_mode") || context->get_option("_incognito_mode")) return false;
    // Older or incomplete schemas must never opt a user into local training.
    bool contextual = false, training = false, userDict = true;
    schema->config()->GetBool("lune/context_candidates", &contextual);
    schema->config()->GetBool("lune/personal_learning", &training);
    schema->config()->GetBool("translator/enable_user_dict", &userDict);
    return contextual && training && userDict;
}

LunePersonalChoice lunePersonalChoice(uintptr_t id, int index, bool global, LuneRevision &revision,
                                     const LuneDesktopSnapshot *desktop) {
    auto session = rime::Service::instance().GetSession(id);
    if (!session || !lunePersonalEnabled(session->schema(), session->context())) return {};
    auto observed = LuneInputScope::surrounding();
    auto anchor = textPoint(observed, desktop);
    if (revision.selectedRange(observed,desktop,&anchor)) revision.beginSelection(observed,desktop);
    auto previous = revision.previous(anchor);
    const fcitx::SurroundingText *native=nullptr;
    if (previous.empty()) {
        previous=LuneInputScope::confirmedSelection(observed);
        if (observed && (!desktop || observed!=&desktop->nearby) && revision.knownNativeField()) native=observed;
    }
    if ((previous.empty() && !native) || (!previous.empty() && !hanWord(previous))) return {};
    auto ctx = session->context();
    const auto &segments = ctx->composition();
    if (segments.empty() || !ctx->IsComposing()) return {};
    const auto &last = segments.back();
    size_t at = last.selected_index;
    if (index >= 0) {
        const auto size = static_cast<size_t>(std::max(1, session->schema()->page_size()));
        at = (global ? 0 : at / size * size) + static_cast<size_t>(index);
    }
    LunePersonalChoice result;
    result.previous = previous;
    result.earlier = revision.history(previous);
    result.generation = generation.load();
    result.spelling = ctx->input();
    result.anchor = std::move(anchor);
    rime::Code code;
    bool phonetic = true;
    std::string userDict, mainDict;
    session->schema()->config()->GetString("translator/user_dict", &userDict);
    session->schema()->config()->GetString("translator/dictionary", &mainDict);
    auto *component = rime::Dictionary::Require("dictionary");
    for (const auto &part : segments) {
        auto word = &part == &last ? part.GetCandidateAt(at) : part.GetSelectedCandidate();
        if (!word || !hanWord(word->text())) return {};
        if (segments.size() == 1 && luneWasForecast(ctx, previous, word->text())) result.credit += 0.2;
        result.selected.word += word->text();
        auto phrase = rime::As<rime::Phrase>(rime::Candidate::GetGenuineCandidate(word));
        if (phrase && phrase->language() && (phrase->language()->name() == userDict || phrase->language()->name() == mainDict)) {
            code.insert(code.end(), phrase->code().begin(), phrase->code().end());
        } else {
            phonetic = false;
        }
    }
    auto confirmedChoice = [&]() {
        revision.considerNative(result, native);
        // A gap inside Chinese text is an edit, not evidence of a sentence-end continuation.
        const auto &right = result.anchor.right;
        if (!right.empty() && hanWord(std::string_view(right.data(),
                fcitx::utf8::nextChar(right.data()) - right.data()))) return LunePersonalChoice{};
        return result;
    };
    if (!hanWord(result.selected.word) || !phonetic || !component) return confirmedChoice();
    std::unique_ptr<rime::Dictionary> dictionary(component->Create(rime::Ticket(session->schema(), "translator")));
    std::vector<std::string> syllables;
    if (dictionary && dictionary->Load() && dictionary->Decode(code, &syllables)) {
        for (const auto &syllable : syllables) {
            if (syllable.empty() || syllable.find_first_not_of("abcdefghijklmnopqrstuvwxyz") != std::string::npos) {
                result.selected.reading.clear();
                break;
            }
            if (!result.selected.reading.empty()) result.selected.reading += '\'';
            result.selected.reading += syllable;
        }
    }
    if (at < 2 && segments.size() == 1 && !result.selected.reading.empty()) {
        auto typed = letters(result.spelling).size();
        auto full = letters(result.selected.reading).size();
        if (typed && typed < full) result.credit += 0.5 * (1.0 - double(typed) / full);
    }
    return confirmedChoice();
}
