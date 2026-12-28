#include "read_ahead.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <qilin/path.hpp>
#include <qilin/rt/big_read.hpp>
#include <qilin/rt/file.hpp>

#include "course_list.hpp"
#include "load_order.hpp"
#include "mod_files.hpp"
#include "packed_file.hpp"
#include "platform.hpp"

namespace nx {

namespace {
using Clock = LoadOrder::Clock;
using namespace std::chrono_literals;
constexpr size_t kPiece = 1u << 20;
constexpr size_t kLeastPiece = 64u << 10;  // on a drive that takes a quarter of a second and more for one
constexpr size_t kCourseData = 32u << 20;  // a course's own data is some MB at most
constexpr size_t kMostGuesses = 160;       // files for a course seen the first time: the largest use some 50
constexpr size_t kSparePiece = 256u << 10;  // of the next course's: what a read of the game's own may have to wait for
constexpr auto kSpareTooSlow = 250ms;      // such a piece took so long: the drive is the game's alone until the next course
constexpr auto kSpareQuiet = 1s;           // the game opened a file so lately: it is loading
constexpr auto kStillThere = 5min;         // read or opened so lately, the system has it in memory

bool is_packed(std::string_view name) { return name.size() > 4 && fs_guest::same_name(name.substr(name.size() - 4), ".szs"); }
}  // namespace

struct ReadAhead::Work {
    Uses uses;
    mutable std::mutex lock;
    std::condition_variable wake;
    LoadOrder order;
    std::deque<std::string> wanted;  // to read, in the order the game will ask
    std::deque<std::string> course;  // course data to look for names in
    std::deque<std::string> to_check;  // opened by the game without having been read here
    struct RecentFile {
        Clock::time_point when;
        bool check_pending = false;
    };
    std::unordered_map<std::string, RecentFile> met;  // read here or opened by the game, and when
    std::unordered_set<std::string> fetched, checked;
    std::string here;   // the course begun last, until the one after it is looked for
    std::string title;  // the session's first: the title's own
    std::deque<std::string> spare;  // the next course's files, to read while the game reads nothing
    // The music, a file each, not looked into yet: the first opening of one can take seconds (a virus scanner reads it
    // whole), and the game's picture stands still for a course's.
    std::deque<std::string> music;
    bool music_listed = false;
    bool too_slow = false;  // the drive, for reading what isn't wanted yet
    Clock::time_point last_opened{};
    Counts counts;
    bool stop = false;
    // The thread's alone.
    std::vector<uint8_t> piece;
    size_t step = kPiece;  // how much of it is read at once
    int quick = 0;         // so many whole pieces came quickly since the last slow one
    std::map<std::string, std::set<std::string, fs_guest::NameLess>> objects;  // by mount: what ObjectData has
    std::optional<std::vector<std::string>> book;  // the courses in their order, once looked for
    std::thread thread;

    Clock::time_point now() const { return uses.now ? uses.now() : Clock::now(); }

    // (lock held)
    bool lately(const std::string& name) const {
        const auto at = met.find(name);
        return at != met.end() && now() - at->second.when < kStillThere;
    }

    // The next piece of a file. On a very slow drive (a network far away, a worn card) small ones: the game's own reads
    // wait for the one under way, and its music has 1.7 s for each (five blocks of 448 ms are kept, the next asked for when
    // one is played).
    uint64_t next(FILE* f, int64_t at, uint64_t most, std::error_code* error = nullptr) {
        const auto began = now();
        const uint64_t got = plat::read_at(f, at, piece.data(), std::min<uint64_t>(most, step), error);
        const auto took = now() - began;
        // (A small file, or one in memory already, says little of the drive: larger again only after a row of them.)
        if (took > 250ms) step = std::max(step / 2, kLeastPiece), quick = 0;
        else if (step < kPiece && got == step && took < 50ms && ++quick == 16) step *= 2, quick = 0;
        return got;
    }

    // A file's bytes through the system's cache, no more.
    void through(const std::filesystem::path& path) {
        const std::unique_ptr<FILE, int (*)(FILE*)> f(qilin::rt::open_file(path, "rb"), std::fclose);
        if (!f) return;
        const qilin::rt::BigRead turn;
        for (int64_t at = 0;; turn.give_way()) {
            const uint64_t got = next(f.get(), at, kPiece);
            const std::lock_guard hold(lock);
            counts.bytes += got;
            if (!got || stop) return;
            at += int64_t(got);
        }
    }

    // The file's bytes through the system's cache, and once a session a look at whether a packed one is whole. `keep`:
    // its bytes too, up to kCourseData.
    void take(const std::string& name, bool ahead, std::vector<uint8_t>* keep = nullptr) {
        const auto path = uses.find(name);
        if (!path) return;
        FILE* const f = qilin::rt::open_file(*path, "rb");
        if (!f) return;
        const std::unique_ptr<FILE, int (*)(FILE*)> closing(f, std::fclose);
        const int64_t size = plat::file_size(f);
        bool look = false;
        {
            const std::lock_guard hold(lock);
            look = is_packed(name) && !checked.contains(name);
        }
        PackedCheck check;
        std::error_code error;
        int64_t at = 0;
        std::optional<qilin::rt::BigRead> turn;  // (not for a look at what the game has read: it is in memory)
        if (ahead) turn.emplace();
        while (at < size && !error) {
            if (turn) turn->give_way();
            const uint64_t got = next(f, at, uint64_t(size - at), &error);
            if (!got) break;
            if (look) check.feed({piece.data(), size_t(got)});
            if (keep && at + int64_t(got) <= int64_t(kCourseData)) keep->insert(keep->end(), piece.begin(), piece.begin() + ptrdiff_t(got));
            at += int64_t(got);
            const std::lock_guard hold(lock);
            if (ahead) counts.bytes += got;
            if (stop) return;
        }
        // (A file that couldn't be read to its end says nothing of its contents: the game's own reads tell of the drive.)
        if (look && at == size && !error) {
            if (const char* problem = check.problem()) uses.damaged(*path, problem);
            const std::lock_guard hold(lock);
            checked.insert(name);
            ++counts.checked;
        }
    }

    // A course nobody has played here: the objects it names are the files it will load, whatever else it names.
    std::vector<std::string> objects_of(const std::string& name, const std::vector<uint8_t>& packed) {
        const auto data = unpack_file(packed, 4 * kCourseData);
        if (!data) return {};
        const std::string own = name.substr(0, name.find(':') + 1);
        std::vector<std::string> mounts{own};
        if (own != "rom:") mounts.push_back("rom:");
        for (const std::string& mount : mounts)
            if (!objects.contains(mount)) {
                auto& names = objects[mount];
                std::error_code ec;
                if (const auto folder = uses.find(mount + "ObjectData"))
                    for (std::filesystem::directory_iterator it(*folder, ec), end; !ec && it != end; it.increment(ec))
                        names.insert(qilin::utf8_path(it->path().filename()));
            }
        std::vector<std::string> found;
        std::string object_file;
        for (const std::string_view word : words_in({reinterpret_cast<const char*>(data->data()), data->size()})) {
            object_file.assign(word).append(".szs");
            for (const std::string& mount : mounts)
                if (const auto at = objects[mount].find(object_file); at != objects[mount].end()) {
                    found.push_back(mount + "ObjectData/" + *at);
                    break;
                }
        }
        return found;
    }
    void guess(const std::string& name) {
        std::vector<uint8_t> packed;
        take(name, true, &packed);
        std::vector<std::string> found = objects_of(name, packed);
        const std::lock_guard hold(lock);
        for (std::string& one : found)
            if (wanted.size() < kMostGuesses && !lately(one) && std::ranges::find(wanted, one) == wanted.end()) wanted.push_back(std::move(one));
    }

    // (lock held) The game loads something, or is about to, or the drive has no time to spare: nothing is read for later.
    bool loading() const { return stop || too_slow || !wanted.empty() || !course.empty() || order.going_on(); }

    // A file of a course that may come next, a small piece at a time and half the time at most: the game's own reads, its
    // music's among them, find the drive free. False: it was left, for the game loads something itself.
    // `most`: only its beginning.
    bool slowly(const std::string& name, std::vector<uint8_t>* keep = nullptr, int64_t most = INT64_MAX) {
        {  // (the opening too waits for a quiet moment)
            std::unique_lock hold(lock);
            while (!loading() && (uses.busy() || now() - last_opened < kSpareQuiet)) wake.wait_for(hold, 20ms);
            if (loading()) return false;
        }
        const auto path = uses.find(name);
        if (!path) return true;
        FILE* const f = qilin::rt::open_file(*path, "rb");
        if (!f) return true;
        const std::unique_ptr<FILE, int (*)(FILE*)> closing(f, std::fclose);
        const int64_t whole = plat::file_size(f), size = std::min(whole, most);
        if (size <= 0 || !uses.room(uint64_t(size))) return true;
        for (int64_t at = 0; at < size;) {
            {
                std::unique_lock hold(lock);
                while (!loading() && (uses.busy() || now() - last_opened < kSpareQuiet)) wake.wait_for(hold, 20ms);
                if (loading()) return false;
            }
            const auto began = now();
            const uint64_t got = next(f, at, std::min<uint64_t>(kSparePiece, uint64_t(size - at)));
            if (!got) return true;
            if (keep && at + int64_t(got) <= int64_t(kCourseData)) keep->insert(keep->end(), piece.begin(), piece.begin() + ptrdiff_t(got));
            at += int64_t(got);
            const Clock::duration took = now() - began;
            std::unique_lock hold(lock);
            counts.bytes += got;
            too_slow = took > kSpareTooSlow;
            if (took > 1ms) wake.wait_for(hold, std::min<Clock::duration>(took, 200ms), [&] { return loading(); });
        }
        const std::lock_guard hold(lock);
        if (size < whole) return ++counts.begun, true;  // (the rest is still to be read when it is asked for)
        met[name].when = now();
        fetched.insert(name);
        ++counts.spare;
        return true;
    }

    std::deque<std::string> list_music() {
        std::deque<std::string> found;
        for (const std::string folder : {"rom:SoundData/stream", "aoc1:SoundData/stream"}) {
            std::error_code ec;
            if (const auto path = uses.find(folder))
                for (std::filesystem::directory_iterator it(*path, ec), end; !ec && it != end; it.increment(ec))
                    if (found.size() < 512) found.push_back(folder + "/" + qilin::utf8_path(it->path().filename()));
        }
        return found;
    }

    // Where in the book the course is that began with the file `name`.
    std::vector<std::string>::const_iterator place(std::string_view name) const {
        name.remove_prefix(std::min(name.size(), name.find('/') + 1));
        for (const std::string_view end : {".szs", "Design1", "Map1", "Sound1"})
            if (name.ends_with(end)) name.remove_suffix(end.size());
        return std::ranges::find(std::as_const(*book), name);
    }
    // The files of the course after that one; none: the book ends there.
    std::vector<std::string> after(std::string_view name) const {
        auto at = place(name);
        for (int pages = 0; at != book->end() && ++at != book->end() && pages < 8; ++pages) {  // (past the book's pictures)
            std::vector<std::string> files;
            for (const char* mount : {"rom:", "aoc1:"}) {
                for (const char* part : {"", "Design1", "Map1", "Sound1"}) {
                    std::string file = std::string(mount) + "StageData/" + *at + part + ".szs";
                    std::error_code none;
                    if (const auto path = uses.find(file); path && std::filesystem::is_regular_file(*path, none)) files.push_back(std::move(file));
                }
                if (!files.empty()) return files;
            }
        }
        return {};
    }
    // Puts in `spare` what the course after `from` will load; at the title that is the one after the course played last,
    // and that course again. False: left, for the game loads something itself.
    bool look_further(const std::string& from) {
        if (!book) {
            std::vector<uint8_t> packed;
            if (!slowly("rom:SystemData/StageList.szs", &packed)) return false;
            const auto data = unpack_file(packed, kCourseData);
            if (!data) return true;
            book = CourseList::read(*data);
        }
        std::string last;
        if (const std::lock_guard hold(lock); from == title) last = order.last_course();
        else if (place(from) != book->end()) order.played(from);
        std::vector<std::vector<std::string>> courses{after(last.empty() ? from : last)};
        if (!last.empty()) courses.push_back({last});
        for (const auto& files : courses) {
            std::vector<std::string> names;
            {
                const std::lock_guard hold(lock);
                for (const std::string& file : files)
                    if (names.empty() && order.knows(file)) names = order.ahead(file);
            }
            if (names.empty())
                for (const std::string& file : files) {
                    std::vector<uint8_t> packed;
                    if (!slowly(file, &packed)) return false;
                    for (std::string& one : objects_of(file, packed)) names.push_back(std::move(one));
                }
            const std::lock_guard hold(lock);
            for (std::string& one : names)
                if (spare.size() < 2 * kMostGuesses && !lately(one) && std::ranges::find(spare, one) == spare.end()) spare.push_back(std::move(one));
        }
        size_t files = 0;
        if (const std::lock_guard hold(lock); here == from) files = spare.size();
        if (files) uses.log("read ahead: " + std::to_string(files) + " files of the next course, while the game reads nothing");
        return true;
    }

    void run() {
        plat::set_thread_name("read ahead");
        piece.resize(kPiece);
        for (const auto& path : uses.first) through(path);
        std::unique_lock hold(lock);
        while (!stop) {
            if (!wanted.empty()) {
                const std::string name = std::move(wanted.front());
                wanted.pop_front();
                if (lately(name)) continue;  // (the game was faster, or it is still in memory)
                met[name].when = now();
                fetched.insert(name);
                ++counts.files;
                hold.unlock();
                take(name, true);
                hold.lock();
                continue;
            }
            if (!course.empty()) {
                const std::string name = std::move(course.front());
                course.pop_front();
                hold.unlock();
                guess(name);
                hold.lock();
                continue;
            }
            if (!to_check.empty()) {  // (at once: the game may stop over it any moment, and the log should say why)
                const std::string name = std::move(to_check.front());
                to_check.pop_front();
                if (!checked.contains(name)) {
                    hold.unlock();
                    take(name, false);
                    hold.lock();
                }
                met.at(name).check_pending = false;
                continue;
            }
            if (order.settle(now()) && !order.going_on()) {
                const std::string text = order.text();
                hold.unlock();
                std::error_code error;
                if (!qilin::rt::write_file_atomically(uses.order, text, &error)) uses.log("read ahead: what was learned can't be kept: " + error.message());
                hold.lock();
                continue;
            }
            if (uses.busy && uses.room && !too_slow && !order.going_on() && !here.empty() && !music_listed) {
                music_listed = true;
                hold.unlock();
                auto found = list_music();
                hold.lock();
                music = std::move(found);
                continue;
            }
            if (uses.busy && uses.room && !too_slow && !order.going_on() && !music.empty()) {
                const std::string name = music.front();
                if (!lately(name)) {
                    hold.unlock();
                    const bool done = slowly(name, nullptr, int64_t(kLeastPiece));
                    hold.lock();
                    if (!done) continue;
                }
                music.pop_front();
                continue;
            }
            if (uses.busy && uses.room && !too_slow && !order.going_on() && (!here.empty() || !spare.empty())) {
                const bool look = !here.empty();
                const std::string name = look ? here : spare.front();
                if (!look && lately(name)) {
                    spare.pop_front();
                    continue;
                }
                hold.unlock();
                const bool done = look ? look_further(name) : slowly(name);
                hold.lock();
                // (Meanwhile another course may have begun, which has its own to look for.)
                if (done && look && here == name) here.clear();
                if (done && !look && !spare.empty() && spare.front() == name) spare.pop_front();
                continue;
            }
            counts.idle = true;
            if (!order.going_on()) wake.wait(hold);
            else wake.wait_for(hold, 500ms);
            counts.idle = false;
        }
    }
};

ReadAhead::ReadAhead(std::unique_ptr<Work> work) : work_(std::move(work)) {}

ReadAhead* ReadAhead::start(Uses uses) try {
    auto work = std::make_unique<Work>();
    work->uses = std::move(uses);
    if (std::string text; qilin::rt::read_file(work->uses.order, text, 4u << 20)) work->order.read(text);
    for (std::string& name : work->order.ahead(LoadOrder::kStart)) work->wanted.push_back(std::move(name));
    if (!work->wanted.empty()) work->uses.log("read ahead: " + std::to_string(work->wanted.size()) + " files the last start loaded");
    ReadAhead* const made = new ReadAhead(std::move(work));
    Work* const w = made->work_.get();
    try {
        w->thread = std::thread([w] {
            try {
                w->run();
            } catch (const std::exception& e) {  // (only a head start: the game reads its files itself)
                w->uses.log(std::string("read ahead: stopped: ") + e.what());
            }
        });
    } catch (const std::system_error&) {
        delete made;
        return nullptr;
    }
    return made;
} catch (const std::bad_alloc&) {
    return nullptr;
}

ReadAhead::~ReadAhead() {
    {
        const std::lock_guard hold(work_->lock);
        work_->stop = true;
    }
    work_->wake.notify_all();
    if (work_->thread.joinable()) work_->thread.join();
}

void ReadAhead::opened(const std::string& name) try {
    Work& w = *work_;
    const std::lock_guard hold(w.lock);
    const auto now = w.now();
    auto& recent = w.met[name];
    recent.when = w.last_opened = now;
    if (w.fetched.erase(name)) ++w.counts.used;
    if (!recent.check_pending && w.to_check.size() < 4096 && is_packed(name) && !w.checked.contains(name)) {
        w.to_check.push_back(name);
        recent.check_pending = true;
    }
    const bool begins = w.order.opened(name, now);
    if (begins) {
        w.wanted.clear();
        // (A part of a course, a zone, isn't one: what comes after the course stays.)
        if (name.find("Stage", name.find('/')) != name.npos) {
            w.spare.clear(), w.too_slow = false;
            w.here = name;
            if (w.title.empty()) w.title = name;
        }
        if (w.order.knows(name)) {
            w.course.clear();
            for (std::string& next : w.order.ahead(name))
                if (!w.lately(next)) w.wanted.push_back(std::move(next));
        }
    }
    if (LoadOrder::begins_a_course(name) && !w.order.knows(w.order.now()) && w.course.size() < 16) w.course.push_back(name);
    w.wake.notify_one();
} catch (const std::bad_alloc&) {
}

ReadAhead::Counts ReadAhead::counts() const {
    const std::lock_guard hold(work_->lock);
    return work_->counts;
}

}  // namespace nx
