// Damaged files: each kind the program reads (the player's dump, the game's module, fonts, vibrations, the shader pack,
// the pipeline files, the settings) made whole here, then cut short, with bits turned, with bytes at zero or at their
// highest, and with pieces moved, thousands of times over. A reader may refuse one or read it; it may not crash, hang
// or read past it (AddressSanitizer sees that: every copy is exactly as long as its bytes).
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "nso_image.hpp"
#include "nx/font/shared_font.h"
#include "nx/gpu/shader.hpp"
#include "nx/hid/vibration.hpp"
#if defined(TOAD_TEST_PIPELINES)
#include "pipeline_store.hpp"
#endif
#if defined(TOAD_TEST_SETTINGS)
#include "nx/settings/settings.hpp"
#endif
#include "switch_fs.hpp"

namespace {

using Bytes = std::vector<uint8_t>;
int failures = 0;

void put(Bytes& b, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
void set(Bytes& b, size_t at, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) b[at + size_t(i)] = uint8_t(v >> (8 * i));
}
void text(Bytes& b, const char* s) { b.insert(b.end(), s, s + std::strlen(s)); }

struct Random {  // (the same damage in every run)
    uint64_t state = 0x9E3779B97F4A7C15ull;
    uint32_t operator()(size_t below) {
        state ^= state << 13, state ^= state >> 7, state ^= state << 17;
        return below ? uint32_t((state >> 16) % below) : 0;
    }
};

Bytes damaged(const Bytes& whole, Random& any) {
    Bytes b = whole;
    for (uint32_t times = 1 + any(3); times && !b.empty(); --times) {
        const size_t at = any(b.size());
        switch (any(8)) {
        case 0: b.resize(at); break;
        case 1: b[at] ^= uint8_t(1u << any(8)); break;
        case 2: b[at] = 0; break;
        case 3: b[at] = 0xFF; break;
        case 4:  // a number at its highest, or just under or over a sign
            for (size_t i = at & ~size_t(3); i < std::min(b.size(), (at & ~size_t(3)) + 4); ++i) b[i] = 0xFF;
            if (any(2)) b[std::min(b.size() - 1, at | 3)] = 0x7F;
            break;
        case 5: b[at] = uint8_t(b[at] + 1); break;
        case 6: b[at] = whole[any(whole.size())]; break;
        case 7: {  // a piece in another's place
            const size_t from = any(b.size()), n = std::min({size_t(1 + any(32)), b.size() - at, b.size() - from});
            std::memmove(b.data() + at, b.data() + from, n);
            break;
        }
        }
    }
    return b;
}

using Reader = std::function<bool(std::span<const uint8_t>)>;  // whether it took the file

void check(const char* what, const Bytes& whole, const Reader& read, unsigned rounds = 6000) {
    using Clock = std::chrono::steady_clock;
    const auto say = [&](const char* why) { std::fprintf(stderr, "FAIL: %s: %s\n", what, why), ++failures; };
    const auto taken = [&](const Bytes& bytes) {
        // A copy of its own on the heap, no longer than the file: one byte too far is seen.
        const std::unique_ptr<uint8_t[]> exact(new uint8_t[bytes.size()]);
        if (!bytes.empty()) std::memcpy(exact.get(), bytes.data(), bytes.size());
        return read({exact.get(), bytes.size()});
    };
    if (!taken(whole)) return say("the whole one is refused");
    Random any;
    unsigned refused = 0;
    double longest = 0;
    for (unsigned i = 0; i < rounds + whole.size(); ++i) {
        const Bytes bytes = i < whole.size() && i < 4096 ? Bytes(whole.begin(), whole.begin() + long(i)) : damaged(whole, any);
        const auto start = Clock::now();
        try {
            refused += !taken(bytes);
        } catch (const toad::nsp::Error&) {
            ++refused;  // (how the dump's readers refuse)
        } catch (const std::exception& e) {
            return say(e.what());
        }
        longest = std::max(longest, std::chrono::duration<double>(Clock::now() - start).count());
    }
    if (longest > 5) say("one took seconds: a list that loops?");
    std::printf("%-22s %5u of %5zu refused, longest %.1f ms\n", what, refused, rounds + whole.size(), longest * 1e3);
}

Bytes partition(const char* magic, size_t entry_size) {
    Bytes b;
    text(b, magic), put(b, 3, 4), put(b, 24, 4), put(b, 0, 4);
    const uint32_t names[] = {0, 5, 13};
    for (uint64_t i = 0; i < 3; ++i) {
        put(b, i * 8, 8), put(b, 8, 8), put(b, names[i], 4);
        b.resize(b.size() + entry_size - 20);
    }
    const char strings[24] = "main\0sdk.nso\0rtld.npdm";
    b.insert(b.end(), strings, strings + 24);
    for (int i = 0; i < 24; ++i) b.push_back(uint8_t(i));
    return b;
}

// Two folders beside each other, one in the first, and a file in each.
Bytes romfs() {
    constexpr uint32_t kNone = 0xFFFFFFFF;
    Bytes dirs, files, b;
    const auto dir = [&](uint32_t parent, uint32_t next, uint32_t child, uint32_t file, const char* name) {
        for (uint32_t v : {parent, next, child, file, kNone, uint32_t(std::strlen(name))}) put(dirs, v, 4);
        text(dirs, name);
        while (dirs.size() % 4) dirs.push_back(0);
    };
    const auto file = [&](uint32_t parent, uint32_t next, uint64_t at, const char* name) {
        put(files, parent, 4), put(files, next, 4), put(files, at, 8), put(files, 4, 8), put(files, kNone, 4);
        put(files, std::strlen(name), 4), text(files, name);
        while (files.size() % 4) files.push_back(0);
    };
    dir(0, kNone, 0x18, 0, ""), dir(0, 0x34, 0x50, 0x24, "one"), dir(0, kNone, kNone, 0x48, "two");
    dir(0x18, kNone, kNone, kNone, "in");
    file(0, 0x6C, 0, "a.b"), file(0x18, kNone, 4, "c.d"), file(0x34, kNone, 8, "e.f"), file(0, kNone, 12, "g.h");
    b.resize(0x50);
    const uint64_t dirs_at = 0x50, files_at = dirs_at + dirs.size(), data = files_at + files.size();
    const uint64_t head[] = {0x50, 0, 0, dirs_at, dirs.size(), 0, 0, files_at, files.size(), data};
    for (size_t i = 0; i < std::size(head); ++i) set(b, i * 8, head[i], 8);
    b.insert(b.end(), dirs.begin(), dirs.end()), b.insert(b.end(), files.begin(), files.end());
    b.resize(b.size() + 16, 0x55);
    return b;
}

Bytes content_meta() {
    Bytes b(0x20 + 0x10 + 2 * 0x38);
    set(b, 0, 0x0100000000001000ull, 8), set(b, 8, 0x10000, 4), b[0xC] = 0x80, b[0xE] = 0x10, b[0x10] = 2;
    b[0x30 + 0x36] = 1, b[0x68 + 0x36] = 3;
    return b;
}

Bytes ticket() {
    Bytes b(0x2C0);
    set(b, 0, 0x10004, 4);
    return b;
}

Bytes module_file() {
    const Bytes block = {0x44, 'a', 'b', 'c', 'd', 0x04, 0x00, 0x50, '!', '!', '!', '!', '!'};
    Bytes b(0x100);
    std::memcpy(b.data(), "NSO0", 4);
    set(b, 0xC, 1, 4);
    const uint64_t ro = 0x100 + block.size();
    const uint64_t at[] = {0x100, 0, 17, ro, 0x1000, 4, ro + 4, 0x2000, 4};
    for (size_t i = 0; i < 9; ++i) set(b, 0x10 + (i / 3) * 0x10 + (i % 3) * 4, at[i], 4);
    set(b, 0x60, block.size(), 4), set(b, 0x64, 4, 4), set(b, 0x68, 4, 4);
    b.insert(b.end(), block.begin(), block.end());
    text(b, "rorodata");
    return b;
}

Bytes font() {
    Bytes b = {0, 1, 0, 0, 0, 2, 0, 32, 0, 1, 0, 0, 'h', 'e', 'a', 'd', 0, 0, 0, 0, 0, 0, 0, 44, 0, 0, 0, 4,
               'n', 'a', 'm', 'e', 0, 0, 0, 0, 0, 0, 0, 48, 0, 0, 0, 8};
    text(b, "headnamename");
    return b;
}

Bytes collection() {
    Bytes b;
    text(b, "ttcf");
    for (int v : {0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 16}) b.push_back(uint8_t(v));
    Bytes f = font();
    f[23] = uint8_t(f[23] + 16), f[39] = uint8_t(f[39] + 16);  // (a table's place counts from the file's start)
    b.insert(b.end(), f.begin(), f.end());
    return b;
}

Bytes vibration() {
    Bytes b;
    put(b, 0x10, 4), put(b, 3, 2), put(b, 200, 2), put(b, 1, 4), put(b, 3, 4), put(b, 2, 4), put(b, 16, 4);
    for (int i = 0; i < 16; ++i) b.push_back(uint8_t(i * 15));
    return b;
}

Bytes shader_pack() {
    using namespace nx::gpu;
    Bytes b;
    text(b, "TOADSPV1"), put(b, 1, 4), put(b, 2, 4), put(b, 0, 8);
    std::vector<uint32_t> w = {4, kUsesFragCoord, 0, 0, 0, 0, 0xF, 0, 0x3, 0x1, 0b0100, 0, 0b10, 0, 0x100, 0x40, 1, 1, 1, 0, 8};
    w.insert(w.end(), {kUniformSet, kUniformBindingsPerStage + 1, 0, 0});
    w.insert(w.end(), {kStorageSet, kStorageBindingsPerStage, 0, 0, 0x84, 1});
    w.insert(w.end(), {kTextureSet, 128, kSampler2D, 0, 2, 8, 1, 0});
    w.insert(w.end(), {0x07230203, 1, 2, 3, 4, 5, 6, 7});
    uint64_t at[2];
    for (uint64_t& one : at) {
        while (b.size() % 8) b.push_back(0);
        one = b.size();
        for (uint32_t v : w) put(b, v, 4);
    }
    while (b.size() % 8) b.push_back(0);
    set(b, 16, b.size(), 8);
    for (uint8_t i = 0; i < 2; ++i) {
        b.push_back(uint8_t(i + 1)), b.resize(b.size() + 15);
        put(b, at[i], 8), put(b, w.size() * 4, 4), put(b, 0, 4);
    }
    return b;
}

[[maybe_unused]] Bytes bytes_of(const std::string& s) { return {s.begin(), s.end()}; }

}  // namespace

int main() {
    using toad::nsp::MemoryStorage;
    const auto stored = [](std::span<const uint8_t> b) { return MemoryStorage(Bytes(b.begin(), b.end())); };
    check("NSP (PFS0)", partition("PFS0", 0x18), [&](auto b) { return toad::nsp::parse_pfs0(stored(b)).size() == 3; });
    check("cartridge (HFS0)", partition("HFS0", 0x40), [&](auto b) { return toad::nsp::parse_hfs0(stored(b), 0).size() == 3; });
    check("RomFS", romfs(), [&](auto b) { return toad::nsp::romfs_files(stored(b)).size() == 4; }, 40000);
    // A list that comes back to where it was (a file its own neighbour, a folder its own child): refused at once.
    const size_t folders = 0x50, files = romfs()[0x38];
    const std::pair<size_t, uint32_t> loops[] = {{files + 4, 0}, {folders + 0x18 + 8, 0x18}, {folders + 0x18 + 4, 0x18}};
    for (const auto& [at, to] : loops) {
        Bytes loop = romfs();
        set(loop, at, to, 4);
        const auto start = std::chrono::steady_clock::now();
        bool refused = false;
        try {
            (void)toad::nsp::romfs_files(stored(loop));
        } catch (const toad::nsp::Error&) {
            refused = true;
        }
        if (!refused || std::chrono::steady_clock::now() - start > std::chrono::seconds(10))
            std::fprintf(stderr, "FAIL: RomFS: a list that loops isn't refused at once\n"), ++failures;
    }
    // A name that is no text: said as damage (Windows had no word for it but a system's error).
    Bytes letters = romfs();
    letters[files + 0x20] = 0xFF;
    try {
        (void)toad::nsp::romfs_files(stored(letters));
        std::fprintf(stderr, "FAIL: RomFS: a name in no known letters\n"), ++failures;
    } catch (const toad::nsp::Error&) {
    }
    check("content meta", content_meta(), [](auto b) { return toad::nsp::parse_cnmt(b).contents.size() == 2; });
    check("ticket", ticket(), [](auto b) { return toad::nsp::parse_ticket(b).common; });

    check("module (NSO)", module_file(), [](auto b) {
        nx::nso::Header h;
        if (!nx::nso::parse_header(b, h) || nx::nso::layout_problem(h, b.size(), 0x2004)) return false;
        Bytes image(0x2004);
        return nx::nso::load(b, image).empty();
    });

    using namespace nx::font;
    check("font", font(), [](auto b) { return is_sfnt(b) && !guest_image(b).empty(); });
    check("font collection", collection(), [](auto b) {
        for (uint32_t face : {1u, 7u, 0xFFFFFFFFu}) (void)collection_face(b, face);
        return is_sfnt(collection_face(b, 0));
    });
    check("console font", encode_bfttf(font()), [](auto b) { return is_bfttf(b) && decode_bfttf(b).has_value(); });

    check("vibration", vibration(), [](auto b) {
        nx::hid::VibrationFilePlayer p;
        if (!p.load(b)) return false;
        p.set_loop(true), p.play();
        nx::hid::VibrationValue v = nx::hid::kVibrationNeutral;
        for (int i = 0; i < 40; ++i) v = p.next(v);
        (void)p.at(-1), (void)p.at(1 << 30), p.set_position(1 << 30), (void)p.next(v);
        return true;
    });

    check("shader pack", shader_pack(), [](auto b) {
        const auto pack = nx::gpu::ShaderPack::from_bytes(Bytes(b.begin(), b.end()));
        if (!pack) return false;
        bool all = true;
        for (const nx::gpu::ShaderKey& key : pack->keys()) all &= pack->find(key).has_value();
        return all;
    });

#if defined(TOAD_TEST_PIPELINES)
    using namespace nx::render::detail;
    DeviceIds ids;
    ids.vendor = 0x10DE;
    const Bytes driver(300, 0x5A);
    check("pipeline cache", bytes_of(encode_cache(ids, driver)), [&](auto b) {
        Bytes data;
        return decode_cache(b, ids, data) == CacheRead::ok && data == driver;
    });
    KeyRecord key;
    key.stage_mask = 0x11, key.stages[0] = {1, 2}, key.stages[4] = {3, 4};
    check("pipeline journal", bytes_of(encode_journal_header(7) + encode_record(key) + encode_record(key)), [](auto b) {
        std::vector<KeyRecord> out;
        const JournalRead r = decode_journal(b, 7, out);
        return r.header_ok && r.good <= b.size() && out.size() == 2;
    });
    Manifest made;
    made.programs.resize(2);
    made.programs[0][0][0] = 1, made.programs[0][4][15] = 2, made.programs[1][0][3] = 3;
    PipelineDesc drawn;
    drawn.color_nvn[0] = 0x25, drawn.depth_nvn = 0x3C, drawn.masks = 0xF, drawn.blend[0] = {5, 6, 5, 6, 1, 1};
    drawn.attribs[0] = {0x2E, 0, 0}, drawn.attribs[1] = {0x25, 1, 16};
    made.states = {drawn, PipelineDesc{}};
    made.draws = {{0, 0}, {1, 1}};
    check("pipeline manifest", bytes_of(encode_manifest(made)), [](auto b) {
        Manifest m;
        std::string error;
        if (!parse_manifest({reinterpret_cast<const char*>(b.data()), b.size()}, m, error)) return false;
        for (const auto& [program, state] : m.draws)
            if (program >= m.programs.size() || state >= m.states.size()) return false;
        return !m.draws.empty();
    });
#endif
#if defined(TOAD_TEST_SETTINGS)
    using namespace nx::settings;
    check("settings", bytes_of(settings_text(default_settings())), [](auto b) {
        Settings s;
        std::string error;
        if (!parse_settings(std::string(b.begin(), b.end()), s, error)) return false;
        // What was read can be written, and that read again: nothing out of range got in.
        Settings again;
        return parse_settings(settings_text(s), again, error) && settings_text(again) == settings_text(s);
    }, 3000);
#endif
    if (failures) return 1;
    std::puts("damage test: ok");
    return 0;
}
