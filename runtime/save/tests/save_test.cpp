// The save import (import.hpp) on made-up emulator folders: each emulator on each system's layout, a moved NAND
// folder, Ryujinx's save index (and without it), the save file check, the import with its backup, the staged
// import, and the first start's question. `toad_save_test --local` searches this machine's real emulator folders
// and prints only where saves are and their files' names.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <qilin/path.hpp>

#include "../src/save_tree.hpp"
#include "nx/save/commit.hpp"
#include "nx/save/import.hpp"

namespace fs = std::filesystem;
using namespace nx::save;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        failures++;
    }
}

using Bytes = std::vector<uint8_t>;

void put32(Bytes& b, size_t at, uint32_t v) {
    for (int k = 0; k < 4; k++) b[at + size_t(k)] = uint8_t(v >> (8 * k));
}
void put64(Bytes& b, size_t at, uint64_t v) {
    put32(b, at, uint32_t(v));
    put32(b, at + 4, uint32_t(v >> 32));
}

// GameData.bin as the game writes it: CRC-32 of [4, size), version, size, then the data; the file 32 KiB.
Bytes game_data(uint8_t fill, uint32_t version = 7, uint32_t size = 0x6000) {
    Bytes b(std::max<size_t>(kMaxSaveSize, size), 0);
    for (size_t k = 12; k < size; k++) b[k] = uint8_t(fill + k);
    put32(b, 4, version);
    put32(b, 8, size);
    put32(b, 0, crc32(b.data() + 4, size - 4));
    return b;
}

void write(const fs::path& p, const Bytes& b) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
}
void write_text(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}
Bytes read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

// When a file was last written: `minutes` ago.
void age(const fs::path& p, int minutes) { fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::minutes(minutes)); }

// Ryujinx's save index: (program id, save id) for account saves.
Bytes imkvdb(const std::vector<std::pair<uint64_t, uint64_t>>& saves) {
    Bytes b(12, 0);
    std::memcpy(b.data(), "IMKV", 4);
    put32(b, 8, uint32_t(saves.size()));
    for (const auto& [program, save] : saves) {
        Bytes e(12 + 0x40 + 0x40, 0);
        std::memcpy(e.data(), "IMEN", 4);
        put32(e, 4, 0x40);
        put32(e, 8, 0x40);
        put64(e, 12, program);
        put64(e, 12 + 8, 0x1122334455667788ull);  // user id
        put64(e, 12 + 0x10, 0x99AABBCCDDEEFF00ull);
        e[12 + 0x20] = 1;  // account save
        put64(e, 12 + 0x40, save);
        b.insert(b.end(), e.begin(), e.end());
    }
    return b;
}

const char* const kUser = "8C1866163EE467269A9EBC747A23C5E0";
const char* const kOther = "0100152000022000";

fs::path yuzu_save(const fs::path& nand, const std::string& title = "01009BF0072D4000") {
    return nand / "user" / "save" / "0000000000000000" / kUser / title;
}

bool has(const std::vector<Found>& found, const std::string& emulator, const fs::path& folder) {
    for (const Found& f : found)
        if (f.emulator == emulator && f.folder == qilin::normal_path(folder)) return true;
    return false;
}

void test_check() {
    Found label;
    label.emulator = "Yuzu";
    label.user = "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88";
    check(label.label().find(label.user) != std::string::npos, "label: preserve a non-ASCII user name");
    check(crc32("123456789", 9) == 0xCBF43926u, "crc32: the check value");
    const fs::path dir = fs::temp_directory_path() / ("toad_save_check_" + std::to_string(std::random_device{}()));
    write(dir / "good.bin", game_data(1));
    check(valid_save_file(dir / "good.bin"), "check: a good save");
    const auto info = inspect_save_file(dir / "good.bin");
    check(info && info->version == 7 && info->data_size == 0x6000 && info->stored_size == kMaxSaveSize,
          "check: report validated save metadata without treating padding as save data");
    Bytes bad = game_data(1);
    bad[100] ^= 0x40;
    write(dir / "bad.bin", bad);
    const auto bad_check = check_save_file(dir / "bad.bin");
    check(!bad_check.ok() && bad_check.issue == SaveIssue::checksum && bad_check.header &&
              bad_check.header->version == 7, "check: a changed byte preserves the parsed header");
    // As the game writes it: 0x8000 bytes behind the 12 of the header, all of them declared, its own version 2 there.
    const Bytes real = game_data(1, 2, 0x800C);
    write(dir / "real.bin", real);
    check(real.size() == 0x800C && valid_save_file(dir / "real.bin"), "check: a save as long as the game writes it");
    Bytes long_size = game_data(1);
    put32(long_size, 8, 0x9000);
    write(dir / "long.bin", long_size);
    check(check_save_file(dir / "long.bin").issue == SaveIssue::truncated, "check: size beyond the file");
    // A file longer than the game's 32 KiB buffer that declares all of it: not this game's save.
    Bytes beyond_buffer(kMaxSaveSize * 2, 0);
    put32(beyond_buffer, 4, 7);
    put32(beyond_buffer, 8, uint32_t(beyond_buffer.size()));
    put32(beyond_buffer, 0, crc32(beyond_buffer.data() + 4, beyond_buffer.size() - 4));
    write(dir / "beyond_buffer.bin", beyond_buffer);
    check(check_save_file(dir / "beyond_buffer.bin").issue == SaveIssue::too_large, "check: size beyond the game's buffer");
    put32(long_size, 8, 11);
    write(dir / "invalid-size.bin", long_size);
    check(check_save_file(dir / "invalid-size.bin").issue == SaveIssue::invalid_size, "check: size smaller than header");
    write(dir / "short.bin", Bytes(8, 0));
    check(check_save_file(dir / "short.bin").issue == SaveIssue::short_header, "check: shorter than the header");
    Bytes oversized = game_data(1);
    oversized.resize((1u << 20) + 1);
    write(dir / "oversized.bin", oversized);
    const auto too_large = check_save_file(dir / "oversized.bin");
    check(too_large.issue == SaveIssue::too_large && too_large.stored_size == oversized.size() && !too_large.header,
          "check: refuse a valid prefix in an oversized file");
    check(check_save_file(dir).issue == SaveIssue::not_file, "check: refuse a directory");
    check(check_save_file(dir / "none.bin").issue == SaveIssue::missing, "check: no file");
    using Comparison = SaveComparison::Result;
    check(compare_save_files(dir / "good.bin", dir / "good.bin").result == Comparison::same_file_bytes,
          "compare: identical files");
    Bytes padded = game_data(1);
    padded.resize(padded.size() + 128, 0xaa);
    write(dir / "padded.bin", padded);
    check(compare_save_files(dir / "good.bin", dir / "padded.bin").result == Comparison::same_data,
          "compare: padding length and bytes can differ while the save data matches");
    write(dir / "other.bin", game_data(2));
    const auto changed = compare_save_files(dir / "good.bin", dir / "other.bin");
    check(changed.result == Comparison::different_data && changed.first_difference == 12,
          "compare: the first changed save byte excludes the checksum word");
    check(compare_save_files(dir / "bad.bin", dir / "good.bin").result == Comparison::bad_left &&
              compare_save_files(dir / "good.bin", dir / "bad.bin").result == Comparison::bad_right,
          "compare: validates both files and identifies an unreadable or damaged side");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

void test_configs(const fs::path& root) {
    Environment env;
    env.system = Environment::System::windows;
    env.appdata = root / "config";
    const fs::path ini = env.appdata / "yuzu" / "config" / "qt-config.ini";
    const fs::path moved = root / "nondefault" / u8"保管";
    const auto path = moved.generic_u8string();
    const std::string setting = "nand_directory=\"" + std::string(path.begin(), path.end()) + "\"";
    const fs::path expected = yuzu_save(moved);
    write(expected / kSaveFile, game_data(1));
    write_text(ini, "\xEF\xBB\xBF" + setting);
    check(has(find_emulator_saves(env), "Yuzu", expected), "config: a BOM and final line without a newline");
#if defined(_WIN32)
    {
        const HANDLE held = CreateFileW(ini.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(held != INVALID_HANDLE_VALUE, "config: hold the file");
        std::thread letting_go([held] { Sleep(150), CloseHandle(held); });
        check(has(find_emulator_saves(env), "Yuzu", expected), "config: held for a moment by the emulator, the saves are found");
        letting_go.join();
    }
#endif

    write_text(ini, "nand_directory=" + std::string(100000, 'a') + "\n" + setting + "\r\n");
    check(has(find_emulator_saves(env), "Yuzu", expected), "config: skip an oversized line and read the next setting");

    write_text(ini, setting.substr(0, setting.size() - 1) + std::string(1, '\0') + "suffix\"");
    check(find_emulator_saves(env).empty(), "config: an embedded NUL cannot truncate the configured path");
    const auto relative = moved.lexically_relative(ini.parent_path()).generic_u8string();
    const std::string relative_utf8(relative.begin(), relative.end());
    write_text(ini, "nand_directory=missing/nand\n"
                    "nand_directory=\"unterminated\n"
                    "  Nand_Directory \t= \t\"" + relative_utf8 + "\" \t\n");
    // (No ".." is followed below \\?\, and no emulator's own folder is named so.)
    check(root.native().front() == '\\' || has(find_emulator_saves(env), "Yuzu", expected),
          "config: ignore missing and malformed paths, then resolve the relative setting beside the file");
#if defined(_WIN32)
    write_text(ini, "nand_directory=\xC3\x28\n");
    const auto fallback = yuzu_save(env.appdata / "yuzu" / "nand");
    write(fallback / kSaveFile, game_data(2));
    check(has(find_emulator_saves(env), "Yuzu", fallback), "config: an invalid UTF-8 path keeps default discovery working");
#endif
}

void test_index_lookup(const fs::path& root) {
    Environment env;
    env.system = Environment::System::windows;
    env.appdata = root;
    const fs::path ryu = root / "Ryujinx" / "bis";
    const fs::path indexed = ryu / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc";
    const fs::path slots = ryu / "user" / "save";
    const fs::path known = slots / "00000000000000AF" / "0";
    std::vector<std::pair<uint64_t, uint64_t>> ids;
    for (uint64_t i = 32768; i > 0; --i) ids.emplace_back(kTitleId, 0x100000 + i);
    ids.emplace_back(kTitleId, 0xaf);
    ids.emplace_back(kTitleId, 0xaf);
    write(indexed, imkvdb(ids));
    for (unsigned i = 1; i <= 160; ++i) {
        char name[17];
        std::snprintf(name, sizeof name, "%016x", i);
        fs::create_directories(slots / name);
    }
    write(known / kSaveFile, game_data(1));
    write(slots / "00000000000000A!" / "0" / kSaveFile, game_data(1));
    write(slots / "AF" / "0" / kSaveFile, game_data(1));
    const auto found = find_emulator_saves(env);
    check(found.size() == 1 && has(found, "Ryujinx", known),
          "index: only exact hexadecimal slot IDs match a large unsorted save index");
    const fs::path working = known.parent_path() / "1";
    write(working / kSaveFile, game_data(2));
    check(has(find_emulator_saves(env), "Ryujinx", known), "index: prefer a healthy committed slot");
    write(known / kSaveFile, Bytes(8, 0));
    check(has(find_emulator_saves(env), "Ryujinx", working), "index: fall back to a healthy working slot");
    write(working / kSaveFile, Bytes(8, 0));
    const auto damaged = find_emulator_saves(env);
    check(damaged.size() == 1 && has(damaged, "Ryujinx", known) && !damaged.front().valid,
          "index: keep a damaged confirmed save visible when both slots are damaged");
    write(known / kSaveFile, game_data(3));
    write(indexed, imkvdb({}));
    check(find_emulator_saves(env).empty(), "index: no candidate is reported when an index names no saves");
}

void test_windows(const fs::path& root) {
    Environment env;
    env.system = Environment::System::windows;
    env.appdata = root / "AppData" / "Roaming";
    env.home = root / "User";
    const fs::path& a = env.appdata;

    const fs::path citron = yuzu_save(a / "citron" / "nand");
    write(citron / kSaveFile, game_data(1));
    age(citron / kSaveFile, 10);
    write(yuzu_save(a / "citron" / "nand", kOther) / kSaveFile, game_data(9));  // another game's
    const fs::path eden = yuzu_save(a / "eden" / "nand", "01009bf0072d4000");    // lower case
    write(eden / kSaveFile, game_data(2));
    age(eden / kSaveFile, 5);
    fs::create_directories(yuzu_save(a / "suyu" / "nand"));                     // the folder, no save in it
    // Sudachi's NAND moved elsewhere (qt-config.ini), and Yuzu's configured to where it is anyway.
    const fs::path moved = root / "Games" / "sudachi-nand";
    write_text(a / "sudachi" / "config" / "qt-config.ini",
               "[Data%20Storage]\r\nnand_directory\\default=false\r\nnand_directory=" +
                   std::string(reinterpret_cast<const char*>(moved.generic_u8string().c_str())) + "\r\n");
    const fs::path sudachi = yuzu_save(moved);
    write(sudachi / kSaveFile, game_data(3));
    age(sudachi / kSaveFile, 20);
    const fs::path yuzu = yuzu_save(a / "yuzu" / "nand");
    write(yuzu / kSaveFile, game_data(4));
    age(yuzu / kSaveFile, 30);
    write_text(a / "yuzu" / "config" / "qt-config.ini",
               "nand_directory=\"" + std::string(reinterpret_cast<const char*>((a / "yuzu" / "nand").generic_u8string().c_str())) + "\"\n");

    // Ryujinx: its index names save 0xa as this game's, 0xb as another's (with a GameData.bin of its own).
    const fs::path ryu = a / "Ryujinx";
    write(ryu / "bis" / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc",
          imkvdb({{0x0100152000022000ull, 0xb}, {kTitleId, 0xa}}));
    const fs::path ryu_ours = ryu / "bis" / "user" / "save" / "000000000000000a" / "0";
    write(ryu_ours / kSaveFile, game_data(5));
    age(ryu_ours / kSaveFile, 1);
    write(ryu / "bis" / "user" / "save" / "000000000000000b" / "0" / kSaveFile, game_data(6));
    // Ryubing: no index; one valid save (found, not confirmed), one damaged (left out), one in the working slot.
    const fs::path ryb = a / "Ryubing" / "bis" / "user" / "save";
    write(ryb / "0000000000000001" / "0" / kSaveFile, game_data(7));
    Bytes damaged = game_data(8);
    damaged[50] ^= 1;
    write(ryb / "0000000000000002" / "0" / kSaveFile, damaged);
    const fs::path oversized_index = a / "Ryubing" / "bis" / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc";
    write(oversized_index, imkvdb({}));
    {
        std::fstream index(oversized_index, std::ios::binary | std::ios::in | std::ios::out);
        index.seekp(16u << 20);
        index.put('\0');
    }
    write(ryb / "0000000000000003" / "1" / kSaveFile, game_data(9));
    write(ryb / "0000000000000003" / "0" / kSaveFile, damaged);

    const std::vector<Found> found = find_emulator_saves(env);
    check(found.size() == 7, "windows: seven saves found (" + std::to_string(found.size()) + ")");
    check(has(found, "Citron", citron), "windows: Citron");
    check(has(found, "Eden", eden), "windows: Eden, title folder in lower case");
    check(has(found, "Sudachi", sudachi), "windows: Sudachi's moved NAND");
    check(has(found, "Yuzu", yuzu), "windows: Yuzu once, though its config names the default NAND");
    check(has(found, "Ryujinx", ryu_ours), "windows: Ryujinx by its index");
    check(!has(found, "Ryujinx", ryu / "bis" / "user" / "save" / "000000000000000b" / "0"), "windows: not Ryujinx's other game");
    check(has(found, "Ryubing", ryb / "0000000000000001" / "0"), "windows: an oversized index falls back to file discovery");
    check(has(found, "Ryubing", ryb / "0000000000000003" / "1"), "windows: Ryubing's valid working slot when the committed one is damaged");
    check(!has(found, "Ryubing", ryb / "0000000000000002" / "0"), "windows: a damaged save without an index is left out");
    if (found.size() == 7) {
        // Confirmed ones first, newest first; then the unconfirmed.
        check(found[0].emulator == "Ryujinx" && found[1].emulator == "Eden" && found[2].emulator == "Citron" &&
                  found[3].emulator == "Sudachi" && found[4].emulator == "Yuzu",
              "windows: order, newest first");
        check(!found[5].title_known && !found[6].title_known, "windows: unconfirmed last");
        check(found[2].valid && found[2].size == kMaxSaveSize && found[2].user == kUser, "windows: Citron's details");
        check(found[2].label().starts_with("Citron, user 8C18...C5E0, "), "windows: label: " + found[2].label());
        check(found[0].label().starts_with("Ryujinx, save a, "), "windows: Ryujinx label: " + found[0].label());
        check(found[5].label().ends_with("(not confirmed to be this game's)"), "windows: unconfirmed label");
    }
}

void test_linux(const fs::path& root) {
    Environment env;
    env.system = Environment::System::linux_like;
    env.home = root / "home";
    env.xdg_data = env.home / ".local" / "share";
    env.xdg_config = env.home / ".config";
    const fs::path citron = yuzu_save(env.xdg_data / "citron" / "nand");
    write(citron / kSaveFile, game_data(1));
    const fs::path flatpak = yuzu_save(env.home / ".var" / "app" / "org.yuzu_emu.yuzu" / "data" / "yuzu" / "nand");
    write(flatpak / kSaveFile, game_data(2));
    const fs::path ryu = env.xdg_config / "Ryujinx";
    write(ryu / "bis" / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc", imkvdb({{kTitleId, 0x12}}));
    write(ryu / "bis" / "user" / "save" / "0000000000000012" / "0" / kSaveFile, game_data(3));
    const fs::path ryb = env.home / ".var" / "app" / "io.github.ryubing.Ryujinx" / "config" / "Ryujinx";
    write(ryb / "bis" / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc", imkvdb({{kTitleId, 0x3}}));
    write(ryb / "bis" / "user" / "save" / "0000000000000003" / "0" / kSaveFile, game_data(4));
    // A Flatpak of any other name.
    const fs::path other = yuzu_save(env.home / ".var" / "app" / "org.example.Other" / "data" / "eden" / "nand");
    write(other / kSaveFile, game_data(6));
    const fs::path moved = yuzu_save(root / "card" / "nand");
    write(moved / kSaveFile, game_data(7));
    write_text(env.home / ".var" / "app" / "org.example.Third" / "config" / "citron" / "qt-config.ini",
               "nand_directory=" + (root / "card" / "nand").generic_string() + "\n");
    // Windows' folders mean nothing here.
    write(yuzu_save(root / "AppData" / "eden" / "nand") / kSaveFile, game_data(5));

    const std::vector<Found> found = find_emulator_saves(env);
    check(found.size() == 6, "linux: six saves (" + std::to_string(found.size()) + ")");
    check(has(found, "Citron", citron), "linux: Citron in XDG data");
    check(has(found, "Yuzu", flatpak), "linux: Yuzu's flatpak");
    check(has(found, "Eden", other) && has(found, "Citron", moved), "linux: a flatpak of another name, and its moved folder");
    check(has(found, "Ryujinx", ryu / "bis" / "user" / "save" / "0000000000000012" / "0"), "linux: Ryujinx in XDG config");
    check(has(found, "Ryubing", ryb / "bis" / "user" / "save" / "0000000000000003" / "0"), "linux: Ryubing's flatpak");
}

void test_macos(const fs::path& root) {
    Environment env;
    env.system = Environment::System::macos;
    env.home = root / "Users" / "player";
    const fs::path support = env.home / "Library" / "Application Support";
    const fs::path eden = yuzu_save(support / "eden" / "nand");
    write(eden / kSaveFile, game_data(1));
    const fs::path ryu = support / "Ryujinx";
    write(ryu / "bis" / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc", imkvdb({{kTitleId, 0xFF}}));
    write(ryu / "bis" / "user" / "save" / "00000000000000ff" / "0" / kSaveFile, game_data(2));
    // An index that is not one: the save is still found, by its file, unconfirmed.
    write(support / "Ryubing" / "bis" / "system" / "save" / "8000000000000000" / "0" / "imkvdb.arc", Bytes(40, 0xEE));
    write(support / "Ryubing" / "bis" / "user" / "save" / "0000000000000004" / "0" / kSaveFile, game_data(3));

    const std::vector<Found> found = find_emulator_saves(env);
    check(found.size() == 3, "macos: three saves (" + std::to_string(found.size()) + ")");
    check(has(found, "Eden", eden), "macos: Eden in Application Support");
    check(has(found, "Ryujinx", ryu / "bis" / "user" / "save" / "00000000000000ff" / "0"), "macos: Ryujinx");
    check(found.size() == 3 && !found[2].title_known && found[2].emulator == "Ryubing", "macos: Ryubing with a broken index");
    check(find_emulator_saves(Environment{}).empty(), "no folders: nothing");
}

Found one_save(const fs::path& root, const std::string& name, uint8_t fill) {
    Found f;
    f.emulator = name;
    f.user = kUser;
    f.folder = root / name;
    write(f.folder / kSaveFile, game_data(fill));
    write_text(f.folder / "sub" / "extra.txt", "extra");
    return f;
}

void test_import(const fs::path& root) {
    const fs::path data = root / "data";
    const Found a = one_save(root, "Citron", 1), b = one_save(root, "Eden", 2);
    check(!has_save(data), "import: none yet");
    Result r = import_save(a, data);
    check(r.ok && r.backup.empty(), "import: into an empty data folder: " + r.message);
    check(read(save_folder(data) / kSaveFile) == game_data(1), "import: the file");
    check(fs::exists(save_folder(data) / "sub" / "extra.txt"), "import: the folders under it");
    check(has_save(data), "import: has_save");
    check(fs::exists(a.folder / kSaveFile), "import: the emulator's save stays");

    Found changed = one_save(root, "Changed", 3);
    write(changed.folder / kSaveFile, Bytes(8, 0));
    r = import_save(changed, data);
    check(!r.ok && read(save_folder(data) / kSaveFile) == game_data(1) && !fs::exists(data / "save.incoming"),
          "import: a newly damaged source cannot replace an existing save");

    r = import_save(b, data);
    check(r.ok && !r.backup.empty(), "import: over a save: " + r.message);
    check(read(save_folder(data) / kSaveFile) == game_data(2), "import: the new file");
    check(read(r.backup / kSaveFile) == game_data(1), "import: the backup holds the one before");
    const Result repeated = import_save(b, data);
    check(repeated.ok && repeated.backup.empty() && repeated.message.find("already in place") != std::string::npos,
          "import: applying an identical save does not make another backup");
    fs::create_directories(b.folder / "Empty");
    const Result with_dir = import_save(b, data);
    check(with_dir.ok && !with_dir.backup.empty() && fs::is_directory(save_folder(data) / "Empty"),
          "import: an empty directory makes the incoming tree different");
    fs::remove(b.folder / "sub" / "extra.txt");
    write_text(b.folder / "sub" / "Extra.txt", "extra");
    const Result with_spelling = import_save(b, data);
    check(with_spelling.ok && !with_spelling.backup.empty() &&
              fs::directory_iterator(save_folder(data) / "sub")->path().filename() == "Extra.txt",
          "import: equal bytes with a different file name still replace the save");
    write_text(b.folder / "sub" / "Extra.txt", "edit!");
    const Result with_content = import_save(b, data);
    check(with_content.ok && !with_content.backup.empty() &&
              read(save_folder(data) / "sub" / "Extra.txt") == Bytes({'e', 'd', 'i', 't', '!'}),
          "import: changed same-size companion data replaces the save");
    fs::remove(b.folder / "Empty");
    fs::remove(b.folder / "sub" / "Extra.txt");
    write_text(b.folder / "sub" / "extra.txt", "extra");
    const Result again = import_save(a, data);
    check(again.ok && again.backup != r.backup && fs::exists(r.backup), "import: a second backup beside the first");

    Found missing = a;
    missing.folder = root / "nothing";
    r = import_save(missing, data);
    check(!r.ok && read(save_folder(data) / kSaveFile) == game_data(1), "import: from a folder without a save changes nothing");
    check(!fs::exists(data / "save.incoming"), "import: nothing left half done");
    const fs::path nested = a.folder / "local-port";
    r = import_save(a, nested);
    check(!r.ok && r.message.find("overlap") != std::string::npos && !fs::exists(nested) &&
              read(a.folder / kSaveFile) == game_data(1),
          "import refuses a destination inside the source before creating staging files");

    // An empty save folder (the game made it, wrote nothing): no backup.
    const fs::path data2 = root / "data2";
    fs::create_directories(save_folder(data2));
    r = import_save(a, data2);
    check(r.ok && r.backup.empty(), "import: over an empty save folder, no backup");
#if defined(_WIN32)
    {
        const fs::path durable = root / "recoverable-import";
        check(import_save(a, durable).ok, "import: a complete original save for the recovery test");
        const HANDLE held = CreateFileW(save_folder(durable).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        check(held != INVALID_HANDLE_VALUE, "import: hold the original folder against a move");
        r = import_save(b, durable);
        check(r.ok && r.message.find("next mount or start") != std::string::npos &&
                  read(save_folder(durable) / kSaveFile) == game_data(1) && read(r.backup / kSaveFile) == game_data(1) &&
                  read(durable / "save.new" / kSaveFile) == game_data(2),
              "an import blocked at the final swap preserves both the old save and the complete pending one");
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        std::string error;
        check(recover(durable, error) && read(save_folder(durable) / kSaveFile) == game_data(2) &&
                  read(r.backup / kSaveFile) == game_data(1),
              "startup completes the saved import and keeps the previous save backup");
    }
#endif

    // The menu stages; the next start puts it in place.
    r = stage_import(b, data);
    check(r.ok && import_staged(data), "stage: kept for the next start: " + r.message);
    check(read(save_folder(data) / kSaveFile) == game_data(1), "stage: the running game's save untouched");
    r = stage_import(changed, data);
    check(!r.ok && read(data / "save-import" / kSaveFile) == game_data(2),
          "stage: a newly damaged source cannot replace a queued save");
#if defined(_WIN32)
    {
        const fs::path incoming = data / "save-import.incoming";
        const fs::path stale = incoming / "stale.txt";
        write_text(stale, "interrupted copy");
        std::ifstream hold(stale, std::ios::binary);
        check(hold.is_open(), "stage: locked file fixture opened");
        r = stage_import(a, data);
        check(!r.ok && read(data / "save-import" / kSaveFile) == game_data(2),
              "stage: a locked incomplete copy leaves the previous import queued");
    }
#endif
    r = stage_import(a, data);
    check(r.ok && read(data / "save-import" / kSaveFile) == game_data(1), "stage: a complete replacement is queued");
    r = stage_import(b, data);
    check(r.ok, "stage: another complete replacement is queued");
#if defined(_WIN32)
    {
        const fs::path interrupted = data / "save.tmp" / "held";
        write_text(interrupted, "interrupted game commit");
        std::ifstream hold(interrupted);
        check(hold.is_open(), "stage: blocked commit fixture opened");
        r = at_startup(data, Environment{}, {});
        check(!r.ok && import_staged(data) && read(save_folder(data) / kSaveFile) == game_data(1),
              "stage: the pending import waits until the game's save can be recovered");
    }
#endif
    fs::rename(data / "save-import", data / "save-import.previous");  // interrupted after moving the queued import aside
    check(import_staged(data), "stage: the previous import remains visible after an interrupted replacement");
    write_text(data / "save-import" / "incomplete", "not a complete queued save");
    r = stage_import(a, data);
    check(!r.ok && read(data / "save-import.previous" / kSaveFile) == game_data(2),
          "stage: an incomplete queue cannot replace the recoverable previous import");
    int asked = 0;
    const Chooser never = [&](const std::vector<Found>&) -> std::optional<size_t> {
        asked++;
        return std::nullopt;
    };
    write(data / "save-import" / kSaveFile, Bytes(8, 0));
    r = stage_import(a, data);
    check(!r.ok && read(data / "save-import.previous" / kSaveFile) == game_data(2),
          "stage: replacing a damaged queue cannot displace its recoverable predecessor");
    r = at_startup(data, Environment{}, never);
    check(r.ok && !r.backup.empty() && read(save_folder(data) / kSaveFile) == game_data(2),
          "stage: startup recovers the previous queue after a damaged replacement");
    check(!import_staged(data) && asked == 0, "stage: done once, nothing asked");
    stage_import(a, data);
    std::string cancel_error = "previous error";
    check(cancel_staged(data, cancel_error) && cancel_error.empty() && !import_staged(data), "stage: cancelled");
    check(cancel_staged(data, cancel_error), "stage: cancellation already completed is safe to repeat");
    write(data / "save-import" / kSaveFile, Bytes(8, 0));
    write_text(data / "save-import.incoming" / "partial", "unfinished copy");
    check(import_queue(data) == ImportQueue::incomplete && !import_staged(data),
          "stage: a damaged queue can be identified and cleared");
    r = at_startup(data, Environment{}, never);
    check(!r.ok && !r.message.empty() && read(save_folder(data) / kSaveFile) == game_data(2),
          "stage: a damaged queue cannot replace the current save");
    check(cancel_staged(data, cancel_error) && import_queue(data) == ImportQueue::empty &&
              !fs::exists(data / "save-import.incoming"),
          "stage: clearing an incomplete queue also drops the unfinished copy");
    check(take_trouble() == Trouble::not_imported && take_trouble() == Trouble::none, "stage: the player is told, once");
    write(data / "save-import" / kSaveFile, Bytes(8, 0));
    r = stage_import(a, data);
    check(r.ok && read(data / "save-import" / kSaveFile) == game_data(1),
          "stage: a new choice takes the place of a damaged one with nothing usable behind it: " + r.message);
    check(cancel_staged(data, cancel_error), "stage: and is cleared");
    write_text(data / "save-import.incoming" / "partial", "unfinished copy");
    r = at_startup(data, Environment{}, never);
    check(r.ok && r.message.empty() && !fs::exists(data / "save-import.incoming") && take_trouble() == Trouble::none,
          "stage: a choice cut short before it was queued is dropped at the start");
    {
        Found linked = one_save(root, "Linked", 3);
        fs::remove(linked.folder / kSaveFile);
        std::error_code ec;
        fs::create_symlink(fs::absolute(a.folder / kSaveFile), linked.folder / kSaveFile, ec);
        if (!ec) {
            r = import_save(linked, data);
            check(!r.ok && read(save_folder(data) / kSaveFile) == game_data(2),
                  "import: a copied tree without its main save file cannot replace the current save");
        }
    }
}

void set_env(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

void test_selected_file(const fs::path& root) {
    const fs::path data = root / "data";
    const fs::path picked = root / fs::path(u8"backup-\u4fdd.bin");
    const fs::path queued = data / "save-import" / kSaveFile;
    write(save_folder(data) / kSaveFile, game_data(4));
    write(picked, game_data(5));
    write_text(root / "unrelated.txt", "leave beside the source");
    const auto staged = stage_save_file(picked, data);
    check(staged.ok && import_staged(data) && read(queued) == game_data(5) &&
              read(save_folder(data) / kSaveFile) == game_data(4) && fs::exists(root / "unrelated.txt") &&
              !fs::exists(queued.parent_path() / "unrelated.txt"),
          "a selected save is queued under the game's filename without copying other files");
    check(!stage_save_contents("invalid", "document provider", data).ok && read(queued) == game_data(5),
          "invalid selected contents preserve an already queued save");
    const fs::path incoming_file = data / "save-import.incoming" / "local.bin";
    write(incoming_file, game_data(7));
    check(!stage_save_file(incoming_file, data).ok && read(incoming_file) == game_data(7),
          "a selected file inside staging is preserved");
    const auto import = at_startup(data, Environment{}, {});
    check(import.ok && !import.backup.empty() && read(save_folder(data) / kSaveFile) == game_data(5) &&
              read(import.backup / kSaveFile) == game_data(4) && read(picked) == game_data(5),
          "startup installs the queued file and retains the active save backup and selected source");
    check(import.message.find("damaged") == std::string::npos, "and doesn't call it damaged");
    {
        // Its folder couldn't be removed after the import: as that start leaves it, with some play since.
        const fs::path stuck = root / "stuck";
        const auto bytes = game_data(6);
        const std::string mark = std::to_string(bytes.size()) + " " + std::to_string(crc32(bytes.data(), bytes.size()));
        write(save_folder(stuck) / kSaveFile, game_data(8));
        write(stuck / "save-import" / kSaveFile, bytes);
        write_text(stuck / "save-import.done", mark);
        check(at_startup(stuck, Environment{}, {}).ok && read(save_folder(stuck) / kSaveFile) == game_data(8) &&
                  !import_staged(stuck) && !fs::exists(stuck / "save-import.done"),
              "an import that is in place already isn't put over what was played since");
        write_text(stuck / "save-import.done", mark);
        write(root / "again.bin", bytes);
        check(stage_save_file(root / "again.bin", stuck).ok && at_startup(stuck, Environment{}, {}).ok &&
                  read(save_folder(stuck) / kSaveFile) == bytes,
              "the same save chosen again is imported again");
    }
    const auto selected = game_data(9);
    const std::string_view view(reinterpret_cast<const char*>(selected.data()), selected.size());
    check(stage_save_contents(view, "document provider", data).ok && read(queued) == selected,
          "document providers can queue an individual save from validated bytes");
    const auto first_copy = backup_current_save(data);
    const auto second_copy = backup_current_save(data);
    check(first_copy.ok && second_copy.ok && first_copy.backup != second_copy.backup &&
              read(first_copy.backup / kSaveFile) == game_data(5) && read(second_copy.backup / kSaveFile) == game_data(5) &&
              read(queued) == game_data(9),
          "manual backups take independent copies of the current save while leaving the queue intact");
    write_text(working_folder(data) / kSaveFile, "being written");
    const auto playing = backup_save_in_use(data, "menu");
    check(playing.ok && read(playing.backup / kSaveFile) == game_data(5) && fs::exists(working_folder(data) / kSaveFile) &&
              !current_save_time(data).empty() && current_save_time(data / "nowhere").empty(),
          "a backup while the game runs copies the committed save and leaves the working copy");
    fs::remove_all(working_folder(data)), fs::remove_all(playing.backup);
    if (import.ok && first_copy.ok && second_copy.ok) {
        std::error_code ec;
        fs::create_directory(data / "save-backup-incomplete", ec);
        fs::last_write_time(import.backup, fs::file_time_type::clock::now() - std::chrono::hours(1), ec);
        const auto backups = list_save_backups(data, ec);
        check(!ec && backups.size() == 3 && backups.back() == import.backup,
              "backup listings sort saved copies by time and omit incomplete folders");
        const auto damaged = data / "save-backup-damaged";
        write_text(damaged / kSaveFile, "damaged save");
        const auto choices = find_save_backups(data, ec);
        const auto older = std::ranges::find(choices, import.backup, &Found::folder);
        const auto bad = std::ranges::find(choices, damaged, &Found::folder);
        check(!ec && choices.size() == 4 && bad != choices.end() && !bad->valid &&
                  bad->label().find("damaged") != std::string::npos,
              "backup choices include damaged copies for diagnosis but mark them unavailable");
        if (older != choices.end()) {
            const auto restored = stage_import(*older, data);
            check(older->valid && restored.ok && read(queued) == game_data(4) &&
                      read(save_folder(data) / kSaveFile) == game_data(5),
                  "a valid local backup can replace the queued import without changing the running game's save");
            const auto applied = at_startup(data, Environment{}, {});
            check(applied.ok && !applied.backup.empty() && read(save_folder(data) / kSaveFile) == game_data(4) &&
                      read(applied.backup / kSaveFile) == game_data(5) && read(import.backup / kSaveFile) == game_data(4),
                  "restoring a backup at startup preserves both the selected copy and the replaced save");
        } else {
            check(false, "backup choices include the previous committed save");
        }
    }
    {
        const fs::path history = root / "start-backups";
        const auto automatic = [&] {
            std::error_code ec;
            size_t n = 0;
            for (const Found& f : find_save_backups(history, ec)) n += f.backup_label == "auto";
            return n;
        };
        check(keep_start_backup(history, 2).ok && automatic() == 0, "no save yet: nothing kept at a start");
        write(save_folder(history) / kSaveFile, game_data(1));
        const auto first = keep_start_backup(history, 2);
        check(first.ok && read(first.backup / kSaveFile) == game_data(1), "a start keeps a copy of the save");
        check(keep_start_backup(history, 2).backup.empty() && automatic() == 1, "an unchanged save isn't copied again");
        const auto named = backup_current_save(history, "Mine");
        for (int k = 2; k < 6; ++k) {
            write(save_folder(history) / kSaveFile, game_data(uint8_t(k)));
            check(keep_start_backup(history, 2).ok, "a changed save is copied");
        }
        check(automatic() == 2 && named.ok && read(named.backup / kSaveFile) == game_data(1),
              "the newest automatic copies stay, and every backup made by hand");
        // Older ones by their names' days (of 2020), two each: the newest of each of the newest two days stays.
        const auto made = [&](const char* name, int age) {
            const auto folder = history / name;
            write(folder / kSaveFile, game_data(9));
            fs::last_write_time(folder, fs::file_time_type::clock::now() - std::chrono::hours(age));
        };
        made("save-backup-20200103-200000--auto", 30), made("save-backup-20200103-100000--auto", 40);
        made("save-backup-20200102-200000--auto", 50), made("save-backup-20200102-100000--auto", 60);
        made("save-backup-20200101-200000--auto", 70);
        write(save_folder(history) / kSaveFile, game_data(8));
        check(keep_start_backup(history, 2, 2).ok && automatic() == 4 &&
                  fs::exists(history / "save-backup-20200103-200000--auto") &&
                  fs::exists(history / "save-backup-20200102-200000--auto"),
              "the last copy of each of the days before stays beside the newest");
    }
    {
        // The data folder copied to another computer: the folders' times say nothing, their names do.
        const fs::path moved = root / "moved-backups";
        const char* const names[] = {"save-backup-20200103-200000--auto", "save-backup-20200102-200000--auto",
                                     "save-backup-20200101-200000--auto"};
        for (int k = 0; k < 3; ++k) {
            write(moved / names[k] / kSaveFile, game_data(uint8_t(k + 1)));
            fs::last_write_time(moved / names[k], fs::file_time_type::clock::now() - std::chrono::hours(9 - 3 * k));
        }
        std::error_code ec;
        const auto listed = list_save_backups(moved, ec);
        check(listed.size() == 3 && listed.front() == moved / names[0] && listed.back() == moved / names[2],
              "backups are listed by the time in their names, whatever the folders' own");
        write(save_folder(moved) / kSaveFile, game_data(9));
        age(save_folder(moved) / kSaveFile, 90);
        const auto written = fs::last_write_time(save_folder(moved) / kSaveFile);
        const auto kept = keep_start_backup(moved, 2, 0);
        check(kept.ok && fs::exists(kept.backup) && fs::exists(moved / names[0]) && !fs::exists(moved / names[1]) &&
                  !fs::exists(moved / names[2]), "clearing old automatic copies takes the oldest");
        check(fs::last_write_time(kept.backup / kSaveFile) - written < std::chrono::seconds(3) &&
                  written - fs::last_write_time(kept.backup / kSaveFile) < std::chrono::seconds(3),
              "a backup shows when the game saved, not when it was copied");
        // A clock set back since: the copy just made stays.
        write(moved / "save-backup-29990101-000000--auto" / kSaveFile, game_data(3));
        write(moved / "save-backup-29990102-000000--auto" / kSaveFile, game_data(4));
        write(save_folder(moved) / kSaveFile, game_data(10));
        const auto early = keep_start_backup(moved, 2, 0);
        check(early.ok && read(early.backup / kSaveFile) == game_data(10), "a copy just made isn't cleared away");
    }
    {
        // A damaged save and a whole backup behind a damaged one.
        const fs::path hurt = root / "damaged-save";
        Bytes broken = game_data(6, 2, 0x800C);
        broken[200] ^= 0x10;
        write(save_folder(hurt) / kSaveFile, broken);
        const auto alone = at_startup(hurt, Environment{}, {});
        check(alone.ok && alone.backup.empty() && read(save_folder(hurt) / kSaveFile) == broken,
              "a damaged save without a backup is left as it is");
        write(hurt / "save-backup-20200101-200000--auto" / kSaveFile, game_data(4));
        write(hurt / "save-backup-20200102-200000--auto" / kSaveFile, game_data(5));
        write_text(hurt / "save-backup-20200103-200000" / kSaveFile, "damaged too");
        const auto restored = at_startup(hurt, Environment{}, {});
        check(restored.ok && read(save_folder(hurt) / kSaveFile) == game_data(5) && !restored.backup.empty() &&
                  read(restored.backup / kSaveFile) == broken && restored.message.find("damaged") != std::string::npos,
              "a damaged save gives way to the newest whole backup and is kept");
        // The game looks at the checksum only where the header declares the whole file: it plays these.
        for (const uint32_t declared : {4u, 0x6000u, 0x800Bu}) {
            Bytes played = game_data(6, 2, 0x800C);
            put32(played, 8, declared);
            write(save_folder(hurt) / kSaveFile, played);
            const auto left = at_startup(hurt, Environment{}, {});
            check(left.ok && left.backup.empty() && read(save_folder(hurt) / kSaveFile) == played,
                  "a save the game reads isn't taken for a damaged one");
        }
        fs::remove(save_folder(hurt) / kSaveFile);
        check(at_startup(hurt, Environment{}, {}).backup.empty() && !has_save(hurt),
              "a save the player removed stays removed");
    }
    const fs::path ordered = root / "ordered-backups";
    const auto ninth = ordered / "save-backup-20261221-020304-9--Chapter";
    const auto tenth = ordered / "save-backup-20261221-020304-10--Chapter";
    write(ninth / kSaveFile, game_data(1));
    write(tenth / kSaveFile, game_data(2));
    const auto seen_at = fs::file_time_type::clock::now();
    fs::last_write_time(ninth, seen_at);
    fs::last_write_time(tenth, seen_at);
    std::error_code listing_error;
    const auto same_time = find_save_backups(ordered, listing_error);
    check(!listing_error && same_time.size() == 2 && same_time[0].folder == tenth && same_time[1].folder == ninth &&
              same_time[0].backup_label == "Chapter" && same_time[1].backup_label == "Chapter" &&
              same_time[0].label().find("Chapter") != std::string::npos,
          "backup listings use numeric copy order at a shared timestamp and retain the label");
}

// The game's own file, 0x800C bytes: a header of 12 before its buffer of 0x8000. Refused as too large by 0.5.0, whose
// imports, exports, start copies and backups all left it out.
void test_real_size(const fs::path& root) {
    const Bytes own = game_data(3, 2, 0x800C), other = game_data(4, 2, 0x800C);
    const fs::path data = root / "data", source = root / "source";
    write(save_folder(data) / kSaveFile, own);
    check(valid_save_file(save_folder(data) / kSaveFile), "real size: the game's own save is one");
    const auto kept = keep_start_backup(data, 3, 0);
    check(kept.ok && !kept.backup.empty() && read(kept.backup / kSaveFile) == own, "real size: a copy is kept at the start");
    const auto out = export_current_save(data, root / "exported");
    check(out.ok, "real size: exported: " + out.message);
    write(source / kSaveFile, other);
    Found from;
    from.emulator = "Source", from.folder = source;
    const auto in = import_save(from, data);
    check(in.ok && read(save_folder(data) / kSaveFile) == other, "real size: imported: " + in.message);
}

// The computer's clock set back, set ahead or an hour twice: the copies keep the order they were made in.
void test_clock(const fs::path& root) {
    const auto save = [](const fs::path& data, uint8_t fill) { write(save_folder(data) / kSaveFile, game_data(fill, 2, 0x800C)); };
    const auto newest = [](const fs::path& data) {
        std::error_code ec;
        const auto all = list_save_backups(data, ec);
        return all.empty() ? Bytes{} : read(all.front() / kSaveFile);
    };
    {
        // A time that is a whole minute (from a zip, a stick) isn't told as the minute before, nor the last moment of one
        // as the next.
        const fs::path whole = root / "whole-minute", half = root / "half-a-minute-later", last = root / "its-last-moment";
        save(whole, 1);
        save(half, 1);
        save(last, 1);
        const auto minute = std::chrono::floor<std::chrono::minutes>(fs::file_time_type::clock::now()) - std::chrono::hours(5);
        fs::last_write_time(whole / "save" / kSaveFile, minute);
        fs::last_write_time(half / "save" / kSaveFile, minute + std::chrono::seconds(30));
        fs::last_write_time(last / "save" / kSaveFile, minute + std::chrono::milliseconds(59'999));
        bool same = true;
        for (int k = 0; k < 200; ++k) {
            const std::string told = current_save_time(half);
            same = same && current_save_time(whole) == told && current_save_time(last) == told;
        }
        check(same && !current_save_time(whole).empty(), "clock: a minute's first and last moment are told as that minute");
    }
    {
        // Two copies from while the clock was years ahead, then five starts with the right time.
        const fs::path data = root / "ahead";
        write(data / "save-backup-29990101-000000--auto" / kSaveFile, game_data(1));
        write(data / "save-backup-29990102-000000--auto" / kSaveFile, game_data(2));
        for (uint8_t k = 10; k < 15; ++k) {
            save(data, k);
            check(keep_start_backup(data, 3, 0).ok && newest(data) == game_data(k, 2, 0x800C),
                  "clock: the copy just made is the newest, whatever the names of the others say");
        }
        std::error_code ec;
        const auto left = list_save_backups(data, ec);
        check(left.size() == 3 && read(left[1] / kSaveFile) == game_data(13, 2, 0x800C) &&
                  read(left[2] / kSaveFile) == game_data(12, 2, 0x800C),
              "clock: the copies cleared away are the oldest, not the last few played");
        Bytes broken = game_data(15, 2, 0x800C);
        broken[300] ^= 1;
        write(save_folder(data) / kSaveFile, broken);
        check(at_startup(data, Environment{}, {}).ok && read(save_folder(data) / kSaveFile) == game_data(14, 2, 0x800C),
              "clock: a damaged save gives way to the last one played, not to one with a later date");
        // By hand, with a name of its own, and past the copies of the same second.
        const auto mine = backup_current_save(data, "Mine"), again = backup_current_save(data, "Mine");
        check(mine.ok && again.ok && list_save_backups(data, ec).front() == again.backup, "clock: so is one made by hand");
    }
    {
        // Right all along: plain names, nothing numbered.
        const fs::path data = root / "right";
        write(data / "save-backup-20200101-000000--auto" / kSaveFile, game_data(1));
        save(data, 2);
        const auto kept = keep_start_backup(data, 3, 0);
        const std::string name = kept.backup.filename().string();
        check(kept.ok && name.size() == std::string("save-backup-20200101-000000--auto").size(), "clock: a plain name otherwise: " + name);
    }
}

// What a commit leaves, copied or synchronised only in part, or cut by a power failure.
void test_half_copied(const fs::path& root) {
    const auto whole = [](uint8_t fill) { return game_data(fill, 2, 0x800C); };
    Bytes half = whole(2);
    half.resize(0x3000);
    const auto put = [&](const char* name, const Bytes* save, const Bytes* next, const Bytes* old) {
        const fs::path data = root / name;
        if (save) write(save_folder(data) / kSaveFile, *save);
        if (next) write(data / "save.new" / kSaveFile, *next);
        if (old) write(data / "save.old" / kSaveFile, *old);
        return data;
    };
    const auto start = [](const fs::path& data) {
        (void)keep_start_backup(data);
        (void)at_startup(data, Environment{}, {});
        return read(save_folder(data) / kSaveFile);
    };
    const Bytes one = whole(1), two = whole(2);
    const auto backups = [](const fs::path& data) {
        std::error_code ec;
        std::vector<Bytes> all;
        for (const auto& b : list_save_backups(data, ec)) all.push_back(read(b / kSaveFile));
        return all;
    };
    // What a game that began anew does: it opens its save and commits.
    const auto played_anew = [&](const fs::path& data) {
        std::string error;
        const bool opened = open_working(data, error);
        write(working_folder(data) / kSaveFile, whole(9));
        return opened && commit(data, error);
    };
    {
        // The only whole save is the one before, in save.old.
        const auto part = put("only-old-whole", nullptr, nullptr, &one);
        fs::create_directories(save_folder(part));
        (void)take_trouble();
        check(start(part) == one && take_trouble() == Trouble::restored, "half copied: the save folder without its save takes the one before");
        const auto full = put("old-disk-full", &half, nullptr, &one);
        detail::room_for_test = 0;
        const auto put_back = start(full);
        detail::room_for_test = -1;
        check(put_back == one && take_trouble() == Trouble::restored && backups(full) == std::vector<Bytes>{half}, "half copied: nor does a full disk keep the one before from its place");
        const auto queued = put("old-and-import", &half, nullptr, &one);
        write(queued / "save-import" / kSaveFile, half);
        const auto r = at_startup(queued, Environment{}, {});
        check(!r.ok && read(save_folder(queued) / kSaveFile) == one && take_trouble() == Trouble::restored && r.message.find("import") != r.message.npos,
              "half copied: nor an import that is incomplete");
        const auto kept = put("backup-and-import", &half, nullptr, nullptr);
        write(kept / "save-import" / kSaveFile, half);
        write(kept / "save-backup-20200101-000000--auto" / kSaveFile, one);
        (void)at_startup(kept, Environment{}, {});
        check(read(save_folder(kept) / kSaveFile) == one && take_trouble() == Trouble::restored, "nor keeps it a backup from its place");
        const auto anew = put("old-anew", &half, nullptr, &one);  // (nothing could put it back)
        check(played_anew(anew) && read(save_folder(anew) / kSaveFile) == whole(9) && backups(anew) == std::vector<Bytes>{one},
              "half copied: the only whole save stays as a backup when the game begins anew");
        const auto no_room = put("backup-disk-full", &half, nullptr, nullptr);
        write(no_room / "save-backup-20200101-000000--auto" / kSaveFile, one);
        detail::room_for_test = 0;
        (void)at_startup(no_room, Environment{}, {});
        detail::room_for_test = -1;
        check(take_trouble() == Trouble::not_restored && backups(no_room) == std::vector<Bytes>{one}, "a backup that can't be put in place: the player is told");
    }
    check(start(put("half-new", &one, &half, nullptr)) == one, "half copied: half a save.new doesn't replace a whole save");
    const auto empty = put("empty-new", &one, nullptr, nullptr);
    fs::create_directories(empty / "save.new");
    check(start(empty) == one, "half copied: nor does an empty one");
    check(start(put("half-new-old", nullptr, &half, &one)) == one, "half copied: nor the save that was moved aside for it");
    check(start(put("new", &one, &two, nullptr)) == two, "half copied: a whole one is put in place");
    const auto cut = put("cut", &half, nullptr, &one);
    check(start(cut) == one && !fs::exists(cut / "save.old"), "power cut: the save before is there still, and is put back");
    std::error_code ec;
    const auto kept = list_save_backups(cut, ec);
    check(kept.size() == 1 && read(kept.front() / kSaveFile) == half, "power cut: and the damaged one is kept");
    // The game's own file, broken while it was written: the save there stays, and it is said.
    const auto data = put("written", &one, nullptr, nullptr);
    std::string error;
    check(open_working(data, error), "mounted");
    write(working_folder(data) / kSaveFile, half);
    (void)take_trouble();
    check(!commit(data, error) && !error.empty() && take_trouble() == Trouble::not_saved && read(save_folder(data) / kSaveFile) == one,
          "a commit of half a save is refused, and told of");
}

#if defined(_WIN32)
void test_held_recovery(const fs::path& root) {
    const Bytes older = game_data(1, 2, 0x800C), newer = game_data(2, 2, 0x800C);
    const auto hold = [](const fs::path& file) {
        return CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    std::string error;
    {
        const fs::path data = root / "held-next";
        const fs::path committed = save_folder(data) / kSaveFile;
        const fs::path pending = data / "save.new" / kSaveFile;
        write(committed, older);
        write(pending, newer);
        const HANDLE held = hold(pending);
        check(held != INVALID_HANDLE_VALUE, "open the pending save without sharing reads");
        if (held != INVALID_HANDLE_VALUE) {
            const auto preview = preview_recovery(data);
            check(preview.action == RecoveryPreview::Action::blocked && !preview.error.empty(),
                  "preview blocks an unreadable pending save");
            check(!recover(data, error) && !error.empty() && read(committed) == older && fs::exists(pending) &&
                      !fs::exists(data / "save.old"),
                  "unreadable pending save leaves the committed and pending folders in place");
            CloseHandle(held);
            check(recover(data, error) && read(committed) == newer && !fs::exists(pending),
                  "recovery promotes the pending save after its file can be read");
        }
    }
    {
        const fs::path data = root / "held-apart";
        const fs::path committed = save_folder(data) / kSaveFile;
        const std::string apart_name = "save-backup-20000101-010101--new";
        const fs::path apart = data / apart_name;
        write(committed, older);
        write(apart / kSaveFile, newer);
        write_text(data / "save-unread.txt", "apart=" + apart_name + "\n");
        const HANDLE held = hold(apart / kSaveFile);
        check(held != INVALID_HANDLE_VALUE, "open the newer save kept apart without sharing reads");
        if (held != INVALID_HANDLE_VALUE) {
            check(recover(data, error) && unread(data).apart == apart && read(committed) == older,
                  "an unreadable save kept apart keeps its recovery marker");
            CloseHandle(held);
            check(recover(data, error) && read(committed) == newer && unread(data).apart.empty() &&
                      read(unread(data).aside / kSaveFile) == older,
                  "recovery installs the newer save and keeps the older one as a backup after the hold ends");
        }
    }
}
#endif

void test_first_start(const fs::path& root) {
#if defined(_WIN32)
    {
        const wchar_t* value = _wgetenv(L"APPDATA");
        const std::wstring original = value ? value : L"";
        const fs::path unicode_appdata = root / L"Roaming_\u65e5\u672c\u8a9e";
        if (_wputenv_s(L"APPDATA", unicode_appdata.c_str()) == 0) {
            check(Environment::current().appdata == unicode_appdata,
                  "save discovery reads a native Unicode Windows profile path");
        } else {
            check(false, "save discovery can set the Unicode profile fixture");
        }
        _wputenv_s(L"APPDATA", original.c_str());
    }
#endif
    Environment env;
    env.system = Environment::System::windows;
    env.appdata = root / "Roaming";
    const fs::path citron = yuzu_save(env.appdata / "citron" / "nand");
    write(citron / kSaveFile, game_data(3));
    // Only an unconfirmed Ryubing save beside it: not offered at the first start.
    write(env.appdata / "Ryubing" / "bis" / "user" / "save" / "0000000000000001" / "0" / kSaveFile, game_data(4));

    std::vector<std::string> seen;
    int asked = 0;
    const auto chooser = [&](std::optional<size_t> answer) {
        return Chooser([&, answer](const std::vector<Found>& found) {
            asked++;
            seen.clear();
            for (const Found& f : found) seen.push_back(f.emulator);
            return answer;
        });
    };
    set_env("TOAD_IMPORT_SAVE", nullptr);

    const fs::path yes = root / "yes";
    Result r = at_startup(yes, env, chooser(0));
    check(asked == 1 && seen == std::vector<std::string>{"Citron"}, "first start: asked, the confirmed save only");
    check(r.ok && has_save(yes) && read(save_folder(yes) / kSaveFile) == game_data(3), "first start: brought in");
    check(fs::exists(yes / "save-import.txt"), "first start: recorded");
    at_startup(yes, env, chooser(0));
    check(asked == 1, "first start: not asked again");

    const fs::path no = root / "no";
    r = at_startup(no, env, chooser(std::nullopt));
    check(asked == 2 && r.ok && !has_save(no) && fs::exists(no / "save-import.txt"), "first start: declined, recorded");
    at_startup(no, env, chooser(0));
    check(asked == 2 && !has_save(no), "first start: declined once is enough");

    // No one to ask (a headless start, a message box that couldn't be shown): not recorded, asked at a later start.
    const fs::path unasked = root / "unasked";
    r = at_startup(unasked, env, chooser(kNotAsked));
    check(asked == 3 && r.ok && !has_save(unasked) && !fs::exists(unasked / "save-import.txt"), "not asked: not recorded");
    at_startup(unasked, env, chooser(0));
    check(asked == 4 && has_save(unasked), "not asked: asked at the next start");

    const fs::path played = root / "played";
    write(save_folder(played) / kSaveFile, game_data(9));
    at_startup(played, env, chooser(0));
    check(asked == 4 && read(save_folder(played) / kSaveFile) == game_data(9), "first start: a save there already, not asked");

    const fs::path nothing = root / "nothing";
    at_startup(nothing, Environment{}, chooser(0));
    check(asked == 4 && !fs::exists(nothing / "save-import.txt"), "first start: nothing found, not asked, asked later");

    const fs::path off = root / "off";
    set_env("TOAD_IMPORT_SAVE", "0");
    at_startup(off, env, chooser(0));
    check(asked == 4 && !has_save(off), "first start: TOAD_IMPORT_SAVE=0 skips it");

    const std::vector<Found> found = find_emulator_saves(env);
    set_env("TOAD_IMPORT_SAVE", "yes");
    check(choose_from_environment(found) == size_t(0), "environment: yes");
    set_env("TOAD_IMPORT_SAVE", "2");
    check(choose_from_environment(found) == size_t(1), "environment: the second");
    set_env("TOAD_IMPORT_SAVE", "3");
    check(choose_from_environment(found) == kNotAsked, "environment: beyond the list is no answer");
    set_env("TOAD_IMPORT_SAVE", "x");
    check(choose_from_environment(found) == kNotAsked, "environment: not a number is no answer");
    set_env("TOAD_IMPORT_SAVE", nullptr);
    check(choose_from_environment(found) == kNotAsked, "environment: unset is no answer");
    const std::string wraps_to_first = "-" + std::to_string(std::numeric_limits<unsigned long>::max());
    set_env("TOAD_IMPORT_SAVE", wraps_to_first.c_str());
    check(choose_from_environment(found) == kNotAsked, "environment: a negative index cannot wrap and select the first save");
    set_env("TOAD_IMPORT_SAVE", "1");
    const fs::path by_env = root / "by-env";
    r = at_startup(by_env, env, choose_from_environment);
    check(r.ok && has_save(by_env), "environment: at the first start");
    set_env("TOAD_IMPORT_SAVE", nullptr);
    const fs::path refused_marker = root / "refused-marker";
    fs::create_directories(refused_marker / "save-import.txt" / "keep");
    r = at_startup(refused_marker, env, chooser(std::nullopt));
    check(r.ok && r.message.find("can't record the import answer") != std::string::npos &&
              fs::is_directory(refused_marker / "save-import.txt" / "keep"),
          "a blocked answer marker is reported and its destination stays intact");
    const fs::path invalid_answer = root / "invalid-answer";
    r = at_startup(invalid_answer, env, chooser(80));
    check(r.ok && !has_save(invalid_answer) && !fs::exists(invalid_answer / "save-import.txt"),
          "first start: an out-of-range answer does not permanently dismiss the import offer");
    Environment damaged_env = env;
    damaged_env.appdata = root / "damaged-only";
    write(yuzu_save(damaged_env.appdata / "yuzu" / "nand") / kSaveFile, Bytes(8, 0));
    const auto damaged_output = root / "no-valid-import";
    const int before_damage = asked;
    r = at_startup(damaged_output, damaged_env, chooser(0));
    check(r.ok && asked == before_damage && !has_save(damaged_output),
          "first start: a damaged save is not offered or imported");
#if defined(_WIN32)
    const fs::path retry = root / "retry";
    const fs::path held = retry / "save.incoming" / "held";
    write_text(held, "a copy to be cleared before import");
    const int before_retry = asked;
    {
        std::ifstream hold(held);
        check(hold.is_open(), "first start: blocked import fixture opened");
        r = at_startup(retry, env, chooser(0));
        check(!r.ok && !has_save(retry) && !fs::exists(retry / "save-import.txt"),
              "first start: an unsuccessful import doesn't mark the question answered");
    }
    r = at_startup(retry, env, chooser(0));
    check(r.ok && asked == before_retry + 2 && has_save(retry) && fs::exists(retry / "save-import.txt"),
          "first start: a later import is offered after the initial failure");
#endif
}

// This machine's emulators: where saves are, their files' names; nothing read out of them.
int local() {
    const Environment env = Environment::current();
    const std::vector<Found> found = find_emulator_saves(env);
    std::printf("%zu Captain Toad save(s) found in this machine's emulator folders\n", found.size());
    for (const Found& f : found) {
        std::printf("  %s: %s\n", f.emulator.c_str(), reinterpret_cast<const char*>(f.folder.u8string().c_str()));
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(f.folder, ec))
            std::printf("    %s\n", reinterpret_cast<const char*>(e.path().filename().u8string().c_str()));
    }
    return 0;
}

}  // namespace

// Months of a player's doings and mishaps in random order: play, import, clear, files damaged, copies cut short. After
// each start the save is the one it should be, whole, and what an import replaced is among the backups.
void test_random_history(const fs::path& root) {
    std::mt19937 random(20261225);
    const auto below = [&](unsigned n) { return unsigned(random() % n); };
    const auto version = [](const fs::path& folder) { const auto i = inspect_save_file(folder / kSaveFile); return i ? i->version : 0u; };
    std::string wrong;
    for (int player = 0; player < 4 && wrong.empty(); ++player) {
        const fs::path data = root / std::to_string(player), saves = save_folder(data), queued = data / "save-import",
                       before = data / "save-import.previous", source = root / "source";
        std::vector<uint32_t> replaced;
        std::string history;
        uint32_t last = 0;
        const auto spoil = [&](const fs::path& folder) {
            Bytes bytes = read(folder / kSaveFile);
            if (bytes.empty()) return;
            if (below(2)) bytes.resize(below(unsigned(bytes.size())));
            else bytes[12 + below(0x5000)] ^= 1;
            write(folder / kSaveFile, bytes);
        };
        std::string ignored;
        for (int step = 0; step < 50 && wrong.empty(); ++step) {
            const unsigned what = below(9);
            history += char('0' + what);
            std::error_code ec;
            switch (what) {
            case 0: case 1: {  // the game saves
                if (!open_working(data, ignored)) { wrong = "no working copy: " + ignored; break; }
                ++last;
                write(working_folder(data) / kSaveFile, game_data(uint8_t(last), last + 100, 0x800C));
                if (!commit(data, ignored) || version(saves) != last + 100) wrong = "a save wasn't kept: " + ignored;
                break;
            }
            case 2: {
                ++last;
                write(source / kSaveFile, game_data(uint8_t(last), last + 100, 0x800C));
                Found from;
                from.emulator = "Source", from.folder = source;
                const Result staged = stage_import(from, data);
                // (Refused only to protect the choice before it.)
                if (staged.ok ? version(queued) != last + 100 : !version(before)) wrong = "a choice wasn't queued: " + staged.message;
                break;
            }
            case 3: spoil(saves); break;
            case 4: spoil(queued); break;
            case 5: (void)cancel_staged(data, ignored); break;
            case 6: write_text(data / "save-import.incoming" / "cut", "short"); break;
            case 7:
                write_text(data / "save.incoming" / kSaveFile, "short");
                write_text(data / "save-backup.incoming" / kSaveFile, "short");
                write_text(data / "save.tmp" / kSaveFile, "short");
                break;
            case 8:  // cut short between the two moves of a new choice
                if (fs::exists(queued) && !fs::exists(before)) fs::rename(queued, before, ec);
                break;
            }
            if (below(2)) continue;
            history += 's';
            const uint32_t was = version(saves), choice = version(queued) ? version(queued) : version(before);
            const bool had = has_save(data), blocked = import_queue(data) == ImportQueue::incomplete && (fs::exists(queued) || fs::exists(before));
            const Result kept = keep_start_backup(data);
            std::vector<uint32_t> backups;
            for (const fs::path& backup : list_save_backups(data, ec)) backups.push_back(version(backup));
            const auto newest = std::ranges::find_if(backups, [](uint32_t v) { return v != 0; });
            const Result started = at_startup(data, Environment{}, {});
            const uint32_t now = version(saves);
            if (!kept.ok) wrong = "no copy at the start: " + kept.message;
            else if (started.ok == blocked) wrong = "the start: " + started.message;
            else if (blocked) (void)cancel_staged(data, ignored);
            else if (choice && now != choice) wrong = "the choice isn't in place";
            else if (!choice && was && now != was) wrong = "a good save was changed";
            else if (!choice && !was && had && newest != backups.end() && now != *newest) wrong = "a damaged save wasn't restored";
            else if (fs::exists(queued) || fs::exists(before) || fs::exists(data / "save-import.incoming")) wrong = "the queue isn't empty";
            if (choice && was && was != choice) replaced.push_back(was);
            backups.clear();
            for (const fs::path& backup : list_save_backups(data, ec)) backups.push_back(version(backup));
            for (const uint32_t v : replaced)
                if (std::ranges::find(backups, v) == backups.end()) wrong = "a save an import replaced is lost";
        }
        check(wrong.empty(), "random history " + std::to_string(player) + " (" + history + "): " + wrong);
    }
}

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--local") == 0) return local();
    std::error_code ec;
    const fs::path root = fs::temp_directory_path() / ("toad_save_test_" + std::to_string(std::random_device{}()));
    fs::remove_all(root, ec);
    test_check();
    std::vector<fs::path> roots{root};
#if defined(_WIN32)
    // Again in folders past the 260 characters that Windows opens otherwise, named in the form without that limit.
    roots.push_back(fs::path(L"\\\\?\\" + fs::absolute(root).make_preferred().native()) / std::string(120, 'a') / std::string(120, 'b'));
    test_held_recovery(root);
#endif
    for (const fs::path& in : roots) {
        test_configs(in / "configs");
        test_index_lookup(in / "index");
        test_windows(in / "windows");
        test_linux(in / "linux");
        test_macos(in / "macos");
        test_import(in / "import");
        test_selected_file(in / "selected");
        test_real_size(in / "real");
        test_clock(in / "clock");
        test_half_copied(in / "half");
        test_first_start(in / "first");
        test_random_history(in / "random");
    }
    fs::remove_all(roots.back(), ec), fs::remove_all(root, ec);
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("toad_save_test: ok\n");
    return 0;
}
