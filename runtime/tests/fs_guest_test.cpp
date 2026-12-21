// nn::fs's pure parts (runtime/src/fs_guest.hpp): what a guest path component may name, and what a write may cover.
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string_view>

#include "fs_guest.hpp"
#include <nx/guest_buffer.hpp>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

bool refused(std::string_view part) { return !nx::fs_guest::component(part).has_value(); }

}  // namespace

int main() {
    using nx::fs_guest::component;
    using nx::fs_guest::read_fits;
    using nx::fs_guest::write_fits;
    namespace stdfs = std::filesystem;

    // Plain names: themselves, one element, under the folder they are added to.
    const auto save = component("GameData.bin");
    check(save && *save == stdfs::path("GameData.bin"), "a file name is itself");
    const auto japanese = component("\xE3\x82\xBB\xE3\x83\xBC\xE3\x83\x96");  // UTF-8
    check(japanese && !japanese->has_parent_path() && !japanese->has_root_path(), "a UTF-8 name is one name");
    check(component("a.b.c").has_value() && component("...").has_value(), "dots inside a name are a name");

    // Nothing that leaves the mount's folder or isn't a name. ("..\\..\\x" and "C:x" climbed out on Windows.)
    check(refused("") && refused(".") && refused(".."), "empty, . and .. are not names");
    check(refused("..\\..\\outside.txt") && refused("a\\b"), "a backslash is refused (a separator on Windows)");
    check(refused("C:") && refused("C:outside.txt") && refused("file:stream"), "a colon is refused (a drive, a stream)");
    const stdfs::path root = stdfs::path("data") / "save.work";
    for (std::string_view bad : {"..\\..\\outside.txt", "C:outside.txt", ".."}) {
        stdfs::path out = root;
        if (const auto name = component(bad)) out /= *name;
        check(out == root, "a refused component leaves the path in the mount");
    }

    // Not UTF-8 (Shift-JIS): no exception, whatever the platform makes of it (Windows: refused).
    bool threw = false;
    std::optional<stdfs::path> sjis;
    try {
        sjis = component("\x83\x5A\x81\x5B\x83\x75");
    } catch (...) {
        threw = true;
    }
    check(!threw, "a name that isn't UTF-8 doesn't throw");
    check(!sjis || (!sjis->has_parent_path() && !sjis->has_root_path()), "and is one name if taken");

    // Writes: inside the file, or past its end with AllowAppend; never a negative offset or an end past 2^63.
    int64_t end = -1;
    check(write_fits(0, 16, 16, false, end) && end == 16, "a write inside the file");
    check(!write_fits(8, 16, 16, false, end), "past the end without AllowAppend");
    check(read_fits(0, 16) && read_fits(16, 16) && read_fits(0, 0), "a read inside the file, or at its end");
    check(!read_fits(17, 16) && !read_fits(-1, 16) && !read_fits(INT64_MIN, 0), "a read past the end or before the start is out of range");
    check(write_fits(8, 16, 16, true, end) && end == 24, "past the end with AllowAppend");
    check(!write_fits(-16, 32, 64, true, end), "a negative offset is out of range (it wrapped to a small end)");
    check(!write_fits(INT64_MAX - 4, 8, 0, true, end), "an end past 2^63 is out of range");
    check(write_fits(int64_t(3) << 31, 4, int64_t(4) << 31, false, end) && end == (int64_t(3) << 31) + 4,
          "an offset past 4 GiB is kept whole");

    check(refused(std::string_view("part\0other", 10)), "a name with an embedded NUL is refused");
    check(!write_fits(0, 1, -1, true, end), "an unknown file size does not allow an append");
    check(nx::guest_buffer_fits(0, 0) && nx::guest_buffer_fits(0x1000, 0x80), "empty and representable buffer ranges are accepted");
    check(!nx::guest_buffer_fits(0, 1) && !nx::guest_buffer_fits(UINTPTR_MAX - 5, 8),
          "nonempty buffers require a representable address range");
    using nx::fs_guest::utf8_prefix;
    const std::string_view name = "a\xE3\x82\xBB";
    check(utf8_prefix(name, 0) == 0 && utf8_prefix(name, 2) == 1 &&
              utf8_prefix(name, 3) == 1 && utf8_prefix(name, 4) == 4,
          "directory names are shortened only at complete UTF-8 characters");

    if (failures) return 1;
    std::puts("fs_guest_test: all passed");
    return 0;
}
