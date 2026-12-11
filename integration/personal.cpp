#include "personal.h"
#include "personal-rime.h"
#include "suggestions.h"
#include "desktopcontext.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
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
using Index = std::unordered_map<std::string, std::vector<LuneFollower>>;
struct IndexSnapshot {
    Index next;
    Index rejected;
};
struct Observation {
    std::string previous;
    LuneFollower selected;
    double credit;
    LuneFollower replaced;
};
using Batch = std::deque<Observation>;
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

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
    close(file);
    sqlite3 *raw = nullptr;
    int rc = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr);
    db.reset(raw);
    if (rc == SQLITE_OK) {
        sqlite3_busy_timeout(db.get(), 500);
        if (execute(db.get(), "BEGIN IMMEDIATE") &&
            execute(db.get(), "CREATE TABLE IF NOT EXISTS pairs (previous TEXT NOT NULL, word TEXT NOT NULL,"
                "reading TEXT NOT NULL, hits INTEGER NOT NULL, strength REAL NOT NULL, updated INTEGER NOT NULL,"
                "mistakes INTEGER NOT NULL DEFAULT 0,aversion REAL NOT NULL DEFAULT 0,replacements INTEGER NOT NULL DEFAULT 0,avoid_reading TEXT NOT NULL DEFAULT '',"
                "PRIMARY KEY(previous,word)) WITHOUT ROWID")) {
            bool ready = true;
            // Upgrade personal data written by the initial count-only model.
            for (const auto &column : {"mistakes INTEGER", "aversion REAL", "replacements INTEGER"}) {
                std::string definition(column), name = definition.substr(0, definition.find(' '));
                if (sqlite3_table_column_metadata(db.get(), nullptr, "pairs", name.c_str(), nullptr, nullptr,
                                                   nullptr, nullptr, nullptr) != SQLITE_OK) {
                    ready &= execute(db.get(), ("ALTER TABLE pairs ADD COLUMN " + definition + " NOT NULL DEFAULT 0").c_str());
                }
            }
            if (sqlite3_table_column_metadata(db.get(), nullptr, "pairs", "avoid_reading", nullptr, nullptr,
                                               nullptr, nullptr, nullptr) != SQLITE_OK)
                ready &= execute(db.get(), "ALTER TABLE pairs ADD COLUMN avoid_reading TEXT NOT NULL DEFAULT ''");
            if (ready && execute(db.get(), "COMMIT")) return db;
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
    // Older choices retain half their weight after 45 days. Only actual
    // commits reach this upsert; displaying an alternative earns no credit.
    auto insert = prepare(db, "INSERT INTO pairs(previous,word,reading,hits,strength,updated,replacements) "
        "VALUES(?1,?2,?3,1,?4,unixepoch(),?5) "
        "ON CONFLICT(previous,word) DO UPDATE SET "
        "reading=CASE WHEN excluded.reading='' THEN reading ELSE excluded.reading END,hits=hits+1,"
        "strength=excluded.strength+strength/(1.0+max(0,excluded.updated-updated)/3888000.0),"
        "replacements=replacements+excluded.replacements,aversion=max(0,aversion-1),updated=excluded.updated");
    auto deduct = prepare(db, "UPDATE pairs SET mistakes=mistakes+1, avoid_reading=?3, "
        "strength=max(0,strength/(1.0+max(0,unixepoch()-updated)/3888000.0)-0.5),"
        "aversion=min(3,1+aversion/(1.0+max(0,unixepoch()-updated)/604800.0)),updated=unixepoch() "
        "WHERE previous=?1 AND word=?2");
    if (!insert || !deduct || !execute(db, "BEGIN IMMEDIATE")) return false;
    for (const auto &item : batch) {
        sqlite3_bind_text(insert.get(), 1, item.previous.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.get(), 2, item.selected.word.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.get(), 3, item.selected.reading.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(insert.get(), 4, item.credit);
        sqlite3_bind_int(insert.get(), 5, !item.replaced.word.empty());
        if (!item.replaced.word.empty()) {
            sqlite3_bind_text(deduct.get(), 1, item.previous.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(deduct.get(), 2, item.replaced.word.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(deduct.get(), 3, item.replaced.reading.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(deduct.get()) != SQLITE_DONE) {
                execute(db, "ROLLBACK");
                return false;
            }
            sqlite3_reset(deduct.get());
        }
        if (sqlite3_step(insert.get()) != SQLITE_DONE) {
            execute(db, "ROLLBACK");
            return false;
        }
        sqlite3_reset(insert.get());
    }
    if (execute(db, "COMMIT")) return true;
    execute(db, "ROLLBACK");
    return false;
}

std::unique_ptr<IndexSnapshot> readModel(sqlite3 *db) {
    auto query = prepare(db, "SELECT previous,word,reading,strength/(1.0+max(0,unixepoch()-updated)/3888000.0) AS score, "
        "aversion/(1.0+max(0,unixepoch()-updated)/604800.0) AS avoid,avoid_reading FROM pairs "
        "WHERE ((hits>=2 OR replacements>0) AND score>=1.25) OR avoid>=0.60 "
        "ORDER BY score DESC, updated DESC, word LIMIT 65536");
    if (!query) return {};
    auto index = std::make_unique<IndexSnapshot>();
    int rc;
    while ((rc = sqlite3_step(query.get())) == SQLITE_ROW) {
        auto col = [&](int i) { return reinterpret_cast<const char *>(sqlite3_column_text(query.get(), i)); };
        if (sqlite3_column_double(query.get(), 4) >= 0.60) {
            index->rejected[col(0)].push_back({col(1),col(5)});
        } else {
            auto &options = index->next[col(0)];
            if (options.size() < 32) options.push_back({col(1), col(2)});
        }
    }
    return rc == SQLITE_DONE ? std::move(index) : nullptr;
}

class PersonalModel {
public:
    PersonalModel() : worker_([this] { run(); }) {}
    ~PersonalModel() {
        { std::lock_guard lock(mutex_); stopping_ = true; }
        wake_.notify_one();
        worker_.join();
    }

    std::vector<LuneFollower> lookup(std::string_view previous) {
        std::lock_guard lock(mutex_);
        if (!pending_.empty()) idle_ = Clock::now();
        auto it = index_->next.find(std::string(previous));
        return it == index_->next.end() ? std::vector<LuneFollower>{} : it->second;
    }
    std::vector<LuneFollower> rejected(std::string_view previous) {
        std::lock_guard lock(mutex_);
        auto it = index_->rejected.find(std::string(previous));
        return it == index_->rejected.end() ? std::vector<LuneFollower>{} : it->second;
    }
    void learn(const Observation &item) {
        {
            std::lock_guard lock(mutex_);
            pending_.push_back(item);
            idle_ = Clock::now();
        }
        wake_.notify_one();
    }
private:
    void refresh(sqlite3 *db) {
        if (auto updated = readModel(db)) {
            std::lock_guard lock(mutex_);
            index_.swap(updated);
        }
    }
    void run() {
        const auto path = storagePath();
        Database db(nullptr, sqlite3_close_v2);
        std::error_code error;
        if (std::filesystem::is_regular_file(path, error)) db = openDatabase(path);
        if (db) refresh(db.get());
        for (;;) {
            Batch batch;
            bool stop;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [&] { return stopping_ || !pending_.empty(); });
                while (!stopping_ && pending_.size() < 256 &&
                       Clock::now() < idle_ + std::chrono::milliseconds(650))
                    wake_.wait_until(lock, idle_ + std::chrono::milliseconds(650));
                stop = stopping_;
                if (pending_.empty() && stop) return;
                batch.swap(pending_);
            }
            if (!db) db = openDatabase(path);
            if (db && updateCounts(db.get(), batch)) {
                refresh(db.get());
            } else if (!stop) {
                // Keep recent unsaved observations across a temporary lock or
                // full disk. Bound memory if the location stays unwritable.
                std::unique_lock lock(mutex_);
                pending_.insert(pending_.begin(), std::make_move_iterator(batch.begin()),
                                std::make_move_iterator(batch.end()));
                while (pending_.size() > 4096) pending_.pop_front();
                wake_.wait_for(lock, std::chrono::seconds(2), [&] { return stopping_; });
            }
            if (stop) return;
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_;
    std::unique_ptr<IndexSnapshot> index_ = std::make_unique<IndexSnapshot>();
    Batch pending_;
    Clock::time_point idle_;
    bool stopping_ = false;
    std::thread worker_;
};

PersonalModel &model() {
    static PersonalModel instance;
    return instance;
}
} // namespace

std::vector<LuneFollower> lunePersonalFollowers(std::string_view previous) {
    return previous.empty() ? std::vector<LuneFollower>{} : model().lookup(previous);
}

std::vector<LuneFollower> lunePersonalRejected(std::string_view previous) {
    return previous.empty() ? std::vector<LuneFollower>{} : model().rejected(previous);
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
bool LuneRevision::active() const { return !old_.previous.empty() && Clock::now()<expiry_; }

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
        model().learn({old_.previous,chosen.selected,chosen.credit+1.0,old_.selected});
    } else {
        // The similar word was typed consecutively as regular text.
        chosen.previous=chosen.regularPrevious;
        chosen.anchor=chosen.regularAnchor;
        if (chosen.previous.empty() || !accessibleCommit(chosen,snapshot)) { clear(); return; }
        model().learn({chosen.previous,chosen.selected,chosen.credit,{}});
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
    if (!erasing_ || revised || old_.selected.word==text) {
        model().learn({choice.previous,choice.selected,choice.credit+(revised?1.0:0.0),
                       revised?old_.selected:LuneFollower{}});
    }
    clear();
    if (choice.anchor.position>=0) {
        old_=choice;
        expiry_=Clock::now()+std::chrono::seconds(20);
    }
}

bool lunePersonalEnabled(rime::Schema *schema, rime::Context *context) {
    if (!schema || !context || context->get_option("incognito_mode") || context->get_option("_incognito_mode")) return false;
    bool contextual = false, training = true, userDict = true;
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
    if (!hanWord(result.selected.word) || !phonetic || !component) {
        revision.considerNative(result,native);
        return result;
    }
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
    revision.considerNative(result,native);
    return result;
}
