// Add-on content and the save data as the game asks for them (docs/dlc.md): al::FileLoader::listupAocCountent counts and lists the
// installed indexes (nn::aoc), mountAOCFileDevice(1) mounts index 1 as "aoc_v1" (nn::fs::MountAddOnContent),
// and Application::init checks for ObjectData/RisingDangerStep.szs there (the content version it accepts); the save
// is mounted as "save", GameData.bin written, closed and committed (nn::fs::CommitSaveData). Run on
// made-up layouts; `toad_aoc_test --real <folder>` runs the same calls on extracted add-on content (<folder>/<title
// id>/...) and prints what it found, file names only.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <nx/runtime.h>

#include <qilin/path.hpp>

#include "process.hpp"

namespace fs = std::filesystem;

namespace nx {
bool fs_wait_idle(int ms);  // hle_fs.cpp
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
constexpr uint32_t kMountNameAlreadyExists = 2 | (60 << 9);
constexpr uint32_t kTargetNotFound = 2 | (1002 << 9);
constexpr uint32_t kUnsupportedOperation = 2 | (6300 << 9);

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

const char* const kCount = "_ZN2nn3aoc17CountAddOnContentEv";
const char* const kList = "_ZN2nn3aoc16ListAddOnContentEPiii";
const char* const kCacheSize = "_ZN2nn2fs31QueryMountAddOnContentCacheSizeEPmi";
const char* const kMount = "_ZN2nn2fs17MountAddOnContentEPKciPvm";
const char* const kUnmount = "_ZN2nn2fs7UnmountEPKc";
const char* const kEntryType = "_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc";
const char* const kOpen = "_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci";
const char* const kRead = "_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm";
const char* const kSize = "_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE";
const char* const kClose = "_ZN2nn2fs9CloseFileENS0_10FileHandleE";
const char* const kOpenDir = "_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci";
const char* const kReadDir = "_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl";
const char* const kCloseDir = "_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE";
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

void synthetic(const fs::path& root) {
    const fs::path shrine = root / "aoc" / "01009BF0072D5001", special = root / "aoc" / "01009BF0072D5002";
    write(shrine / "ObjectData" / "RisingDangerStep.szs", "step");
    write(shrine / "StageData" / "RisingDangerStage.szs", "stage");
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
    check(list_dir("aoc_v1:/") == std::vector<std::string>{"ObjectData", "StageData"} ||
              list_dir("aoc_v1:/") == std::vector<std::string>{"StageData", "ObjectData"},
          "aoc_v1: its root folder");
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
    hle(kUnmount, {addr("aoc_v1")});
    hle(kUnmount, {addr("aoc_v2")});
    check(uint32_t(hle(kEntryType, {addr(&type), addr("aoc_v1:/StageData")})) == kPathNotFound, "unmount: aoc_v1 gone");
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
}

// The game's save (al::SaveDataSequence*): EnsureSaveData, MountSaveData("save"), then GameData.bin written in
// place, closed and committed. Only a commit reaches <data>/save; what wasn't committed is gone at the next mount.
std::string host_save(const fs::path& data) {
    std::ifstream f(data / "save" / "GameData.bin", std::ios::binary);
    return f ? std::string(std::istreambuf_iterator<char>(f), {}) : "(none)";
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
    check(hle(kEnsureSave, {addr(uid)}) == 0, "save: EnsureSaveData");
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0, "save: MountSaveData");
    check(uint32_t(hle(kMountSave, {addr("save"), addr(uid)})) == kMountNameAlreadyExists, "save: mounted twice");
    check(!exists("save:/GameData.bin"), "save: none at first");

    check(write_save("first"), "save: GameData.bin written");
    check(read_file("save:/GameData.bin") == "first", "save: the game reads back what it wrote");
    check(host_save(data) == "(none)", "save: nothing committed before the commit");
    check(hle(kCommit, {addr("save")}) == 0, "save: CommitSaveData");
    check(host_save(data) == "first", "save: committed");
    check(uint32_t(hle(kCommit, {addr("rom")})) == kTargetNotFound, "save: commit on a name not mounted");

    // Written, not committed, unmounted: the next mount has the committed save.
    check(write_save("second"), "save: written again");
    hle(kUnmount, {addr("save")});
    check(host_save(data) == "first", "save: unmounted without a commit, the save as committed");
    check(!fs::exists(data / "save.work"), "save: the working copy gone with the mount");
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0, "save: mounted again");
    check(read_file("save:/GameData.bin") == "first", "save: the uncommitted write is gone");

    // Written and committed: kept across a remount.
    check(write_save("third!") && hle(kCommit, {addr("save")}) == 0, "save: written and committed");
    hle(kUnmount, {addr("save")});
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0 && read_file("save:/GameData.bin") == "third!",
          "save: the commit kept");
    hle(kUnmount, {addr("save")});
    check(host_save(data) == "third!", "save: on disk");

    // A write with the flush option, FlushFile and SetFileSize answer success when the disk takes them; a negative
    // size is out of range (not a huge file); and nothing is left mid-call for the window's close to wait on.
    check(hle(kMountSave, {addr("save"), addr(uid)}) == 0, "save: mounted for the flushes");
    uint64_t handle = 0;
    check(hle(kOpen, {addr(&handle), addr("save:/GameData.bin"), 2 | 4}) == 0, "flush: opened for writing");
    const uint32_t flush = 1;
    const std::string text = "flushed";
    check(hle(kWrite, {handle, 0, addr(text.data()), text.size(), addr(&flush)}) == 0, "flush: a write with the flush option");
    check(hle(kFlush, {handle}) == 0, "flush: FlushFile");
    check(uint32_t(hle(kSetSize, {handle, uint64_t(-1)})) == kOutOfRange, "flush: SetFileSize(-1) is out of range");
    check(hle(kSetSize, {handle, 4}) == 0, "flush: SetFileSize(4)");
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

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--real") == 0) return real(qilin::native_path(argv[2]));
    std::error_code ec;
    const fs::path root = fs::temp_directory_path() / ("toad_aoc_test_" + std::to_string(std::random_device{}()));
    fs::remove_all(root, ec);
    synthetic(root);
    saves(root);
    fs::remove_all(root, ec);
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("toad_aoc_test: ok\n");
    return 0;
}
