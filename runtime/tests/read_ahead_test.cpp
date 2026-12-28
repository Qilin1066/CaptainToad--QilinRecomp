// The game's files read ahead (runtime/src/read_ahead.cpp), on made-up files: the order learned from one start to the
// next (load_order.hpp), a course's files guessed from its data, and whether a packed file is whole (packed_file.hpp),
// against the plain unpacker.
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#include <nx/runtime.h>
#include <qilin/path.hpp>
#include <qilin/rt/big_read.hpp>

#include "course_list.hpp"
#include "free_memory.hpp"
#include "load_order.hpp"
#include "packed_file.hpp"
#include "read_ahead.hpp"

namespace nx {
// What platform.cpp uses of the runtime.
void stub_report() {}
void flush_log() {}
[[noreturn]] void fatal(const char* fmt, ...) {
    std::va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::exit(2);
}
}  // namespace nx

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
int failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::mt19937 g_random(25);
uint32_t below(uint32_t n) { return std::uniform_int_distribution<uint32_t>(0, n - 1)(g_random); }

// A packed file of `size` bytes made of random copies and bytes.
std::vector<uint8_t> packed(uint32_t size) {
    std::vector<uint8_t> out{'Y', 'a', 'z', '0', uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)};
    out.resize(16);
    const uint32_t copies = below(9);
    for (uint32_t made = 0; made < size;) {
        const size_t flags = out.size();
        out.push_back(0);
        for (int bit = 7; bit >= 0 && made < size; --bit) {
            const uint32_t left = size - made;
            if (made && left >= 3 && below(9) < copies) {
                const uint32_t distance = 1 + below(std::min(made, 4096u)), n = 3 + below(std::min(left, 273u) - 2);
                const uint32_t back = distance - 1;
                if (n >= 0x12) out.push_back(uint8_t(back >> 8)), out.push_back(uint8_t(back)), out.push_back(uint8_t(n - 0x12));
                else out.push_back(uint8_t((n - 2) << 4 | back >> 8)), out.push_back(uint8_t(back));
                made += n;
            } else {
                out[flags] = uint8_t(out[flags] | 1u << bit);
                out.push_back(uint8_t(below(256)));
                ++made;
            }
        }
    }
    return out;
}

// What the check says of `file` given in pieces of random lengths.
const char* looked(const std::vector<uint8_t>& file, uint32_t most) {
    static std::string kept;
    nx::PackedCheck look;
    for (size_t at = 0; at < file.size();) {
        const size_t n = std::min<size_t>(file.size() - at, 1 + below(most));
        look.feed({file.data() + at, n});
        at += n;
    }
    return look.problem();
}

void packed_files() {
    int differ = 0, whole = 0, damaged = 0;
    for (int k = 0; k < 3000; ++k) {
        std::vector<uint8_t> file = packed(k < 300 ? uint32_t(k) : below(40000));
        const bool padded = below(2) != 0;
        if (looked(file, 1 + below(5000)) || !nx::unpack_file(file, 1u << 20)) ++differ;
        else ++whole;
        std::vector<uint8_t> cut(file.begin(), file.begin() + ptrdiff_t(below(uint32_t(file.size()))));
        if (!looked(cut, 1 + below(5000)) != nx::unpack_file(cut, 1u << 20).has_value()) ++differ;
        if (looked(cut, 3000)) ++damaged;
        if (padded) file.resize(file.size() + below(32));
        for (uint32_t n = 1 + below(3); n && file.size() > 16; --n) file[16 + below(uint32_t(file.size()) - 16)] ^= uint8_t(1 + below(255));
        if (!looked(file, 1 + below(5000)) != nx::unpack_file(file, 1u << 20).has_value()) ++differ;
    }
    check(!differ && whole == 3000 && damaged > 2900, "whole, cut and damaged packed files are told apart as unpacking them does");
    const std::string loose = "SARC\x14 not packed at all";
    check(looked({loose.begin(), loose.end()}, 5) != nullptr && looked({}, 1) != nullptr, "a file that isn't packed, or is empty");
}

void order() {
    using nx::LoadOrder;
    LoadOrder::Clock::time_point t{};
    const std::string stage = "rom:StageData/AStageMap1.szs", other = "rom:StageData/BStageMap1.szs", zone = "rom:StageData/Zone1.szs";
    LoadOrder o;
    o.opened("rom:SystemData/One.szs", t += 10ms), o.opened("rom:SystemData/Two.szs", t += 10ms);
    check(o.opened(stage, t += 10ms), "a course's first file begins a load");
    check(!o.opened("rom:StageData/AStageDesign1.szs", t += 10ms) && o.now() == stage, "its next one belongs to it");
    o.opened("rom:ObjectData/Kinopio.szs", t += 10ms), o.opened("aoc1:ObjectData/Step.szs", t += 10ms);
    check(o.opened(zone, t += 10ms), "a part of the course begins one of its own");
    o.opened("rom:ObjectData/Coin.szs", t += 10ms);
    check(!o.opened("rom:SoundData/Late.sarc", t += 20s) && o.now().empty(), "after a quiet while a file belongs to nothing");
    check(o.ahead(LoadOrder::kStart) == std::vector<std::string>{"rom:SystemData/One.szs", "rom:SystemData/Two.szs", stage,
                                                                 "rom:StageData/AStageDesign1.szs", "rom:ObjectData/Kinopio.szs",
                                                                 "aoc1:ObjectData/Step.szs", zone, "rom:ObjectData/Coin.szs"},
          "the start leads on to the course it loads, in order");
    check(o.ahead(stage).size() == 6 && o.ahead(other).empty() && o.knows(stage) && !o.knows(other), "a course's own files");
    LoadOrder again;
    again.read(o.text());
    check(again.text() == o.text() && !o.settle(t), "kept and read again");
    // The same load once more, two files the other way round: nothing to write.
    o.opened(stage, t += 20s), o.opened("rom:StageData/AStageDesign1.szs", t += 1ms), o.opened("aoc1:ObjectData/Step.szs", t += 1ms);
    o.opened("rom:ObjectData/Kinopio.szs", t += 1ms), o.opened(zone, t += 1ms), o.opened("rom:ObjectData/Coin.szs", t += 1ms);
    check(!o.settle(t += 20s), "the same files again aren't written again");
    // A load broken off keeps what is known; one with a file more learns it.
    o.opened(stage, t += 20s), o.opened("rom:ObjectData/New.szs", t += 1ms);
    check(o.settle(t += 20s) && o.ahead(stage).size() == 7 && o.ahead(stage)[1] == "rom:ObjectData/New.szs", "a new file is learned, none is lost");
    // A course that takes another way: what it doesn't load any more goes.
    LoadOrder c;
    c.opened(other, t += 20s);
    for (int k = 0; k < 40; ++k) c.opened("rom:ObjectData/Old" + std::to_string(k) + ".szs", t += 1ms);
    c.settle(t += 20s), c.opened(other, t);
    for (int k = 20; k < 60; ++k) c.opened("rom:ObjectData/Old" + std::to_string(k) + ".szs", t += 1ms);
    c.settle(t += 20s);
    check(c.ahead(other).size() == 41, "files no longer loaded are forgotten");
    c.played(other);
    LoadOrder later;
    const bool noted = c.settle(t);
    later.read(c.text());
    check(noted && later.last_course() == other && later.ahead(other).size() == 41 && !later.settle(t), "the course played last is kept");
    later.read("last rom:../StageData/X.szs\nlast rom:ObjectData/X.szs\n");
    check(later.last_course() == other, "only a course is one");
    LoadOrder bad;
    bad.read("rom:Lost.szs\n[start]\r\nrom:../../secret\nrom:C:/x\nrom:/etc\nfile\naocx:A\naoc1:Good.szs\r\nrom:a\\b\n[nonsense]\nrom:B.szs\n[rom:StageData/../X]\nrom:C.szs\n[start");
    check(bad.ahead(LoadOrder::kStart) == std::vector<std::string>{"aoc1:Good.szs"} && !bad.knows("nonsense"), "a damaged list: only paths inside the game's files");
    LoadOrder letters;  // (bytes that are no letters made no path on Windows, and that ended the reading ahead at every start)
    letters.read("last rom:StageData/\xFF\n[start]\nrom:\xFF\nrom:A\xC3\nrom:\xED\xA0\x80\nrom:\xC3\xA9\n");
    check(letters.ahead(LoadOrder::kStart) == std::vector<std::string>{"rom:\xC3\xA9"} && letters.last_course().empty(), "only names that are text");
    {
        LoadOrder capped;
        std::string chain = "[start]\n";
        for (size_t i = 0; i < LoadOrder::kMostFiles - 2; ++i)
            chain += "rom:SystemData/Start" + std::to_string(i) + ".szs\n";
        chain += stage + "\n[" + stage + "]\n" + stage + "\n";
        for (size_t i = 0; i < 10; ++i) chain += "rom:ObjectData/Follow" + std::to_string(i) + ".szs\n";
        capped.read(chain);
        const auto start_files = capped.ahead(LoadOrder::kStart);
        check(start_files.size() == LoadOrder::kMostFiles && start_files.back() == "rom:ObjectData/Follow0.szs",
              "the read-ahead file limit also applies when following a course into its next group");
    }
    int broken = 0;
    const std::string text = o.text();
    for (int k = 0; k < 2000; ++k) {
        std::string some = text;
        for (uint32_t n = 1 + below(6); n; --n) some[below(uint32_t(some.size()))] = char(below(256));
        LoadOrder r;
        r.read(some);
        for (const std::string& name : r.ahead(LoadOrder::kStart)) broken += name.find("..") != name.npos || name.find('\\') != name.npos;
    }
    check(!broken, "2000 damaged lists");
}

void put(const fs::path& path, const std::vector<uint8_t>& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
}

// A packed file with `text` in it as it is.
std::vector<uint8_t> packed_text(const std::string& text) {
    std::vector<uint8_t> out{'Y', 'a', 'z', '0', 0, 0, uint8_t(text.size() >> 8), uint8_t(text.size())};
    out.resize(16);
    for (size_t k = 0; k < text.size(); ++k) {
        if (k % 8 == 0) out.push_back(0xFF);
        out.push_back(uint8_t(text[k]));
    }
    return out;
}

// A list of courses as the game's: { SeasonList: [ { StageList: [ { Page: 1, StageName: ... } ... ] } ... ] }.
std::vector<uint8_t> course_list(const std::vector<std::vector<std::string>>& seasons) {
    std::vector<uint8_t> d{'Y', 'B', 2, 0};
    const auto word = [&](uint32_t v) { for (int k = 0; k < 4; ++k) d.push_back(uint8_t(v >> (8 * k))); };
    const auto set = [&](size_t at, size_t v) { for (int k = 0; k < 4; ++k) d[at + size_t(k)] = uint8_t(v >> (8 * k)); };
    const auto even = [&] { while (d.size() % 4) d.push_back(0); };
    const auto table = [&](const std::vector<std::string>& words) {
        const size_t from = d.size();
        word(0xC2 | uint32_t(words.size()) << 8);
        for (size_t k = 0; k <= words.size(); ++k) word(0);
        for (size_t k = 0; k < words.size(); ++k) {
            set(from + 4 + k * 4, d.size() - from);
            d.insert(d.end(), words[k].begin(), words[k].end()), d.push_back(0);
        }
        set(from + 4 + words.size() * 4, d.size() - from);
        even();
        return from;
    };
    word(0), word(0), word(0);
    set(4, table({"Page", "SeasonList", "StageList", "StageName"}));
    std::vector<std::string> names;
    for (const auto& season : seasons) names.insert(names.end(), season.begin(), season.end());
    set(8, table(names));
    std::vector<size_t> lists;
    uint32_t name = 0;
    for (const auto& season : seasons) {
        std::vector<size_t> rows;
        for (size_t k = 0; k < season.size(); ++k) {
            rows.push_back(d.size());
            word(0xC1 | 2 << 8), word(0xD1000000), word(1), word(0xA0000003), word(name++);
        }
        const size_t list = d.size();
        word(0xC0 | uint32_t(season.size()) << 8);
        d.insert(d.end(), season.size(), 0xC1), even();
        for (const size_t row : rows) word(uint32_t(row));
        lists.push_back(d.size());
        word(0xC1 | 1 << 8), word(0xC0000002), word(uint32_t(list));
    }
    const size_t all = d.size();
    word(0xC0 | uint32_t(lists.size()) << 8);
    d.insert(d.end(), lists.size(), 0xC1), even();
    for (const size_t list : lists) word(uint32_t(list));
    set(12, d.size());
    word(0xC1 | 1 << 8), word(0xC0000001), word(uint32_t(all));
    d.insert(d.begin(), 32, 0);  // (its archive's head)
    return d;
}

void courses() {
    const std::vector<uint8_t> list = course_list({{"Opening", "Chapter1", "AStage"}, {"BStage", "CStage"}});
    check(nx::CourseList::read(list) == std::vector<std::string>{"Opening", "Chapter1", "AStage", "BStage", "CStage"}, "the courses in the book's order");
    check(nx::CourseList::read({}).empty() && nx::CourseList::read(std::vector<uint8_t>(100, 'Y')).empty(), "no list");
    size_t most = 0;
    for (int k = 0; k < 20000; ++k) {
        std::vector<uint8_t> some = list;
        for (uint32_t n = 1 + below(8); n; --n) some[below(uint32_t(some.size()))] = uint8_t(below(256));
        some.resize(some.size() - below(3) * below(60));
        some.shrink_to_fit();
        most = std::max(most, nx::CourseList::read(some).size());
    }
    check(most < 5000, "20000 damaged lists");
}

// Waits for what the other thread does: a moment, but as long as a busy machine needs.
template <class Done>
bool comes_true(Done done) {
    for (int k = 0; k < 12000; ++k, std::this_thread::sleep_for(5ms))
        if (done()) return true;
    return false;
}

// The time the reader sees: it goes on when the test says so.
struct Time {
    std::atomic<int64_t> ms{0};
    std::function<std::chrono::steady_clock::time_point()> clock() {
        return [this, from = std::chrono::steady_clock::now()] { return from + std::chrono::milliseconds(ms.load()); };
    }
};

void reading() {
    const fs::path root = fs::temp_directory_path() / ("toad_read_ahead_test_" + std::to_string(std::random_device{}()));
    const fs::path order = root / "loading-order.txt";
    const std::vector<uint8_t> small = packed(3000);
    for (const char* name : {"SystemData/One.szs", "SystemData/Two.szs", "ObjectData/Kinopio.szs", "ObjectData/Coin.szs", "ObjectData/Other.szs"})
        put(root / name, small);
    put(root / "SystemData/Cut.szs", {small.begin(), small.begin() + ptrdiff_t(small.size() / 2)});
    put(root / "StageData/AStageMap1.szs", packed_text(std::string("SARC..\0Kinopio\0NoSuchObject\0coin\0Kinopio\0ab", 44)));
    std::mutex lock;
    std::vector<std::string> damaged;
    nx::ReadAhead::Uses uses;
    Time time;
    uses.now = time.clock();
    uses.order = order;
    uses.log = [](const std::string&) {};
    uses.damaged = [&](const fs::path& file, const char*) {
        const std::lock_guard hold(lock);
        damaged.push_back(qilin::utf8_path(file.filename()));
    };
    uses.find = [&](std::string_view name) -> std::optional<fs::path> {
        if (!name.starts_with("rom:")) return std::nullopt;
        return root / qilin::native_path(name.substr(4));
    };
    {
        const std::unique_ptr<nx::ReadAhead> first(nx::ReadAhead::start(uses));
        check(first != nullptr, "the first start");
        if (!first) return;
        for (const char* name : {"rom:SystemData/One.szs", "rom:SystemData/Cut.szs", "rom:SystemData/Two.szs"}) first->opened(name);
        first->opened("rom:StageData/AStageMap1.szs");
        time.ms += 5000;
        check(comes_true([&] { return first->counts().files == 2 && first->counts().checked == 6 && first->counts().idle && fs::exists(order); }),
              "a course never seen: the objects it names are read ahead, and what was learned of the start is kept");
        first->opened("rom:ObjectData/Kinopio.szs");
        check(first->counts().used == 1, "one the game then opened");
    }
    check(damaged == std::vector<std::string>{"Cut.szs"}, "the file cut short is named, once");
    put(root / "driver.cache", std::vector<uint8_t>(3000001, 7));
    uses.first = {root / "none.keys", root / "driver.cache"};
    {
        const std::unique_ptr<nx::ReadAhead> second(nx::ReadAhead::start(uses));
        check(second && comes_true([&] { return second->counts().files == 4 && second->counts().idle; }),
              "the next start reads what the last one loaded before the game asks");
        check(second && second->counts().bytes > 3000001 && second->counts().bytes < 3000001 + 6 * small.size(), "and the program's own files before that");
    }
    fs::remove(root / "SystemData/One.szs");
    fs::remove_all(root / "StageData");
    {
        const std::unique_ptr<nx::ReadAhead> third(nx::ReadAhead::start(uses));
        check(third && comes_true([&] { return third->counts().idle; }), "files that are gone are passed over");
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

void packed_check_queue() {
    const fs::path root = fs::temp_directory_path() / ("toad_read_ahead_queue_" + std::to_string(std::random_device{}()));
    put(root / "Repeated.szs", packed_text("good"));
    put(root / "Cut.szs", {'Y', 'a', 'z', '0'});
    std::binary_semaphore entered(0), resume(0);
    std::atomic<bool> warned{false};
    nx::ReadAhead::Uses uses;
    uses.order = root / "loading-order.txt";
    uses.log = [](const std::string&) {};
    uses.damaged = [&](const fs::path& file, const char*) { warned = file.filename() == "Cut.szs"; };
    uses.find = [&](std::string_view name) -> std::optional<fs::path> {
        if (name == "rom:Block.szs") {
            entered.release();
            resume.acquire();
            return std::nullopt;
        }
        return root / qilin::native_path(name.substr(4));
    };
    {
        const std::unique_ptr<nx::ReadAhead> game(nx::ReadAhead::start(uses));
        check(game != nullptr, "packed check queue: worker starts");
        if (game) {
            game->opened("rom:Block.szs");
            const bool blocked = entered.try_acquire_for(2s);
            check(blocked, "packed check queue: worker entered the first lookup");
            if (blocked) {
                for (int i = 0; i < 4096; ++i) game->opened("rom:Repeated.szs");
                game->opened("rom:Cut.szs");
            }
            resume.release();
            check(comes_true([&] { return game->counts().idle; }) && game->counts().checked == 2 && warned,
                  "duplicate opens leave room to detect a different damaged packed file");
        }
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

void packed_check_retry() {
    const fs::path root = fs::temp_directory_path() / ("toad_read_ahead_retry_" + std::to_string(std::random_device{}()));
    const fs::path file = root / "Interrupted.szs";
    put(file, packed_text("a file shortened before its first read"));
    std::atomic<bool> shorten{false}, shortened{false}, warned{false};
    unsigned lookups = 0;  // only the reader thread
    nx::ReadAhead::Uses uses;
    uses.order = root / "loading-order.txt";
    uses.log = [](const std::string&) {};
    uses.damaged = [&](const fs::path&, const char*) { warned = true; };
    uses.find = [&](std::string_view) -> std::optional<fs::path> {
        shorten = ++lookups == 1;
        return file;
    };
    uses.now = [&] {
        if (shorten.exchange(false)) {
            std::error_code ec;
            fs::resize_file(file, 0, ec);
            shortened = !ec;
        }
        return nx::LoadOrder::Clock::now();
    };
    {
        const std::unique_ptr<nx::ReadAhead> game(nx::ReadAhead::start(uses));
        check(game != nullptr, "packed check retry: worker starts");
        if (game) {
            game->opened("rom:Interrupted.szs");
            for (int wait = 0; wait < 100 && !(shortened && game->counts().idle); ++wait) std::this_thread::sleep_for(5ms);
            check(shortened && game->counts().idle && game->counts().checked == 0 && !warned,
                  "a file shortened mid-read has not been checked");
            put(file, {'Y', 'a', 'z', '0'});
            game->opened("rom:Interrupted.szs");
            for (int wait = 0; wait < 100 && game->counts().checked != 1; ++wait) std::this_thread::sleep_for(5ms);
            check(warned && game->counts().checked == 1, "a subsequent open retries the incomplete packed-file check");
        }
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// The course after the one played is read while the game reads nothing, and only with memory to spare for it.
void next_course() {
    const fs::path root = fs::temp_directory_path() / ("toad_read_ahead_next_" + std::to_string(std::random_device{}()));
    put(root / "SystemData/StageList.szs", [&] {
        const std::vector<uint8_t> list = course_list({{"TitleStage", "Chapter1", "AStage"}, {"Chapter2", "BStage"}});
        return packed_text(std::string(list.begin(), list.end()));
    }());
    const std::vector<uint8_t> small = packed(3000);
    for (const char* name : {"Tree", "Rock", "Coin"}) put(root / "ObjectData" / (std::string(name) + ".szs"), small);
    put(root / "StageData/TitleStage.szs", packed_text("Tree"));
    put(root / "StageData/AStageMap1.szs", packed_text("Rock"));
    put(root / "StageData/BStageDesign1.szs", packed_text("Coin"));
    put(root / "StageData/BStageMap1.szs", packed_text("Coin Rock Tree"));
    for (const char* name : {"One", "Two"}) put(root / "SoundData/stream" / (std::string(name) + ".bfstm"), std::vector<uint8_t>(200'000, 5));
    std::atomic<bool> busy{true}, room{true};
    std::atomic<int> asked_busy{0}, asked_room{0};
    Time time;
    nx::ReadAhead::Uses uses;
    uses.order = root / "loading-order.txt";
    uses.log = [](const std::string&) {};
    uses.damaged = [](const fs::path&, const char*) {};
    uses.find = [&](std::string_view name) -> std::optional<fs::path> {
        if (!name.starts_with("rom:")) return std::nullopt;
        return root / qilin::native_path(name.substr(4));
    };
    uses.busy = [&] { return ++asked_busy, busy.load(); };
    uses.room = [&](uint64_t) { return ++asked_room, room.load(); };
    uses.now = time.clock();
    {
        const std::unique_ptr<nx::ReadAhead> game(nx::ReadAhead::start(uses));
        check(game != nullptr, "a start");
        if (!game) return;
        game->opened("rom:StageData/TitleStage.szs"), game->opened("rom:ObjectData/Tree.szs");
        time.ms += 1000;
        game->opened("rom:StageData/AStageMap1.szs"), game->opened("rom:ObjectData/Rock.szs");
        game->opened("rom:StageData/PartZone.szs"), game->opened("rom:ObjectData/Tree.szs");
        time.ms += 5500;
        check(comes_true([&] { return asked_busy >= 5; }) && game->counts().spare == 0 && game->counts().begun == 0, "nothing for later while the game reads");
        busy = false;
        // The list, both files of BStage, and Coin: Rock and Tree are in memory.
        check(comes_true([&] { return game->counts().idle && game->counts().spare == 4; }), "the next course's files, past the book's picture");
        check(game->counts().begun == 2, "each piece of music looked into once, not read whole");
        const uint64_t used = game->counts().used;
        game->opened("rom:ObjectData/Coin.szs");
        check(game->counts().used == used + 1, "one of them opened");
    }
    std::string text;
    {
        std::ifstream in(uses.order, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    check(text.find("last rom:StageData/AStageMap1.szs\n") != text.npos, "the course played last is noted, not the title's");
    room = false;
    {
        const std::unique_ptr<nx::ReadAhead> game(nx::ReadAhead::start(uses));
        if (!game) return;
        game->opened("rom:StageData/TitleStage.szs");
        time.ms += 5500;
        asked_room = 0;
        check(comes_true([&] { return asked_room > 0 && game->counts().idle; }) && game->counts().spare == 0, "without memory to spare nothing is read for later");
    }
    room = true;
    {
        const std::unique_ptr<nx::ReadAhead> game(nx::ReadAhead::start(uses));
        if (!game) return;
        game->opened("rom:StageData/TitleStage.szs");
        time.ms += 5500;
        // The list, BStage's two and Coin. (AStage came right after the title the last time: read with the title's own.)
        check(comes_true([&] { return game->counts().idle && game->counts().spare == 4; }), "at the title: the course after the one played last");
    }
    std::error_code ec;
    fs::remove_all(root, ec);
#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)
    const auto memory = nx::free_memory();
    check(memory && *memory > (1u << 20) && *memory < (uint64_t{1} << 46), "the memory the system has to spare");
#endif
}

// The start's big reads take turns, and give way to what the start can't go on without.
void turns() {
    using Clock = std::chrono::steady_clock;
    std::atomic<int> at_once{0}, most{0}, ran{0};
    std::vector<std::thread> threads;
    for (int k = 0; k < 4; ++k)
        threads.emplace_back([&] {
            const qilin::rt::BigRead turn;
            const int now = ++at_once;
            if (now > most) most = now;
            std::this_thread::sleep_for(20ms);
            --at_once, ++ran;
        });
    for (std::thread& t : threads) t.join();
    check(most == 1 && ran == 4, "one big read at a time");
    const qilin::rt::UrgentRead urgent;
    const auto began = Clock::now();
    { const qilin::rt::BigRead turn; }
    const auto took = Clock::now() - began;
    check(took >= 450ms && took < 60s, "a big read gives way to an urgent one, and goes on without it in the end");
}

}  // namespace

int main() {
    turns();
    packed_files();
    order();
    reading();
    packed_check_queue();
    packed_check_retry();
    courses();
    next_course();
    if (failures) return 1;
    std::puts("read_ahead_test: all passed");
    return 0;
}
