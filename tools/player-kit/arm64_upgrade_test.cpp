// The ARM64 fix must replace an old executable and ignore objects compiled
// with the previous CPU flags. Exercise the real launcher with synthetic
// children, without changing the shared launcher or using any game data.
#include "build.hpp"
#include "kit.hpp"
#include "platform.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;
using namespace qilin::launcher;

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void put(const fs::path& file, const std::string& text) {
    std::ofstream out(file, std::ios::binary);
    out << text;
    require(static_cast<bool>(out), "could not write fixture");
}
void copy_program(const fs::path& source, const fs::path& destination) {
    fs::copy_file(source, destination);
    fs::permissions(destination, fs::perms::owner_exec, fs::perm_options::add);
}
int count(const fs::path& file, const std::string& action) {
    std::ifstream in(file);
    int result = 0;
    for (std::string line; std::getline(in, line);)
        if (line == action) ++result;
    return result;
}
// A run that was stopped (a test timeout) leaves its fixture behind: those over an hour old go.
void remove_stale_fixtures() {
    std::error_code ec;
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
    for (const auto& entry : fs::directory_iterator(fs::temp_directory_path(), ec)) {
        if (!entry.path().filename().native().starts_with(fs::path("qilin-cpu-upgrade-").native())) continue;  // (any name: not every one converts)
        std::error_code entry_ec;
        if (entry.is_directory(entry_ec) && entry.last_write_time(entry_ec) < old && !entry_ec) fs::remove_all(entry.path(), entry_ec);
    }
}
struct Fixture {
    fs::path top = fs::temp_directory_path() / ("qilin-cpu-upgrade-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Fixture() {
        remove_stale_fixtures();
        require(fs::create_directory(top), "fixture directory already exists");
    }
    ~Fixture() { std::error_code ec; fs::remove_all(top, ec); }
};
}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        const fs::path stub = fs::absolute(argv[1]);
        Fixture fixture;
        const fs::path top = fixture.top;
        for (const char* folder : {"kit/lib", "kit/include", "kit/toolchain", "user"}) fs::create_directories(top / folder);
        const std::string suffix(executable_suffix());
        const fs::path launcher = top / ("Play Fixture" + suffix);
        copy_program(stub, launcher);
        copy_program(stub, top / "kit" / ("qilin" + suffix));
        copy_program(stub, top / "kit/toolchain" / ("compiler" + suffix));
        put(top / "kit/include/stub.hpp", "synthetic header");
        put(top / "kit/lib/libfixture_kit.a", "synthetic library");
        put(top / "kit/VERSION", "cpu-upgrade-test\n");
        put(top / "kit/game.txt", "game=fixturegame\ntitle=Fixture\nexe=Fixture" + suffix +
            "\nbuild=Fixture (World)\ncompiler=toolchain/compiler" + suffix + "\ncompiler_args=c++\n");
        const fs::path disc = top / "synthetic.chd";
        put(disc, "right: synthetic fixture, no game data");
        const auto flags = [&](const std::string& cpu, const std::string& link) {
            put(top / "kit/build-flags.txt", "cxxflags = -O2 -I$kit/include\nnative = " + cpu +
                "\nldflags = " + link + "\nlibs = $kit/lib/libfixture_kit.a\n");
        };
        flags("-mcpu=native", "-O2");
        const auto loaded = load_kit(launcher, top / "user");
        require(loaded.has_value(), "fixture kit failed to load");
        const Kit& kit = *loaded;
        BuildOptions options;  // normal launcher defaults, including the kit's CPU flags
        options.need_bytes = 0;
        options.jobs = 1;
        BuildProgress progress;
        std::atomic<bool> cancel{false};
        const auto build = [&] {
            const auto result = build_game(kit, disc, progress, cancel, options);
            if (!result) throw std::runtime_error(result.error());
        };
        const fs::path calls = kit.work / "tool-calls.txt";
        build();
        auto identity = build_identity(kit);
        require(identity && up_to_date(kit, *identity), "first executable is not up to date");
        require(count(calls, "compile") == 2 && count(calls, "link") == 1, "first build did not compile and link");
        build();
        require(progress.cached == 2 && count(calls, "compile") == 2, "unchanged build did not reuse its cache");

        // A CPU-target change must not run the old executable or take objects
        // from its cache, even with the same compiler, source and kit version.
        flags("-mcpu=generic", "-O2");
        identity = build_identity(kit);
        require(identity && !up_to_date(kit, *identity), "CPU target change left the old executable up to date");
        build();
        require(progress.cached == 0 && count(calls, "compile") == 4, "CPU target change reused unsafe cached objects");
        require(up_to_date(kit, *identity), "rebuilt executable was not recorded");

        // A link-only correction must replace the executable too, while safe
        // generic objects remain reusable. Zig builds C++ libraries here.
        flags("-mcpu=generic", "-O2 -mcpu=generic");
        identity = build_identity(kit);
        require(identity && !up_to_date(kit, *identity), "link target change left the old executable up to date");
        const int links = count(calls, "link");
        build();
        require(count(calls, "link") == links + 1, "link target change did not relink");
        require(progress.cached == 2 && count(calls, "compile") == 4, "link-only change discarded safe objects");
        require(up_to_date(kit, *identity), "relinked executable was not recorded");
        const auto log = read_file(kit.build_log());
        require(log && log->find("-mcpu=generic") != std::string::npos, "generic link target was not passed to the compiler");
        std::puts("ARM64 upgrade: CPU changes rebuild, link changes relink, unsafe cached objects are not reused");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ARM64 upgrade test: %s\n", error.what());
        return 1;
    }
    return 0;
}
