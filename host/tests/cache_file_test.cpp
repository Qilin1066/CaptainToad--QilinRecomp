#include "qilin/host/cache_file.hpp"
#include "qilin/rt/file.hpp"

#include <cstdio>
#include <fstream>
#include <string>
#include <chrono>
#include <iterator>
#include <thread>
#ifdef _WIN32
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); ++failures; }
}
std::string read(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void linked_write(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    const auto fixtures = root / "links";
#if defined(_WIN32)
    fs::create_directories(fixtures);
    const auto original = fixtures / "settings";
    std::ofstream(original) << "before";
    const auto link_target = original.filename();
#else
    const auto leaf = fixtures / "target" / "leaf";
    fs::create_directories(leaf);
    const auto original = fixtures / "target" / "settings";
    const auto sibling = fixtures / "settings";
    std::ofstream(original) << "before";
    std::ofstream(sibling) << "unrelated";
    fs::create_directory_symlink(leaf, fixtures / "shortcut");
    const auto link_target = fs::path("shortcut") / ".." / "settings";
#endif
    std::error_code ec;
    const auto link = fixtures / "linked";
    fs::create_symlink(link_target, link, ec);
    if (ec) {
        std::printf("symlink checks skipped: %s\n", ec.message().c_str());
        return;
    }
    check(!qilin::rt::write_new_file_atomically(link, "would follow the link", &ec) &&
              ec == std::errc::file_exists && fs::is_symlink(link) && read(original) == "before",
          "publishing a new file preserves a symbolic link at the destination");
    check(qilin::rt::write_file_atomically(link, "after", &ec) && !ec && fs::is_symlink(link) && read(original) == "after",
          "atomic write preserves the file link and updates its target");
#if !defined(_WIN32)
    check(read(sibling) == "unrelated", "atomic write resolves parent components after directory links");
#endif

    const auto loop = fixtures / "loop";
    fs::create_symlink(loop.filename(), loop, ec);
    check(!ec, "create a cyclic file link");
    if (!ec)
        check(!qilin::rt::write_file_atomically(loop, "would overwrite the link", &ec) &&
                  ec == std::errc::too_many_symbolic_link_levels && fs::is_symlink(loop),
              "a symbolic link cycle is reported without replacing the link");
}
}

int main() {
    namespace fs = std::filesystem;
    namespace cache = qilin::host::cache_file;
    // Named by the process too: the clock alone (100 ns steps on Windows, one clock for every process)
    // gave two copies started together, as parallel CTest runs do, the same folder.
#ifdef _WIN32
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const auto root = fs::temp_directory_path() / ("qilin-cache-file-" + std::to_string(pid) + "-" +
                                                   std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    if (!fs::create_directory(root, ec)) return 1;
    const auto path = root / fs::path(u8"cache-\u00e9-\u4fdd\u5b58.bin"), blocked = root / "blocked";
    check(cache::write(path, "old") && cache::write(path, "new") && read(path) == "new", "replace a cache completely");
    check(cache::append(path, "tail") && read(path) == "newtail", "append a whole key batch");
    const std::string_view parts[] = {"new", {}, "tail"};
    check(cache::write_parts(path, parts) && read(path) == "newtail", "segmented cache write preserves exact bytes");
    const std::string_view other[] = {"new", "tail"};
    check(cache::write_parts(path, other, false) && read(path) == "newtail", "a write that isn't forced to the disk is whole");
    std::string bytes = "previous";
    check(!qilin::rt::read_file(path, bytes, 6) && bytes == "previous", "a size limit rejects a partial file without replacing bytes");
    check(qilin::rt::read_file(path, bytes, 7) && bytes == "newtail", "a file exactly at the size limit is read in full");
    check(!qilin::rt::read_file(path, bytes, 0) && bytes == "newtail", "a zero-size limit rejects nonempty files");
    const auto empty = root / "empty";
    check(cache::write(empty, {}) && qilin::rt::read_file(empty, bytes, 0) && bytes.empty(),
          "a zero-size limit accepts an empty file");
    fs::remove(empty, ec);
    check(fs::create_directory(blocked), "create blocked destination");
    check(!qilin::rt::write_file_atomically(blocked, "bad", &ec) && ec == std::errc::is_a_directory &&
              fs::is_directory(blocked),
          "atomic writes report a directory destination without replacing it");
    check(!cache::write(blocked, "bad") && !cache::append(blocked, "bad") && fs::is_directory(blocked),
          "failed writes preserve their destination");
    check(!qilin::rt::read_file(blocked, bytes) && bytes.empty(), "reading a directory preserves the previous bytes");
    check(!cache::write(root / "missing" / "cache", "bad") && read(path) == "newtail", "missing parent does not alter another cache");
#ifndef _WIN32
    const auto pipe = root / "named-pipe";
    check(mkfifo(pipe.c_str(), 0600) == 0, "create a nonregular destination");
    check(!cache::write(pipe, "bad") && !cache::append(pipe, "bad") &&
              fs::symlink_status(pipe).type() == fs::file_type::fifo,
          "cache updates preserve a named pipe in place of a cache file");
    check(!qilin::rt::read_file(pipe, bytes), "reading a nonregular file fails without waiting for its writer");
    fs::remove(pipe, ec);
#endif
    check(fs::remove(blocked), "remove blocked destination");
    check(cache::append(blocked, "retry") && read(blocked) == "retry", "failed destinations can be retried");
    const std::string first(10000, 'a'), second(10000, 'b');
    bool first_ok = false, second_ok = false;
    std::thread a([&] { first_ok = cache::write(path, first); });
    std::thread b([&] { second_ok = cache::write(path, second); });
    a.join(); b.join();
    const auto result = read(path);
    check(first_ok && second_ok && (result == first || result == second), "concurrent replacements use separate temporaries");
    const auto created = root / "created";
    std::error_code first_error, second_error;
    std::thread first_writer([&] { first_ok = qilin::rt::write_new_file_atomically(created, first, &first_error); });
    std::thread second_writer([&] { second_ok = qilin::rt::write_new_file_atomically(created, second, &second_error); });
    first_writer.join();
    second_writer.join();
    check(first_ok != second_ok && (first_ok ? second_error : first_error) == std::errc::file_exists &&
              read(created) == (first_ok ? first : second),
          "one of two concurrent publications creates a complete file while the other preserves it");
    {
        // The older versions' temporaries: gone with the next write once a day old and their program ended,
        // and nothing else. (4000000 and more: no program's number.)
#ifdef _WIN32
        const std::string own = std::to_string(_getpid());
#else
        const std::string own = std::to_string(getpid());
#endif
        const auto leave = [&](const std::string& name, int hours) {
            std::ofstream(root / name) << "left";
            fs::last_write_time(root / name, fs::file_time_type::clock::now() - std::chrono::hours(hours));
            return root / name;
        };
        const auto gone = leave("pipelines.bin.tmp.400000004.0", 25), gone_keys = leave("pipelines.keys.tmp.400000004.12", 25);
        const std::filesystem::path stay[] = {
            leave("pipelines.bin.tmp.400000004.1", 23), leave("pipelines.bin.tmp." + own + ".0", 25), leave("pipelines.bin", 999),
            leave("pipelines.keys", 999), leave("pipelines.bin.tmp.400000004", 25),
            leave("pipelines.bin.tmp.a.0", 25), leave("pipelines.bin.tmp.400000004.0.bin", 25), leave("save.gci.tmp.400000004.0", 25),
            leave("pipelines.bin.tmp.4000000040.0", 25)};
        check(cache::write(path, "beside") && !fs::exists(gone) && !fs::exists(gone_keys), "an older version's temporaries are removed");
        for (const auto& file : stay) check(fs::exists(file) && fs::remove(file), "a young one, a running program's and other files stay");
    }
    for (const auto& entry : fs::directory_iterator(root))
        check(entry.path().filename().native().find(fs::path(".tmp.").native()) == fs::path::string_type::npos, "no temporary files remain");
    // Those a program left by ending while it wrote: gone with the next write once old, and nothing else.
    const auto left = [&](const char* name, int hours) {
        std::ofstream(root / name) << "left";
        fs::last_write_time(root / name, fs::file_time_type::clock::now() - std::chrono::hours(hours));
    };
    const auto active_temp = ".qilin.tmp.cache." + std::to_string(pid) + ".9999";
    left(".qilin.tmp.cache.400000004.0", 2), left(".qilin.tmp.cache.400000004.1", 0);
    left(active_temp.c_str(), 2);
    const char* const others[] = {".qilin.tmp.cache.123", ".qilin.tmp.cache.123.1.bin", ".qilin.tmp.cache.a.1", "save.gci"};
    for (const char* name : others) left(name, 2);
    check(cache::write(path, "again"), "write beside what another program left");
    check(!fs::exists(root / ".qilin.tmp.cache.400000004.0"), "an old temporary from an exited process is removed");
    check(fs::exists(root / ".qilin.tmp.cache.400000004.1"), "a young temporary stays");
    check(fs::exists(root / active_temp), "a running process keeps its temporary even when the last write is old");
    for (const char* name : others) check(fs::exists(root / name) && fs::remove(root / name), "a file of another name stays, however old");
    fs::remove(root / ".qilin.tmp.cache.400000004.1", ec);
    fs::remove(root / active_temp, ec);
    linked_write(root);
    fs::remove_all(root / "links", ec);
    fs::remove(path, ec);
    fs::remove(blocked, ec);
    fs::remove(created, ec);
    fs::remove(root, ec);
    return failures ? 1 : 0;
}
