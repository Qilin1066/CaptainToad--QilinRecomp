// Add-on content and the save data as the game asks for them (docs/dlc.md): al::FileLoader::listupAocCountent counts and lists the
// installed indexes (nn::aoc), mountAOCFileDevice(1) mounts index 1 as "aoc_v1" (nn::fs::MountAddOnContent),
// and Application::init checks for ObjectData/RisingDangerStep.szs there (the content version it accepts); the save
// is mounted as "save", GameData.bin written, closed and committed (nn::fs::CommitSaveData). Run on
// made-up layouts; `toad_aoc_test --real <folder>` runs the same calls on extracted add-on content (<folder>/<title
// id>/...) and prints what it found, file names only.
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>
#include <future>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <nx/runtime.h>
#include <nx/save/commit.hpp>

#include <qilin/path.hpp>

#include "process.hpp"
#include "../../tests/own_folder.hpp"
#include "platform.hpp"
#include "before_end.hpp"
#include "player_notices.hpp"
#include "nx/save/import.hpp"
#include "../src/save_tree.hpp"

namespace fs = std::filesystem;

namespace nx {
bool fs_wait_idle(int ms);  // hle_fs.cpp
bool fs_hold_for_exit(int ms);
void fs_commit_again_every(int ms);
bool fs_files_awaited();
const char* fs_last_files();
void fs_read_ahead();
void fs_choose_mods(std::vector<std::string> off, std::vector<std::string> order);
}

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        failures++;
    }
}

constexpr uint64_t kAocBase = 0x01009BF0072D5000ull;
constexpr uint32_t kPathNotFound = 2 | (1 << 9);
constexpr uint32_t kPathAlreadyExists = 2 | (2 << 9);
constexpr uint32_t kTargetLocked = 2 | (7 << 9);
constexpr uint32_t kDirectoryNotEmpty = 2 | (8 << 9);
constexpr uint32_t kMountNameAlreadyExists = 2 | (60 << 9);
constexpr uint32_t kTargetNotFound = 2 | (1002 << 9);
constexpr uint32_t kUnsupportedOperation = 2 | (6300 << 9);
constexpr uint32_t kInvalidUserBuffer = 1 | (115 << 9);
constexpr uint32_t kTimeInvalidPointer = 116 | (901 << 9), kTimeOutOfRange = 116 | (902 << 9);

uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }

// Calls a host function by the game's import name, x0.. as given; returns x0.
uint64_t hle(const char* name, std::vector<uint64_t> args) {
    nx::HleFn fn = nx::hle_lookup(name);
    if (!fn) {
        check(false, std::string("no host function ") + name);
        return ~0ull;
    }
    auto c = std::make_unique<nx::CPU>();
    for (size_t k = 0; k < args.size(); k++) c->x[k] = args[k];
    fn(*c);
    return c->x[0];
}

void account_test() {
    constexpr const char* list_users = "_ZN2nn7account12ListAllUsersEPiPNS0_3UidEi";
    constexpr const char* open_user = "_ZN2nn7account19OpenPreselectedUserEPNS0_10UserHandleE";
    constexpr const char* try_user = "_ZN2nn7account22TryOpenPreselectedUserEPNS0_10UserHandleE";
    constexpr const char* get_uid = "_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE";
    std::array<uint64_t, 2> id{};
    int32_t count = -1;
    check(hle(list_users, {0, addr(id.data()), 1}) == kInvalidUserBuffer && id[0] == 0,
          "listing users requires a count output before writing the list");
    check(hle(list_users, {addr(&count), 0, 1}) == 0 && count == 1 &&
              hle(list_users, {addr(&count), addr(id.data()), 1}) == 0 && count == 1 && id[0] != 0,
          "the account service supports both counting and returning its user");
    check(hle(open_user, {0}) == kInvalidUserBuffer && hle(try_user, {0}) == 0,
          "opening the preselected user requires space for its handle");
    std::array<uint64_t, 3> user{};
    check(hle(open_user, {addr(user.data())}) == 0 && user[2] == 1, "opening a user returns a valid handle");
    check(hle(get_uid, {addr(user.data()), 0}) == kInvalidUserBuffer && user[0] == id[0],
          "getting a user ID rejects a missing handle and leaves the output alone");
    check(hle(get_uid, {addr(user.data() + 1), addr(user.data())}) == 0 &&
              user[1] == id[0] && user[2] == id[1],
          "the user ID is read before writing an overlapping output");
}

void calendar_test() {
    struct Date {
        int16_t year;
        int8_t month, day, hour, minute, second, pad = 0;
        bool operator==(const Date&) const = default;
    };
    static_assert(sizeof(Date) == 8);
    constexpr const char* current = "_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE";
    constexpr const char* to_date = "_ZN2nn4time19ToCalendarTimeInUtcERKNS0_9PosixTimeE";
    constexpr const char* to_epoch = "_ZN2nn4time18ToPosixTimeFromUtcERKNS0_12CalendarTimeE";
    constexpr const char* local = "_ZN2nn4time11ToPosixTimeEPiPNS0_9PosixTimeEiRKNS0_12CalendarTimeE";
    constexpr const char* extra = "_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE";
    int64_t current_time = INT64_MIN;
    check(hle(current, {0}) == kInvalidUserBuffer &&
              hle(current, {addr(&current_time)}) == 0 && current_time != INT64_MIN,
          "reading the clock validates the output and returns a timestamp");

    const int64_t before = -1, extreme = INT64_MIN;
    const uint64_t date_bits = hle(to_date, {addr(&before)});
    const auto date = std::bit_cast<Date>(date_bits);
    check(date == Date{1969, 12, 31, 23, 59, 59} && int64_t(hle(to_epoch, {addr(&date)})) == before,
          "UTC calendar round-trips a second before the epoch");
    check(hle(to_date, {addr(&extreme)}) == 0, "UTC calendar rejects an unrepresentable instant");
    Date untouched{2001, 2, 3, 4, 5, 6};
    std::array<int32_t, 6> kept{7, 7, 7, 7, 7, 7};
    check(hle(extra, {addr(&untouched), addr(kept.data()), addr(&extreme)}) == kTimeOutOfRange &&
              untouched == Date{2001, 2, 3, 4, 5, 6} && kept[0] == 7 && kept[5] == 7,
          "local calendar of an unrepresentable instant is OutOfRange and leaves its outputs alone");
    check(hle(extra, {0, 0, addr(&before)}) == kTimeInvalidPointer &&
              hle(extra, {addr(&untouched), 0, 0}) == kTimeInvalidPointer,
          "local calendar without a calendar or a time is InvalidPointer");
    const Date invalid{2023, 2, 29, 12, 0, 0};
    check(hle(to_epoch, {addr(&invalid)}) == 0, "UTC calendar rejects an invalid leap day");

    const char* old_tz = std::getenv("TZ");
    const bool had_tz = old_tz != nullptr;
    const std::string previous_zone = had_tz ? old_tz : "";
#if defined(_WIN32)
    _putenv_s("TZ", "EST5EDT");
    _tzset();
#else
    setenv("TZ", "EST5EDT,M3.2.0/2,M11.1.0/2", 1);
    tzset();
#endif
    const Date repeated{2024, 11, 3, 1, 30, 0};
    int32_t count = 0;
    std::array<int64_t, 2> seconds{};
    check(hle(local, {addr(&count), addr(seconds.data()), 2, addr(&repeated)}) == 0 &&
              count == 2 && seconds[1] - seconds[0] == 3600,
          "local fallback hour returns both instants in chronological order");
    const int64_t early = seconds[0];
    seconds[1] = 71;
    check(hle(local, {addr(&count), addr(seconds.data()), 1, addr(&repeated)}) == 0 &&
              count == 1 && seconds[0] == early && seconds[1] == 71,
          "local time conversion respects the output count");
    const Date skipped{2024, 3, 10, 2, 30, 0};
    check(hle(local, {addr(&count), addr(seconds.data()), 2, addr(&skipped)}) == 0 && count == 0,
          "local spring-forward gap has no matching instant");
    std::array<int32_t, 6> info{};
    check(hle(extra, {addr(&date), addr(info.data()), addr(&early)}) == 0 && date == repeated &&
              info[4] == 1 && info[5] == -14400,
          "local calendar reports daylight saving and its UTC offset");
#if defined(_WIN32)
    _putenv_s("TZ", had_tz ? previous_zone.c_str() : "");
    _tzset();
#else
    if (had_tz) setenv("TZ", previous_zone.c_str(), 1);
    else unsetenv("TZ");
    tzset();
#endif
}

void mode_messages_test() {
    constexpr const char* pop = "_ZN2nn2oe25TryPopNotificationMessageEPj";
    constexpr const char* operation = "_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb";
    constexpr const char* performance = "_ZN2nn2oe44SetPerformanceModeChangedNotificationEnabledEb";
    uint32_t message = 0;
    nx::set_handheld(false);
    check(hle(pop, {addr(&message)}) == 0, "initial mode needs no notification");
    nx::set_handheld(true);
    check(hle(pop, {0}) == 0, "an empty notification output leaves the queue alone");
    check(hle(pop, {addr(&message)}) == 1 && message == 0x1E, "operation mode notification comes first");
    check(hle(pop, {addr(&message)}) == 1 && message == 0x1F, "performance mode notification follows");
    check(hle(pop, {addr(&message)}) == 0, "no extra mode notifications");
    hle(operation, {0});
    nx::set_handheld(false);
    check(hle(pop, {addr(&message)}) == 1 && message == 0x1F && hle(pop, {addr(&message)}) == 0,
          "the guest can subscribe only to performance mode changes");
    hle(performance, {0});
    nx::set_handheld(true);
    check(hle(pop, {addr(&message)}) == 0, "disabled notifications are not queued");
    hle(operation, {1});
    hle(performance, {1});
    for (unsigned i = 0; i < 33; ++i) nx::set_handheld((i & 1u) != 0);
    check(hle(pop, {addr(&message)}) == 1 && message == 0x1E &&
              hle(pop, {addr(&message)}) == 1 && message == 0x1F &&
              hle(pop, {addr(&message)}) == 0 && hle("_ZN2nn2oe16GetOperationModeEv", {}) == 1,
          "a full notification queue retains the latest mode transition");
}

const char* const kCount = "_ZN2nn3aoc17CountAddOnContentEv";
const char* const kList = "_ZN2nn3aoc16ListAddOnContentEPiii";
const char* const kCacheSize = "_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmi";
const char* const kMount = "_ZN2nn2fs17MountAddOnContentEPKciPvm";
const char* const kUnmount = "_ZN2nn2fs7UnmountEPKc";
const char* const kEntryType = "_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc";
const char* const kFreeSpace = "_ZN2nn2fs16GetFreeSpaceSizeEPlPKc";
const char* const kTotalSpace = "_ZN2nn2fs17GetTotalSpaceSizeEPlPKc";
const char* const kOpen = "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci";
const char* const kRead = "_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm";
const char* const kSize = "_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE";
const char* const kClose = "_ZN2nn2fs9CloseFileENS0_10FileHandleE";
const char* const kOpenDir = "_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci";
const char* const kCountDir = "_ZN2nn2fs22GetDirectoryEntryCountEPlNS0_15DirectoryHandleE";
const char* const kReadDir = "_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl";
const char* const kCloseDir = "_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE";
const char* const kCreateDir = "_ZN2nn2fs15CreateDirectoryEPKc";
const char* const kDeleteDir = "_ZN2nn2fs15DeleteDirectoryEPKc";
const char* const kDeleteFile = "_ZN2nn2fs10DeleteFileEPKc";
const char* const kRenameFile = "_ZN2nn2fs10RenameFileEPKcS2_";
const char* const kRenameDir = "_ZN2nn2fs15RenameDirectoryEPKcS2_";
const char* const kEnsureSave = "_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE";
const char* const kMountSave = "_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE";
const char* const kCommit = "_ZN2nn2fs14CommitSaveDataEPKc";
const char* const kCreate = "_ZN2nn2fs10CreateFileEPKcl";
const char* const kWrite = "_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE";
const char* const kFlush = "_ZN2nn2fs9FlushFileENS0_10FileHandleE";
const char* const kSetSize = "_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl";
constexpr uint32_t kOutOfRange = 2 | (3005 << 9);

// listupAocCountent: CountAddOnContent, then ListAddOnContent(list, 0, count).
std::vector<int32_t> listup() {
    const int32_t count = int32_t(hle(kCount, {}));
    if (count < 1) return {};
    std::vector<int32_t> list(size_t(count), -1);
    const int32_t listed = int32_t(hle(kList, {addr(list.data()), 0, uint64_t(count)}));
    list.resize(size_t(std::max(listed, 0)));
    return list;
}

// mountAOCFileDevice(index): only an index listed; the cache size, then MountAddOnContent("aoc_v<index>").
bool mount_index(const std::vector<int32_t>& listed, int32_t index, std::vector<uint8_t>& cache) {
    if (std::find(listed.begin(), listed.end(), index) == listed.end()) return false;
    uint64_t size = 0;
    if (hle(kCacheSize, {addr(&size), uint64_t(index)}) != 0) return false;
    cache.assign(size_t(size), 0);
    const std::string name = "aoc_v" + std::to_string(index);
    return hle(kMount, {addr(name.c_str()), uint64_t(index), addr(cache.data()), size}) == 0;
}

bool exists(const std::string& path, uint32_t* type = nullptr) {
    uint32_t t = 99;
    const bool ok = hle(kEntryType, {addr(&t), addr(path.c_str())}) == 0;
    if (type) *type = t;
    return ok;
}

std::string read_file(const std::string& path) {
    uint64_t handle = 0;
    if (hle(kOpen, {addr(&handle), addr(path.c_str()), 1}) != 0) return "(not opened)";
    int64_t size = -1;
    hle(kSize, {addr(&size), handle});
    std::string out(size_t(std::max<int64_t>(size, 0)), '\0');
    uint64_t got = 0;
    hle(kRead, {addr(&got), handle, 0, addr(out.data()), out.size()});
    out.resize(size_t(got));
    hle(kClose, {handle});
    return out;
}

std::vector<std::string> list_dir(const std::string& path) {
    uint64_t handle = 0;
    std::vector<std::string> names;
    if (hle(kOpenDir, {addr(&handle), addr(path.c_str()), 3}) != 0) return names;
    std::vector<uint8_t> entries(0x310 * 8);
    for (;;) {
        int64_t n = 0;
        hle(kReadDir, {addr(&n), addr(entries.data()), handle, 8});
        if (n <= 0) break;
        for (int64_t k = 0; k < n; k++) names.emplace_back(reinterpret_cast<const char*>(entries.data() + 0x310 * k));
    }
    hle(kCloseDir, {handle});
    return names;
}

void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

void set_aoc(std::initializer_list<std::pair<uint64_t, fs::path>> packs) {
    nx::process().aoc.clear();
    for (const auto& [id, dir] : packs) nx::process().aoc[id] = qilin::utf8_path(dir);
}

void positional_reads(const fs::path& path) {
    write(path, "NSO0");
    if (FILE* input = nx::plat::fopen_utf8(qilin::utf8_path(path), "rb")) {
        std::setvbuf(input, nullptr, _IONBF, 0);
        check(std::fgetc(input) == 'N', "stream begins at the first byte");
        std::array<char, 4> scattered{};
        std::array<std::thread, 4> reads;
        for (size_t i = 0; i < reads.size(); ++i)
            reads[i] = std::thread([&, i] { nx::plat::read_at(input, int64_t(i), &scattered[i], 1); });
        for (auto& thread : reads) thread.join();
        check(std::string(scattered.data(), scattered.size()) == "NSO0" && std::fgetc(input) == 'S',
              "concurrent positional reads preserve the stream cursor");
        std::error_code error;
        check(nx::plat::read_at(input, 3, scattered.data(), scattered.size(), &error) == 1 && !error,
              "a positional read at EOF reports the transferred bytes");
        check(nx::plat::read_at(input, INT64_MAX, scattered.data(), 2, &error) == 0 &&
              error == std::errc::invalid_argument, "an unrepresentable file range is rejected before reading");
        check(nx::plat::read_at(input, 0, nullptr, 0, &error) == 0 && !error,
              "an empty positional read clears a previous error");
        std::fclose(input);
    } else {
        check(false, "can open a positional read fixture");
    }
}

void synthetic(const fs::path& root) {
    const fs::path shrine = root / "aoc" / "01009BF0072D5001", special = root / "aoc" / "01009BF0072D5002";
    write(shrine / "ObjectData" / "RisingDangerStep.szs", "step");
    write(shrine / "StageData" / "RisingDangerStage.szs", "stage");
    std::string large(144000, 'a');
    for (size_t i = 0; i < large.size(); ++i) large[i] = char(i % 251);
    write(shrine / "StageData" / "Fixture.bin", large);
    write(special / "data.szs", "x");
    write(root / "romfs" / "ObjectData" / "Base.szs", "base");
    write(root / "elsewhere.txt", "outside");
    nx::process().romfs = qilin::utf8_path(root / "romfs");
    nx::process().data = qilin::utf8_path(root / "data");

    // Both packs, given out of order (layout.txt's order is the player's): indexes 1 and 2, ascending.
    set_aoc({{kAocBase + 2, special}, {kAocBase + 1, shrine}});
    check(hle(kCount, {}) == 2, "count: two packs");
    const std::vector<int32_t> listed = listup();
    check(listed == std::vector<int32_t>{1, 2}, "list: indexes 1 and 2 in order");
    {
        int32_t out[4] = {-1, -1, -1, -1};
        check(hle(kList, {addr(out), 1, 4}) == 1 && out[0] == 2 && out[1] == -1, "list: from offset 1, room for 4");
        check(hle(kList, {addr(out), 0, 1}) == 1 && out[0] == 1, "list: room for one");
        check(hle(kList, {addr(out), 2, 4}) == 0, "list: offset past the end");
        check(hle(kList, {addr(out), 0, 0}) == 0, "list: room for none");
        check(hle(kList, {0, 0, 2}) == 0, "list: an absent buffer receives no add-on content indices");
    }

    // The game's mount: index 1 under "aoc_v1", then its content version check.
    std::vector<uint8_t> cache;
    check(mount_index(listed, 1, cache), "mount: index 1 as aoc_v1");
    check(!cache.empty(), "mount: a cache size");
    uint32_t type = 99;
    check(exists("aoc_v1:/ObjectData/RisingDangerStep.szs", &type) && type == 1, "aoc_v1: RisingDangerStep.szs is a file");
    check(exists("aoc_v1:/StageData", &type) && type == 0, "aoc_v1: StageData is a folder");
    check(!exists("aoc_v1:/ObjectData/Base.szs"), "aoc_v1: the base game's files aren't in it");
    check(read_file("aoc_v1:/StageData/RisingDangerStage.szs") == "stage", "aoc_v1: a file's contents");
    check(read_file("aoc_v1:/StageData/Fixture.bin") == large, "aoc_v1: readback across several host chunks");
    int64_t available = -1;
    check(hle(kFreeSpace, {addr(&available), addr("aoc_v1:/")}) == 0 && available == 0,
          "read-only add-on mounts have no space available for writing");
    {
        uint64_t handle = 0;
        check(hle(kOpen, {0, addr("aoc_v1:/StageData/Fixture.bin"), 1}) == kOutOfRange,
              "file open requires a destination for its handle");
        check(hle(kOpen, {addr(&handle), 0, 1}) == kPathNotFound,
              "file open reports an absent path");
        check(hle(kOpen, {addr(&handle), addr("aoc_v1:/StageData/Fixture.bin"), 0}) == kUnsupportedOperation &&
                  hle(kOpen, {addr(&handle), addr("aoc_v1:/StageData/Fixture.bin"), 5}) == kUnsupportedOperation && handle == 0,
              "file open requires read or write access and only allows append with write");
        check(hle(kOpenDir, {addr(&handle), addr("aoc_v1:/StageData"), 0x80000000}) == kUnsupportedOperation &&
                  hle(kOpenDir, {addr(&handle), addr("aoc_v1:/StageData"), 0x22}) == kUnsupportedOperation && handle == 0,
              "directory open requires an entry type and validates its mode bits");
        check(hle(kOpenDir, {addr(&handle), addr("aoc_v1:/StageData"), 2}) == 0,
              "directory open returns a valid cursor");
        int64_t total = -1;
        check(hle(kCountDir, {addr(&total), handle}) == 0 && total == 2, "the cursor reports its total file count");
        check(hle(kCountDir, {0, handle}) == kOutOfRange, "directory count requires an output pointer");
        int64_t count = -1;
        std::array<uint8_t, 0x310> entry{};
        check(hle(kReadDir, {addr(&count), 0, handle, 1}) == kOutOfRange && count == -1,
              "a missing directory buffer leaves the count and cursor alone");
        check(hle(kReadDir, {addr(&count), addr(entry.data()), handle, 1}) == 0 && count == 1 &&
                  std::string_view(reinterpret_cast<const char*>(entry.data())) == "Fixture.bin",
              "the next directory read still returns the first sorted entry");
        check(hle(kReadDir, {addr(&count), addr(entry.data()), handle, 1}) == 0 && count == 1,
              "the next directory read gets the second entry");
        check(hle(kReadDir, {addr(&count), 0, handle, 1}) == 0 && count == 0,
              "a directory at EOF can return zero entries without a buffer");
        check(hle(kCountDir, {addr(&total), handle}) == 0 && total == 2, "enumeration leaves the total unchanged");
        hle(kCloseDir, {handle});
        check(hle(kCountDir, {addr(&total), handle}) == kTargetNotFound && total == 2,
              "a closed directory has no count and leaves the output untouched");

        check(hle(kOpenDir, {addr(&handle), addr("aoc_v1:/StageData"), 0x80000002}) == 0,
              "open an add-on directory without file sizes");
        check(hle(kReadDir, {addr(&count), addr(entry.data()), handle, 1}) == 0 && count == 1 &&
                  std::string_view(reinterpret_cast<const char*>(entry.data())) == "Fixture.bin" &&
                  std::all_of(entry.begin() + 0x308, entry.end(), [](uint8_t byte) { return byte == 0; }),
              "file listing keeps the name and leaves the size clear when requested");
        hle(kCloseDir, {handle});
    }
    {
        uint64_t handle = 0, count = 0;
        std::array<char, 8> tail{};
        check(hle(kOpen, {addr(&handle), addr("aoc_v1:/StageData/Fixture.bin"), 1}) == 0, "aoc_v1: open for a partial read");
        check(hle(kRead, {addr(&count), handle, large.size() - 3, addr(tail.data()), tail.size()}) == 0 &&
                  count == 3 && std::string(tail.data(), 3) == large.substr(large.size() - 3),
              "a read beyond the file end returns its available bytes");
        hle(kClose, {handle});
    }
    check(list_dir("aoc_v1:/") == std::vector<std::string>{"ObjectData", "StageData"},
          "aoc_v1: its root folder has a stable order");
    {
        uint64_t handle = 0;
        check(hle(kOpenDir, {addr(&handle), addr("aoc_v1:/"), 3}) == 0, "open the directory for an invalid count test");
        int64_t count = 23;
        check(hle(kReadDir, {addr(&count), 0, handle, UINT64_MAX}) == kOutOfRange && count == 23,
              "negative directory entry limits leave the output alone");
        hle(kCloseDir, {handle});
    }
    check(!exists("aoc_v1:/../elsewhere.txt") && !exists("aoc_v1:/ObjectData/../../elsewhere.txt"),
          "aoc_v1: nothing outside the pack");
    {
        uint64_t handle = 0;
        const char* path = "aoc_v1:/StageData/RisingDangerStage.szs";
        check(uint32_t(hle(kOpen, {addr(&handle), addr(path), 2 | 4})) == kUnsupportedOperation, "aoc_v1: read only");
    }
    check(uint32_t(hle(kMount, {addr("aoc_v1"), 1, addr(cache.data()), cache.size()})) == kMountNameAlreadyExists,
          "mount: the same name twice");
    check(uint32_t(hle(kMount, {addr("aoc_v3"), 3, addr(cache.data()), cache.size()})) == kTargetNotFound,
          "mount: an index not installed");
    std::vector<uint8_t> cache2;
    check(mount_index(listed, 2, cache2) && exists("aoc_v2:/data.szs"), "mount: index 2 as aoc_v2 (the game never does)");
    uint64_t old_file = 0, old_dir = 0, other_file = 0;
    check(hle(kOpen, {addr(&old_file), addr("aoc_v1:/StageData/Fixture.bin"), 1}) == 0 &&
              hle(kOpenDir, {addr(&old_dir), addr("aoc_v1:/StageData"), 3}) == 0 &&
              hle(kOpen, {addr(&other_file), addr("aoc_v2:/data.szs"), 1}) == 0,
          "open file and directory handles on separate mounts");
    hle(kUnmount, {addr("aoc_v1")});
    int64_t result = -1;
    check(hle(kSize, {addr(&result), old_file}) == kTargetNotFound &&
              hle(kCountDir, {addr(&result), old_dir}) == kTargetNotFound && result == -1,
          "the unmounted add-on invalidates its file and directory handles");
    check(hle(kSize, {addr(&result), other_file}) == 0 && result > 0, "a different mount keeps its open files");
    hle(kUnmount, {addr("aoc_v2")});
    check(uint32_t(hle(kEntryType, {addr(&type), addr("aoc_v1:/StageData")})) == kPathNotFound, "unmount: aoc_v1 gone");
    check(hle(kEntryType, {0, addr("aoc_v1:/StageData")}) == kOutOfRange &&
          hle(kCacheSize, {0, 1}) == kOutOfRange, "metadata calls require storage for their results");
    check(mount_index(listed, 1, cache), "mount: again after unmounting");
    hle(kUnmount, {addr("aoc_v1")});

    // Only the second pack: listed, and the game's mount of index 1 finds nothing to mount.
    set_aoc({{kAocBase + 2, special}});
    const std::vector<int32_t> only2 = listup();
    check(only2 == std::vector<int32_t>{2}, "only pack 2: listed alone");
    check(!mount_index(only2, 1, cache), "only pack 2: index 1 isn't mounted");
    check(uint32_t(hle(kMount, {addr("aoc_v1"), 1, addr(cache.data()), cache.size()})) == kTargetNotFound,
          "only pack 2: MountAddOnContent(1) says not found");

    // No packs, or another game's: nothing.
    set_aoc({});
    check(hle(kCount, {}) == 0 && listup().empty(), "no packs: none counted");
    set_aoc({{0x0100000000011001ull, shrine}, {kAocBase, shrine}, {kAocBase + 0x1000, shrine}});
    check(hle(kCount, {}) == 0, "another game's packs, the base id itself and beyond 0xFFF: none counted");
    check(hle(kMount, {addr("aoc_bad"), 0, addr(cache.data()), cache.size()}) == kTargetNotFound &&
          hle(kMount, {addr("aoc_bad"), 0x1000, addr(cache.data()), cache.size()}) == kTargetNotFound,
          "unsupported add-on indexes cannot be mounted even when listed in the layout");
    set_aoc({{kAocBase + 1, shrine / "missing"}, {kAocBase + 2, special / "not-a-folder"}, {kAocBase + 3, shrine}});
    write(special / "not-a-folder", "fixture");
    check(listup() == std::vector<int32_t>{3}, "only configured add-on folders that exist are listed");
}

// The game's save (al::SaveDataSequence*): EnsureSaveData, MountSaveData("save"), then GameData.bin written in
// place, closed and committed. Only a commit reaches <data>/save; what wasn't committed is gone at the next mount.
std::string host_save(const fs::path& data) {
    std::ifstream f(data / "save" / "GameData.bin", std::ios::binary);
    return f ? std::string(std::istreambuf_iterator<char>(f), {}) : "(none)";
}

// The backups in `data` that hold `text` (nothing: all), as their names, and the last thing the player was told.
std::vector<std::string> kept_saves(const fs::path& data, const std::string& text = {}) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const fs::path& one : nx::save::list_save_backups(data, ec)) {
        std::ifstream f(one / "GameData.bin", std::ios::binary);
        if (text.empty() || std::string(std::istreambuf_iterator<char>(f), {}) == text) names.push_back(one.filename().string());
    }
    return names;
}
bool told_of(const std::string& start, const std::string& name) {
    const auto said = nx::player_notices().take();
    return said && std::string_view(said->text).starts_with(start) && said->value == name;
}

bool write_save(const std::string& text) {
    uint64_t handle = 0;
    const char* path = "save:/GameData.bin";
    if (!exists(path) && hle(kCreate, {addr(path), text.size()}) != 0) return false;
    if (hle(kOpen, {addr(&handle), addr(path), 2 | 4}) != 0) return false;
    const uint32_t option = 0;
    const bool ok = hle(kWrite, {handle, 0, addr(text.data()), text.size(), addr(&option)}) == 0;
    hle(kClose, {handle});
    return ok;
}

void saves(const fs::path& root) {
    const fs::path data = root / "data";
    nx::process().data = qilin::utf8_path(data);
    const uint64_t uid[2] = {1, 2};
    check(hle(kMountSave, {0, addr(uid)}) == kPathNotFound &&
          hle(kMountSave, {addr("invalid:name"), addr(uid)}) == kPathNotFound &&
          !fs::exists(data / "save.work"), "invalid mount names do not create a working save");
    write(data / "save.old" / "GameData.bin", "previous");
    write(data / "save.tmp", "block recovery");
    check(hle(kEnsureSave, {addr(uid)}) == kTargetLocked && !fs::exists(data / "save") &&
              fs::exists(data / "save.old" / "GameData.bin"),
          "EnsureSaveData cannot replace a recoverable save with an empty one when recovery is blocked");
    fs::remove(data / "save.tmp");
    check(hle(kEnsureSave, {addr(uid)}) == 0 && host_save(data) == "previous",
          "EnsureSaveData recovers the previous save once the obstruction is gone");
    fs::remove(data / "save" / "GameData.bin");
    check(hle(kEnsureSave, {addr(uid)}) == 0, "save: EnsureSaveData");
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0, "save: MountSaveData");
    check(uint32_t(hle(kMountSave, {addr("save"), addr(uid)})) == kMountNameAlreadyExists, "save: mounted twice");
    check(!exists("save:/GameData.bin"), "save: none at first");
    int64_t capacity = -1, available = -1;
    check(hle(kTotalSpace, {addr(&capacity), addr("save:/")}) == 0 && capacity > 0 &&
              hle(kFreeSpace, {addr(&available), addr("save:/")}) == 0 && available >= 0 && available <= capacity,
          "save space reflects the volume that holds the working data folder");
    check(hle(kTotalSpace, {0, addr("save:/")}) == kOutOfRange &&
              hle(kFreeSpace, {addr(&available), addr("missing:/")}) == kPathNotFound,
          "space queries require a valid output pointer and mount");

    check(hle(kCreateDir, {addr("save:/working")}) == 0, "save: create a directory to rename");
    write(data / "save.work" / "working" / "from.bin", "one");
    write(data / "save.work" / "working" / "kept.bin", "two");
    check(hle(kRenameFile, {addr("save:/working/from.bin"), addr("save:/working/kept.bin")}) == kPathAlreadyExists &&
              read_file("save:/working/from.bin") == "one" && read_file("save:/working/kept.bin") == "two",
          "rename cannot replace an existing save file");
    check(hle(kMountSave, {addr("save_alias"), addr(uid)}) == 0, "save: mount the working copy under another name");
    check(hle(kRenameFile, {addr("save:/working/from.bin"), addr("save_alias:/working/to.bin")}) == kUnsupportedOperation &&
              !exists("save:/working/to.bin"), "rename stays within the original mount");
    hle(kUnmount, {addr("save_alias")});
    check(hle(kRenameFile, {addr("save:/working/from.bin"), addr("save:/working/to.bin")}) == 0 &&
              !exists("save:/working/from.bin") && read_file("save:/working/to.bin") == "one",
          "rename moves a save file within its working copy");
    check(hle(kRenameDir, {addr("save:/working"), addr("save:/renamed")}) == 0 &&
              !exists("save:/working") && read_file("save:/renamed/to.bin") == "one",
          "directory rename keeps the files it contains");
    check(hle(kDeleteDir, {addr("save:/renamed")}) == kDirectoryNotEmpty && exists("save:/renamed/to.bin"),
          "non-recursive directory removal preserves existing files");
    check(hle(kDeleteFile, {addr("save:/renamed/to.bin")}) == 0 &&
              hle(kDeleteFile, {addr("save:/renamed/kept.bin")}) == 0 &&
              hle(kDeleteDir, {addr("save:/renamed")}) == 0 && !exists("save:/renamed"),
          "the game can remove an empty working directory");
    check(hle(kDeleteDir, {addr("save:/.")}) == kUnsupportedOperation &&
              hle(kRenameDir, {addr("save:/"), addr("save:/other")}) == kUnsupportedOperation &&
              fs::is_directory(data / "save.work"), "the working save root cannot be removed or moved");

    check(write_save("first"), "save: GameData.bin written");
    check(read_file("save:/GameData.bin") == "first", "save: the game reads back what it wrote");
    check(host_save(data) == "(none)", "save: nothing committed before the commit");
    check(hle(kCommit, {addr("save")}) == 0, "save: CommitSaveData");
    check(host_save(data) == "first", "save: committed");
    check(uint32_t(hle(kCommit, {addr("rom")})) == kTargetNotFound, "save: commit on a name not mounted");

    // Written, not committed, unmounted: the next mount has the committed save.
    check(write_save("second"), "save: written again");
    uint64_t old_save = 0;
    check(hle(kOpen, {addr(&old_save), addr("save:/GameData.bin"), 2}) == 0, "leave a save file open during unmount");
    hle(kUnmount, {addr("save")});
    check(host_save(data) == "first", "save: unmounted without a commit, the save as committed");
    check(!fs::exists(data / "save.work"), "save: the working copy gone with the mount");
    int64_t old_size = -1;
    check(hle(kSize, {addr(&old_size), old_save}) == kTargetNotFound && old_size == -1,
          "the closed working copy cannot be reached through an old handle");
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0, "save: mounted again");
    check(read_file("save:/GameData.bin") == "first", "save: the uncommitted write is gone");

    // Written and committed: kept across a remount.
    check(write_save("third!") && hle(kCommit, {addr("save")}) == 0, "save: written and committed");
    hle(kUnmount, {addr("save")});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && read_file("save:/GameData.bin") == "third!",
          "save: the commit kept");
    hle(kUnmount, {addr("save")});
    check(host_save(data) == "third!", "save: on disk");

    // A commit that fails (a full disk): what the game wrote stays its save's working copy, over an unmount too, and is
    // committed once there is room, without the game asking again. Once it writes something else it isn't: that may be
    // half a save.
    const auto full = [](bool yes) { nx::save::detail::room_for_test = yes ? 0 : -1; };
    nx::fs_commit_again_every(0);
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && write_save("fourth"), "save: written for the full disk");
    full(true);
    check(hle(kCommit, {addr("save")}) != 0 && host_save(data) == "third!", "save: a full disk: the commit fails, the save before stays");
    hle(kUnmount, {addr("save")});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && read_file("save:/GameData.bin") == "fourth" && host_save(data) == "third!",
          "save: mounted anew the game reads what it wrote");
    full(false);
    hle(kUnmount, {addr("save")});
    check(host_save(data) == "fourth" && !fs::exists(data / "save.work"), "save: kept once there is room");
    nx::fs_commit_again_every(20);
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && write_save("fifth!"), "save: written again");
    full(true);
    check(hle(kCommit, {addr("save")}) != 0, "save: the disk is full again");
    full(false);
    for (int k = 0; k < 500 && host_save(data) != "fifth!"; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(host_save(data) == "fifth!", "save: kept by itself while the game goes on");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // (the thread that did has ended)
    nx::fs_commit_again_every(0);
    full(true);
    check(write_save("sixth!") && hle(kCommit, {addr("save")}) != 0, "save: a third time");
    full(false);
    check(write_save("half a"), "save: something else begun");
    hle(kUnmount, {addr("save")});
    check(host_save(data) == "fifth!" && !fs::exists(data / "save.work"), "save: what was begun since isn't kept in its place");
    // The disk still full when the player leaves: the last save is kept all the same, by the end's own hand or the next start's.
    const nx::BeforeEnd at_end = nx::g_before_end.load();
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && write_save("sixth!"), "end: written");
    full(true);
    check(hle(kCommit, {addr("save")}) != 0 && host_save(data) == "fifth!", "end: no room for it");
    if (at_end) at_end(false);
    check(host_save(data) == "sixth!" && !fs::exists(data / "save.due"), "end: kept as the program ends, without any room");
    full(false);
    hle(kUnmount, {addr("save")});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && write_save("sevens"), "end: written again");
    full(true);
    check(hle(kCommit, {addr("save")}) != 0 && host_save(data) == "sixth!" && fs::exists(data / "save.due"), "end: no room again");
    const fs::path killed = root / "killed";
    fs::copy(data, killed, fs::copy_options::recursive);  // (as a kill here leaves it)
    check(write_save("half b") && !fs::exists(data / "save.due"), "end: something else begun: no longer the last save");
    std::error_code gone;
    fs::copy(data, root / "killed-2", fs::copy_options::recursive);
    (void)nx::save::at_startup(killed, nx::save::Environment{}, {});
    (void)nx::save::at_startup(root / "killed-2", nx::save::Environment{}, {});
    check(host_save(killed) == "sevens" && host_save(root / "killed-2") == "sixth!", "end: a killed game's last save is there at the next start, and never half of one");
    full(false);
    fs::remove_all(killed, gone), fs::remove_all(root / "killed-2", gone);
    hle(kUnmount, {addr("save")});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && write_save("third!") && hle(kCommit, {addr("save")}) == 0, "save: as before");
    hle(kUnmount, {addr("save")});

    // A write with the flush option, FlushFile and SetFileSize answer success when the disk takes them; a negative
    // size is out of range (not a huge file); and nothing is left mid-call for the window's close to wait on.
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0, "save: mounted for the flushes");
    constexpr const char* created = "save:/created.bin";
    check(hle(kCreate, {addr(created), 4}) == 0 && read_file(created) == std::string(4, '\0'),
          "file creation returns only after the new handle has the requested size");
    check(hle(kCreate, {addr(created), 12}) == kPathAlreadyExists && read_file(created) == std::string(4, '\0'),
          "creating an existing path preserves its original file");
    check(hle(kDeleteFile, {addr(created)}) == 0, "remove the created file from the working copy");
    uint64_t handle = 0;
    check(hle(kOpen, {addr(&handle), addr("save:/GameData.bin"), 2 | 4}) == 0, "flush: opened for writing");
    check(hle(kSize, {0, handle}) == kOutOfRange, "file size requires storage for its result");
    const uint32_t flush = 1;
    uint64_t written_count = 7;
    char untouched = '!';
    check(hle(kRead, {addr(&written_count), handle, 0, addr(&untouched), 1}) == kUnsupportedOperation &&
              written_count == 0 && untouched == '!', "a write-only handle can't read or change the supplied buffer");
    const std::string visible = "visible";
    check(hle(kWrite, {handle, 0, addr(visible.data()), visible.size(), 0}) == 0 &&
              read_file("save:/GameData.bin") == visible && host_save(data) == "third!",
          "a successful uncommitted write is visible through another handle on the working copy");
    const std::string text = "flushed";
    check(hle(kWrite, {handle, 0, addr(text.data()), text.size(), addr(&flush)}) == 0, "flush: a write with the flush option");
    check(hle(kFlush, {handle}) == 0, "flush: FlushFile");
    check(hle(kFlush, {0}) == kTargetNotFound, "flush: an unknown handle reports an error");
    check(uint32_t(hle(kSetSize, {handle, uint64_t(-1)})) == kOutOfRange, "flush: SetFileSize(-1) is out of range");
    check(hle(kSetSize, {handle, 4}) == 0, "flush: SetFileSize(4)");
#if !defined(_WIN32)
    const auto work = data / "save.work";
    fs::rename(work / "GameData.bin", work / "renamed.bin");
    write(work / "GameData.bin", "replacement");
    check(hle(kSetSize, {handle, 3}) == 0 && fs::file_size(work / "renamed.bin") == 3 &&
              fs::file_size(work / "GameData.bin") == 11, "resize acts on the file handle through a rename");
    fs::remove(work / "GameData.bin");
    fs::rename(work / "renamed.bin", work / "GameData.bin");
    check(hle(kSetSize, {handle, 4}) == 0, "restore the size on the same file handle");
    check(hle(kWrite, {handle, 3, addr("s"), 1, addr(&flush)}) == 0, "restore the last byte");
#endif
    hle(kClose, {handle});
    check(read_file("save:/GameData.bin") == "flus", "flush: the write and the new size read back");
    check(hle(kCommit, {addr("save")}) == 0 && host_save(data) == "flus", "flush: committed");
    check(nx::fs_wait_idle(100), "flush: no file call left going");
    hle(kUnmount, {addr("save")});
}

int real(const fs::path& folder) {
    std::printf("add-on content in %s:\n", qilin::utf8_path(folder).c_str());
    nx::process().aoc.clear();
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(folder, ec)) {
        const std::string name = qilin::utf8_path(e.path().filename());
        char* end = nullptr;
        const uint64_t id = std::strtoull(name.c_str(), &end, 16);
        if (*end || !e.is_directory()) continue;
        nx::process().aoc[id] = qilin::utf8_path(e.path());
        uint64_t files = 0;
        for (const auto& f : fs::recursive_directory_iterator(e.path(), ec))
            if (f.is_regular_file()) files++;
        std::printf("  %016llX: %llu files\n", static_cast<unsigned long long>(id), static_cast<unsigned long long>(files));
    }
    const std::vector<int32_t> listed = listup();
    std::printf("CountAddOnContent %d, ListAddOnContent:", int(hle(kCount, {})));
    for (int32_t i : listed) std::printf(" %d", i);
    std::printf("\n");
    std::vector<uint8_t> cache;
    const bool mounted = mount_index(listed, 1, cache);
    std::printf("mountAOCFileDevice(1) as aoc_v1: %s\n", mounted ? "mounted" : "not mounted");
    if (mounted) {
        const bool version = exists("aoc_v1:/ObjectData/RisingDangerStep.szs");
        std::printf("aoc_v1:/ObjectData/RisingDangerStep.szs: %s (the content version the game accepts: %s)\n",
                    version ? "there" : "missing", version ? "yes" : "no");
        for (const std::string& top : list_dir("aoc_v1:/"))
            std::printf("  aoc_v1:/%s: %zu entries\n", top.c_str(), list_dir("aoc_v1:/" + top).size());
        check(version, "real: RisingDangerStep.szs in pack 1");
        hle(kUnmount, {addr("aoc_v1")});
    }
    check(mounted, "real: pack 1 mounted");
    return failures ? 1 : 0;
}

}  // namespace

// The RomFS's and add-on content's files and folders don't wait for the save's locks: with both held (as through a
// save's mount, its writes and its working copy's removal; fs_hold_for_exit keeps them to the end), a read-only
// mount is mounted, its file opened, measured, read and closed, its folder listed; and a save file is opened to read,
// measured and read. Last: the locks are never let go.
// A packed file (Yaz0) with `text` in it, as it is.
std::string packed(const std::string& text) {
    std::string out = "Yaz0" + std::string(3, '\0') + char(text.size()) + std::string(8, '\0');
    for (size_t k = 0; k < text.size(); ++k) out += k % 8 ? "" : "\xFF", out += text[k];
    return out;
}

// The game's files while their drive is pulled out, or cut short under it: the game's thread waits and goes on once they
// are back; what can't be read is an error, never fewer bytes than the file has.
void files_that_go(const fs::path& root) {
    const fs::path packs = root / "packs", away = root / "packs-away";
    write(packs / "ObjectData" / "Here.szs", "here");
    write(packs / "ObjectData" / "Short.bin", std::string(200000, 's'));
    set_aoc({{kAocBase + 1, packs}});
    std::vector<uint8_t> cache(0x1000);
    check(hle(kMount, {addr("gone"), 1, addr(cache.data()), cache.size()}) == 0, "gone: mounted");
    uint32_t type = 9;
    check(exists("gone:/ObjectData/Here.szs", &type) && type == 1 && read_file("gone:/ObjectData/Here.szs") == "here" &&
              exists("gone:/ObjectData", &type) && type == 0 && !exists("gone:/ObjectData/Missing.szs") && !nx::fs_files_awaited(),
          "gone: a file asked about and then opened, a folder, and one that isn't there (no waiting for it)");
    check(std::string(nx::fs_last_files()).starts_with("gone:/ObjectData/Here.szs, "), "gone: a crash's report names the last file");
    std::error_code ec;
    fs::rename(packs, away, ec);
    check(!ec, "gone: no file of theirs is still open");
    auto open = std::async(std::launch::async, [] { return exists("gone:/ObjectData/Here.szs") && read_file("gone:/ObjectData/Here.szs") == "here"; });
    // (Up to 5 s: a busy machine may let the thread come to its wait late.)
    for (int k = 0; k < 500 && !nx::fs_files_awaited(); ++k) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    check(nx::fs_files_awaited() && open.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout, "gone: the game waits");
    fs::rename(away, packs, ec);
    check(open.wait_for(std::chrono::seconds(5)) == std::future_status::ready && open.get() && !nx::fs_files_awaited(), "gone: and goes on");

    uint64_t handle = 0, count = 7;
    std::string buffer(200000, '-');
    check(hle(kOpen, {addr(&handle), addr("gone:/ObjectData/Short.bin"), 1}) == 0, "short: opened");
    fs::resize_file(packs / "ObjectData" / "Short.bin", 1000, ec);
    check(ec || (hle(kRead, {addr(&count), handle, 0, addr(buffer.data()), buffer.size()}) == kTargetLocked && count == 0),
          "short: a file cut under the game is an error, not a shorter read");
    write(packs / "ObjectData" / "Short.bin", std::string(200000, 't'));
    check(ec || (hle(kRead, {addr(&count), handle, 0, addr(buffer.data()), buffer.size()}) == 0 && count == 200000 && buffer.back() == 't'),
          "short: whole again, it is read");
    // Eight threads on one open file, each its own part.
    std::string large(3000000, '\0');
    for (size_t k = 0; k < large.size(); ++k) large[k] = char(k * 31 >> 7);
    write(packs / "ObjectData" / "Large.bin", large);
    uint64_t shared = 0;
    check(hle(kOpen, {addr(&shared), addr("gone:/ObjectData/Large.bin"), 1}) == 0, "shared: opened");
    std::vector<std::future<bool>> readers;
    for (uint64_t t = 0; t < 8; ++t)
        readers.push_back(std::async(std::launch::async, [&large, shared, t] {
            std::string part(70001, '\0');
            bool ok = true;
            for (uint64_t k = 0; k < 60; ++k) {
                const uint64_t from = (t * 500009 + k * 104729) % large.size();
                uint64_t got = 0;
                ok = ok && hle(kRead, {addr(&got), shared, from, addr(part.data()), part.size()}) == 0 &&
                     std::string_view(large).substr(from, part.size()) == std::string_view(part).substr(0, size_t(got));
            }
            return ok;
        }));
    bool all = true;
    for (auto& one : readers) all = one.get() && all;
    check(all, "shared: eight threads read one open file");
    hle(kClose, {shared}), hle(kClose, {handle});
    hle(kUnmount, {addr("gone")});
}

// The save when its working copy can't be made at the start, and when it can't be read: never taken for missing (the game
// would begin from nothing and keep that over it).
void save_out_of_reach(const fs::path& root) {
    const uint64_t uid[2] = {1, 2};
    fs::path data = root / "data";
    write(data / "save" / "GameData.bin", "progress");
    write(data / "save.work", "in the way");
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && read_file("save:/GameData.bin") == "progress",
          "uncopied: the game reads the save itself");
    check(!write_save("lost") && hle(kCommit, {addr("save")}) == kTargetLocked && host_save(data) == "progress",
          "uncopied: a write is refused, and the save as it was");
    fs::remove(data / "save.work");
    check(write_save("progress and more") && hle(kCommit, {addr("save")}) == 0 && host_save(data) == "progress and more",
          "uncopied: once the copy can be made the game saves again");
    check(read_file("save:/GameData.bin") == "progress and more", "uncopied: and reads it back");
    // The data folder gone while the game runs (its USB drive taken out, its network share lost), and there again.
    const fs::path away = root / "away";
    (void)nx::save::take_trouble();
    fs::rename(data, away);
    check(!write_save("lost") && nx::save::take_trouble() == nx::save::Trouble::not_saved,
          "gone: the player is told at once that nothing is saved");
    check(!fs::exists(data), "gone: no new folder is made in its place");
    uint64_t opened = 0;
    check(hle(kOpen, {addr(&opened), addr("save:/GameData.bin"), 1}) == kTargetLocked, "gone: the save isn't taken for missing");
    fs::rename(away, data);
    (void)nx::player_notices().take();
    const size_t backups = kept_saves(data).size();
    check(write_save("begun without it.") && hle(kCommit, {addr("save")}) == 0 && host_save(data) == "begun without it.",
          "gone: back again, what was begun without the save is kept");
    auto old = kept_saves(data, "progress and more");
    check(old.size() == 1 && told_of("Your old save couldn't be read.", old.empty() ? "" : old[0]),
          "gone: the save there before is put aside whole, and the player told its name");
    check(write_save("begun and further") && hle(kCommit, {addr("save")}) == 0 && host_save(data) == "begun and further" &&
              kept_saves(data).size() == backups + 1 && !nx::player_notices().take(), "gone: once: the next save is one like any other");
    hle(kUnmount, {addr("save")});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && read_file("save:/GameData.bin") == "begun and further" && write_save("progress and more") && hle(kCommit, {addr("save")}) == 0,
          "gone: mounted anew, the game has the new one and saves as before");
    // The next start (the folder elsewhere: what this run has said already doesn't count): the new one, and told once more.
    const auto start_again = [&](const char* name) {
        hle(kUnmount, {addr("save")});
        fs::rename(data, root / name);
        data = root / name;
        nx::process().data = qilin::utf8_path(data);
        (void)nx::player_notices().take();
        (void)nx::save::at_startup(data, nx::save::Environment{}, {});
        return hle(kMountSave, {addr("save"), addr(uid)}) == 0;
    };
    check(start_again("data-2") && read_file("save:/GameData.bin") == "progress and more" && !old.empty() &&
              told_of("Your old save couldn't be read.", old[0]), "gone: the next start has the new save, and says where the old one is");
    check(start_again("data-3") && !nx::player_notices().take(), "gone: the start after that says nothing more");
#if defined(_WIN32)
    const auto hold = [](const fs::path& file, DWORD share) {
        return CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    const auto let_go = [](HANDLE file, int ms) {
        return std::async(std::launch::async, [file, ms] { std::this_thread::sleep_for(std::chrono::milliseconds(ms)), CloseHandle(file); });
    };
    const fs::path work = data / "save.work" / "GameData.bin";
    HANDLE file = hold(work, 0);
    check(file != INVALID_HANDLE_VALUE, "reach: the save's file held alone");
    {
        const auto end = let_go(file, 600);
        check(read_file("save:/GameData.bin") == "progress and more", "reach: a read waits until it is free");
    }
    file = hold(work, 0);
    {
        const auto end = let_go(file, 200);
        check(write_save("waited"), "reach: so does a write");
    }
    file = hold(work, 0);
    (void)nx::save::take_trouble();
    check(!write_save("lost") && nx::save::take_trouble() == nx::save::Trouble::not_saved, "reach: held for good, the player is told");
    CloseHandle(file);
    write(root / "scanned" / "ObjectData" / "Scanned.szs", "whole");
    set_aoc({{kAocBase + 9, root / "scanned"}});
    std::array<uint8_t, 0x1000> cache{};
    check(hle(kMount, {addr("scan"), 9, addr(cache.data()), cache.size()}) == 0, "reach: the game's files mounted");
    file = hold(root / "scanned" / "ObjectData" / "Scanned.szs", 0);
    {
        const auto end = let_go(file, 200);
        uint32_t type = 9;
        check(exists("scan:/ObjectData/Scanned.szs", &type) && type == 1 && read_file("scan:/ObjectData/Scanned.szs") == "whole",
              "reach: a file of the game's held for a moment isn't missing");
    }
    hle(kUnmount, {addr("scan")});
    // Bytes that can't be read (locked here; a bad sector does the same).
    file = hold(work, FILE_SHARE_READ | FILE_SHARE_WRITE);
    OVERLAPPED at{};
    check(LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &at) != 0, "unread: its bytes locked");
    read_file("save:/GameData.bin");
    UnlockFileEx(file, 0, 1, 0, &at);
    CloseHandle(file);
    // (A disk with no room for the new save: the old one hasn't moved.)
    (void)nx::player_notices().take();
    nx::save::detail::room_for_test = 3;
    const bool full = write_save("from nothing, now") && read_file("save:/GameData.bin").starts_with("from nothing, now") &&
                      hle(kCommit, {addr("save")}) == kTargetLocked;
    nx::save::detail::room_for_test = -1;
    check(full && host_save(data) == "progress and more" && kept_saves(data, "progress and more").size() == 1,
          "unread: a new save that can't be kept leaves the old one in its place");
    check(hle(kCommit, {addr("save")}) == 0 && host_save(data).starts_with("from nothing, now"), "unread: what the game begins from nothing is kept");
    old = kept_saves(data, "progress and more");
    check(old.size() == 2 && told_of("Your old save couldn't be read.", old.empty() ? "" : old[0]), "unread: and so is the old one, which the player is told");
    // The save in its place can't be read, copied or moved: the new one beside it.
    hle(kUnmount, {addr("save")});
    write(data / "save" / "GameData.bin", "out of reach");
    const auto lock = [&] {
        file = hold(data / "save" / "GameData.bin", FILE_SHARE_READ | FILE_SHARE_WRITE);
        at = {};
        return file != INVALID_HANDLE_VALUE && LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &at);
    };
    check(lock() && hle(kMountSave, {addr("save"), addr(uid)}) == 0, "stuck: mounted");
    read_file("save:/GameData.bin");
    check(write_save("beside it, 1") && hle(kCommit, {addr("save")}) == 0, "stuck: the game saves all the same");
    auto fresh = kept_saves(data, "beside it, 1");
    check(fresh.size() == 1 && fresh[0].ends_with("--new") && told_of("Your old save can't be read or moved.", fresh.empty() ? "" : fresh[0]),
          "stuck: in a folder of its own, and the player is told its name");
    check(write_save("beside it, 2") && hle(kCommit, {addr("save")}) == 0 && kept_saves(data, "beside it, 1").empty() &&
              (fresh = kept_saves(data, "beside it, 2")).size() == 1, "stuck: the next save takes its place there");
    hle(kUnmount, {addr("save")});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && read_file("save:/GameData.bin") == "beside it, 2", "stuck: and is what the game reads");
    // The next start, the old one as it was; then one that can move it.
    UnlockFileEx(file, 0, 1, 0, &at), CloseHandle(file);
    hle(kUnmount, {addr("save")});
    fs::rename(data, root / "data-4");
    data = root / "data-4";
    nx::process().data = qilin::utf8_path(data);
    (void)nx::player_notices().take();
    check(lock(), "stuck: still out of reach");
    (void)nx::save::at_startup(data, nx::save::Environment{}, {});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && read_file("save:/GameData.bin") == "beside it, 2" && !fresh.empty() &&
              told_of("Your old save can't be read or moved.", fresh[0]), "stuck: the next start has the new save and says so");
    UnlockFileEx(file, 0, 1, 0, &at), CloseHandle(file);
    check(start_again("data-5") && read_file("save:/GameData.bin") == "beside it, 2" && host_save(data) == "beside it, 2", "stuck: once the old one can be moved, the new one takes its place");
    old = kept_saves(data, "out of reach");
    check(old.size() == 1 && told_of("Your old save couldn't be read.", old.empty() ? "" : old[0]) && kept_saves(data, "beside it, 2").empty(),
          "stuck: the old one is kept whole, and the player told");
#endif
    hle(kUnmount, {addr("save")});
}

void read_only_beside_writers(const fs::path& root) {
    write(root / "romfs" / "ObjectData" / "Held.szs", "held");
    nx::process().romfs = qilin::utf8_path(root / "romfs");
    // A save file, to be read with the locks held (saves() left the data folder set).
    const uint64_t uid[2] = {1, 2};
    check(hle(kMountSave, {addr("heldsave"), addr(uid)}) == 0, "held: the save mounted");
    {
        uint64_t handle = 0;
        const std::string text = "kept";
        const uint32_t option = 0;
        check(hle(kCreate, {addr("heldsave:/Held.bin"), text.size()}) == 0 &&
                  hle(kOpen, {addr(&handle), addr("heldsave:/Held.bin"), 2}) == 0 &&
                  hle(kWrite, {handle, 0, addr(text.data()), text.size(), addr(&option)}) == 0,
              "held: a save file written");
        hle(kClose, {handle});
    }
    // The player's mods, over the RomFS's files: the last by name wins, one whose name ends in .off is left out.
    const fs::path mods = qilin::native_path(nx::process().data) / "mods";
    write(root / "romfs" / "ObjectData" / "Swapped.szs", "the game's");
    write(mods / "a" / "romfs" / "ObjectData" / "Swapped.szs", packed("a's"));
    write(mods / "a" / "romfs" / "ObjectData" / "OnlyA.szs", packed("a's own"));
    write(mods / "b" / "ObjectData" / "Swapped.szs", packed("b's, no romfs folder"));
    write(mods / "b" / "NewData" / "New.szs", packed("a new folder's"));
    // Capitals as the player's system wrote them, a file that isn't packed as the game's are, an add-on content's own.
    write(root / "romfs" / "ObjectData" / "Small.szs", "the game's Small");
    write(root / "romfs" / "ObjectData" / "Loose.szs", "the game's Loose");
    write(mods / "b" / "objectdata" / "small.SZS", packed("b's small"));
    write(mods / "b" / "ObjectData" / "Loose.szs", "SARC as it is");
    write(root / "romfs" / "ObjectData" / "Half.szs", "the game's Half");
    write(mods / "b" / "ObjectData" / "Half.szs", packed("half of a download").substr(0, 24));
    write(mods / "b" / "ObjectData" / "._Small.szs", "a Mac's note");
    write(root / "romfs" / "ObjectData" / "._Base.szs", "a Mac's note");
    write(root / "addon" / "StageData" / "Course.szs", "the add-on's");
    write(mods / "d" / "atmosphere" / "contents" / "01009bf0072d5007" / "romfs" / "StageData" / "Course.szs", packed("d's course"));
    set_aoc({{kAocBase + 7, root / "addon"}});
    write(mods / "c.off" / "romfs" / "ObjectData" / "Swapped.szs", "turned off");
    check(nx::fs_hold_for_exit(1000), "held: the save's locks taken");
    auto work = std::async(std::launch::async, [] {
        std::vector<uint8_t> cache(0x1000);
        bool ok = hle("_ZN2nn2fs8MountRomEPKcPvm", {addr("heldrom"), addr(cache.data()), cache.size()}) == 0;
        ok = ok && read_file("heldrom:/ObjectData/Held.szs") == "held";
        const std::vector<std::string> names = list_dir("heldrom:/ObjectData");
        ok = ok && std::find(names.begin(), names.end(), "Held.szs") != names.end();
        ok = ok && names == std::vector<std::string>{"Base.szs", "Half.szs", "Held.szs", "Loose.szs", "OnlyA.szs", "Small.szs", "Swapped.szs"};
        ok = ok && read_file("heldrom:/ObjectData/Swapped.szs") == packed("b's, no romfs folder");
        ok = ok && read_file("heldrom:/ObjectData//OnlyA.szs") == packed("a's own");
        ok = ok && read_file("heldrom:/NewData/New.szs") == packed("a new folder's");
        ok = ok && read_file("heldrom:/ObjectData/Small.szs") == packed("b's small");
        ok = ok && read_file("heldrom:/ObjectData/Loose.szs") == "the game's Loose";
        ok = ok && read_file("heldrom:/ObjectData/Half.szs") == "the game's Half";
        ok = ok && hle(kMount, {addr("heldaoc"), 7, addr(cache.data()), cache.size()}) == 0 &&
             read_file("heldaoc:/StageData/Course.szs") == packed("d's course");
        ok = ok && list_dir("heldrom:/NewData") == std::vector<std::string>{"New.szs"};
        const std::vector<std::string> top = list_dir("heldrom:/");
        ok = ok && top == std::vector<std::string>{"NewData", "ObjectData"};
        uint64_t handle = 0;
        ok = ok && hle(kOpen, {addr(&handle), addr("heldrom:/ObjectData/Held.szs"), 1}) == 0 && (handle >> 32) != 0;
        ok = ok && hle(kFlush, {handle}) == 0;  // (nothing to flush, as before)
        uint64_t written_handle = handle;
        const char byte = 'x';
        const uint32_t option = 0;
        ok = ok && hle(kWrite, {written_handle, 0, addr(&byte), 1, addr(&option)}) == kUnsupportedOperation;
        const int64_t big = 8;
        ok = ok && hle(kSetSize, {written_handle, uint64_t(big)}) == kUnsupportedOperation;
        hle(kClose, {handle});
        int64_t size = 0;
        ok = ok && hle(kSize, {addr(&size), handle}) == kTargetNotFound;  // closed
        // A save file opened to read: opened, measured and read without the save's locks (its close is a writer's
        // call, so it stays open).
        uint64_t save_handle = 0;
        ok = ok && hle(kOpen, {addr(&save_handle), addr("heldsave:/Held.bin"), 1}) == 0 && (save_handle >> 32) == 0;
        ok = ok && hle(kSize, {addr(&size), save_handle}) == 0 && size == 4;
        std::string got(4, '\0');
        uint64_t count = 0;
        ok = ok && hle(kRead, {addr(&count), save_handle, 0, addr(got.data()), got.size()}) == 0 && count == 4 &&
             got == "kept";
        return ok;  // (an unmount is a writer's call: it waits for the locks, so it isn't made here)
    });
    if (work.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
        std::fprintf(stderr, "FAIL: held: a RomFS call or a save file's read waited for the save's locks\n");
        std::fflush(stderr);
        std::_Exit(1);  // (the thread is stuck on a lock never let go)
    }
    check(work.get(), "held: the RomFS's open, size, read, listing, flush and refused write, and a save file's open, "
                      "size and read went on");
}

// The mods at a start, each in a run of its own (they are looked through once). `late`: the settings are read only after
// the read-ahead gave up waiting for them; a mod turned off stays off, the game's and an add-on content's. Else: a mod's
// file that was cut short; the game gets its own, and the player isn't told that the game's files are damaged.
void mods_at_a_start(const fs::path& root, bool late) {
    const fs::path mods = root / "data" / "mods", pack = root / "pack";
    const std::string games = packed("the game's hat"), mod = packed("a mod's hat");
    nx::process().romfs = qilin::utf8_path(root / "romfs");
    nx::process().data = qilin::utf8_path(root / "data");
    write(root / "romfs" / "ObjectData" / "Hat.szs", games);
    write(pack / "ObjectData" / "Hat.szs", games);
    set_aoc({{kAocBase + 1, pack}});
    write(mods / "One" / "romfs" / "ObjectData" / "Hat.szs", late ? mod : mod.substr(0, 20));
    if (late) write(mods / "One" / "01009BF0072D5001" / "romfs" / "ObjectData" / "Hat.szs", mod);
    write(root / "data" / "loading-order.txt", late ? "[start]\naoc1:ObjectData/Hat.szs\nrom:ObjectData/Hat.szs\n" : "[start]\nrom:ObjectData/Hat.szs\n");
    nx::fs_read_ahead();
    if (late) std::this_thread::sleep_for(std::chrono::milliseconds(5500));
    nx::fs_choose_mods(late ? std::vector<std::string>{"One"} : std::vector<std::string>{}, {});
    std::vector<uint8_t> cache(0x1000);
    check(hle("_ZN2nn2fs8MountRomEPKcPvm", {addr("rom"), addr(cache.data()), cache.size()}) == 0, "mods: the game's files mounted");
    check(read_file("rom:/ObjectData/Hat.szs") == games, late ? "mods: one turned off stays off after a slow start" : "mods: a damaged one's file is left out");
    if (late) {
        check(hle(kMount, {addr("pack"), 1, addr(cache.data()), cache.size()}) == 0, "mods: the add-on content mounted");
        check(read_file("pack:/ObjectData/Hat.szs") == games, "mods: one turned off stays off for the add-on content");
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));  // (the read-ahead's look at the file)
        const auto said = nx::player_notices().take();
        check(!said, "mods: a damaged one isn't told as damage to the game" + (said ? ": " + said->value : std::string()));
    }
}

// The game in a deep folder, written as Windows wants it there: what the last start loaded is read and looked at all the
// same (the path was put together with a '/', which is no separator in that form: every file was missing).
void a_deep_folder(const fs::path& root) {
    const std::string whole = packed("the game's hat");
    write(root / "romfs" / "ObjectData" / "Hat.szs", whole.substr(0, 20));
    write(root / "data" / "loading-order.txt", "[start]\nrom:ObjectData/Hat.szs\n");
    fs::path romfs = root / "romfs";
#if defined(_WIN32)
    romfs = L"\\\\?\\" + fs::absolute(romfs).make_preferred().wstring();
#endif
    nx::process().romfs = qilin::utf8_path(romfs);
    nx::process().data = qilin::utf8_path(root / "data");
    nx::fs_read_ahead();
    for (int k = 0; k < 6000; ++k, std::this_thread::sleep_for(std::chrono::milliseconds(10)))
        if (nx::player_notices().take()) return;
    check(false, "deep: the file cut short was never looked at");
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--real") == 0) return real(qilin::native_path(argv[2]));
    fs::path root;
    if (const std::optional<int> answer = test::in_own_folder("toad_aoc_test", argc, argv, root)) return *answer;
    if (argc == 3 && std::strcmp(argv[1], "--mods") == 0) {
        mods_at_a_start(root, std::strcmp(argv[2], "late") == 0);
        if (!failures) std::printf("toad_aoc_test --mods %s: ok\n", argv[2]);
        std::fflush(stdout);
        std::_Exit(failures ? 1 : 0);  // (the read-ahead's thread runs to the program's end)
    }
    if (argc == 2 && std::strcmp(argv[1], "--deep") == 0) {
        a_deep_folder(root);
        if (!failures) std::printf("toad_aoc_test --deep: ok\n");
        std::fflush(stdout);
        std::_Exit(failures ? 1 : 0);
    }
    account_test();
    calendar_test();
    mode_messages_test();
    positional_reads(root / "read-test.bin");
    synthetic(root);
    saves(root);
    files_that_go(root);
    save_out_of_reach(root);
    read_only_beside_writers(root);
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("toad_aoc_test: ok\n");
    return 0;
}
