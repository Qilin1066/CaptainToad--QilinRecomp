// The kit's qilin without game files: AES against the standards' vectors,
// and PFS0, NCA (XTS header, key area, ticket title key, CTR), BKTR, RomFS,
// CNMT, identify and extract on containers made here with made-up keys.
// Nothing here is a real key or a byte of the game: the title IDs and the
// 1.3.0 build ID are only the identifiers identify checks.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <system_error>
#include <vector>

#include "aes.hpp"
#include "game.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "run.hpp"
#include "switch_fs.hpp"

namespace fs = std::filesystem;
using namespace toad;
using Bytes = std::vector<uint8_t>;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

Bytes from_hex(std::string_view h) {
    Bytes out;
    for (size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<uint8_t>(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
    return out;
}

void put32(Bytes& b, size_t at, uint32_t v) {
    if (b.size() < at + 4) b.resize(at + 4);
    for (int i = 0; i < 4; ++i) b[at + size_t(i)] = static_cast<uint8_t>(v >> (8 * i));
}
void put64(Bytes& b, size_t at, uint64_t v) {
    put32(b, at, static_cast<uint32_t>(v));
    put32(b, at + 4, static_cast<uint32_t>(v >> 32));
}
void put16(Bytes& b, size_t at, uint16_t v) {
    if (b.size() < at + 2) b.resize(at + 2);
    b[at] = static_cast<uint8_t>(v);
    b[at + 1] = static_cast<uint8_t>(v >> 8);
}
void pad_to(Bytes& b, size_t align) { b.resize((b.size() + align - 1) / align * align); }
Bytes text(std::string_view s) { return Bytes(s.begin(), s.end()); }

// A deterministic made-up byte sequence (keys, file contents).
Bytes pattern(size_t n, uint32_t seed) {
    Bytes out(n);
    uint32_t x = seed * 2654435761u + 12345;
    for (auto& b : out) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        b = static_cast<uint8_t>(x);
    }
    return out;
}

void write_file(const fs::path& p, const Bytes& b) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::FILE* f = qilin::rt::open_file(p, "wb");
    if (!f) {
        check(false, "can't write " + qilin::utf8_path(p));
        return;
    }
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
}
Bytes read_file(const fs::path& p) {
    std::FILE* f = qilin::rt::open_file(p, "rb");
    if (!f) return {};
    Bytes b;
    uint8_t buf[65536];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) b.insert(b.end(), buf, buf + n);
    std::fclose(f);
    return b;
}

void set_env(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) unsetenv(name);
    else setenv(name, value.c_str(), 1);
#endif
}

// ---- builders ----

Bytes make_pfs0(const std::vector<std::pair<std::string, Bytes>>& files) {
    Bytes names, entries, data;
    for (const auto& [name, blob] : files) {
        const size_t e = entries.size();
        entries.resize(e + 0x18);
        put64(entries, e, data.size());
        put64(entries, e + 8, blob.size());
        put32(entries, e + 16, static_cast<uint32_t>(names.size()));
        names.insert(names.end(), name.begin(), name.end());
        names.push_back(0);
        data.insert(data.end(), blob.begin(), blob.end());
    }
    pad_to(names, 0x20);
    Bytes out = text("PFS0");
    put32(out, 4, static_cast<uint32_t>(files.size()));
    put32(out, 8, static_cast<uint32_t>(names.size()));
    put32(out, 12, 0);
    out.insert(out.end(), entries.begin(), entries.end());
    out.insert(out.end(), names.begin(), names.end());
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

// A RomFS: root with files[0..] at the top and in folder "d" those whose name starts "d/".
Bytes make_romfs(const std::vector<std::pair<std::string, Bytes>>& files) {
    Bytes dirs, fmeta, data;
    constexpr uint32_t kNone = 0xFFFFFFFF;
    // Root (0) and "d" (0x18).
    dirs.resize(0x18 + 0x1C);
    put32(dirs, 0, 0);
    put32(dirs, 4, kNone);
    put32(dirs, 8, 0x18);
    put32(dirs, 12, kNone);
    put32(dirs, 16, kNone);
    put32(dirs, 20, 0);
    put32(dirs, 0x18, 0);
    put32(dirs, 0x1C, kNone);
    put32(dirs, 0x20, kNone);
    put32(dirs, 0x24, kNone);
    put32(dirs, 0x28, kNone);
    put32(dirs, 0x2C, 1);
    dirs[0x30] = 'd';
    std::vector<size_t> root_files, d_files;
    std::vector<size_t> offsets;
    for (size_t i = 0; i < files.size(); ++i) {
        const auto& [name, blob] = files[i];
        const bool in_d = name.starts_with("d/");
        const std::string leaf = in_d ? name.substr(2) : name;
        const size_t at = fmeta.size();
        fmeta.resize(at + 0x20 + ((leaf.size() + 3) & ~size_t(3)));
        put32(fmeta, at, in_d ? 0x18 : 0);
        put32(fmeta, at + 4, kNone);
        put64(fmeta, at + 8, data.size());
        put64(fmeta, at + 16, blob.size());
        put32(fmeta, at + 24, kNone);
        put32(fmeta, at + 28, static_cast<uint32_t>(leaf.size()));
        std::memcpy(fmeta.data() + at + 0x20, leaf.data(), leaf.size());
        data.insert(data.end(), blob.begin(), blob.end());
        pad_to(data, 16);
        (in_d ? d_files : root_files).push_back(at);
    }
    auto link = [&](const std::vector<size_t>& list, size_t dir_at) {
        if (list.empty()) return;
        put32(dirs, dir_at + 12, static_cast<uint32_t>(list[0]));
        for (size_t i = 0; i + 1 < list.size(); ++i) put32(fmeta, list[i] + 4, static_cast<uint32_t>(list[i + 1]));
    };
    link(root_files, 0);
    link(d_files, 0x18);
    const uint64_t dm = 0x50, fm = dm + dirs.size();
    uint64_t data_off = (fm + fmeta.size() + 15) & ~uint64_t(15);
    Bytes out(0x50);
    put64(out, 0, 0x50);
    put64(out, 0x18, dm);
    put64(out, 0x20, dirs.size());
    put64(out, 0x38, fm);
    put64(out, 0x40, fmeta.size());
    put64(out, 0x48, data_off);
    out.insert(out.end(), dirs.begin(), dirs.end());
    out.insert(out.end(), fmeta.begin(), fmeta.end());
    out.resize(data_off);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

Bytes make_cnmt(uint64_t tid, uint32_t version, uint8_t type, uint64_t app_id) {
    Bytes b(0x30);
    put64(b, 0, tid);
    put32(b, 8, version);
    b[0xC] = type;
    put16(b, 0xE, 0x10);
    put16(b, 0x10, 0);
    put64(b, 0x20, app_id);
    return b;
}

struct TestKeys {
    Bytes header = pattern(32, 1);
    Bytes kaek = pattern(16, 2);
    Bytes titlekek = pattern(16, 3);
    nsp::KeySet set() const {
        nsp::KeySet k;
        k.set("header_key", header);
        k.set("key_area_key_application_00", kaek);
        k.set("titlekek_00", titlekek);
        return k;
    }
    std::string file_text() const {
        auto h = [](const Bytes& b) { return nsp::hex(b); };
        return std::string("# made up for the test\n") + "header_key" + " = " + h(header) + "\n" + "key_area_key_application_00" + " = " + h(kaek) +
               "\n" + "titlekek_00" + "=" + h(titlekek) + "\n";
    }
};

struct SectionSpec {
    uint8_t fs_type;   // 0 RomFS, 1 PFS0
    uint8_t enc_type;  // 1 none, 3 CTR, 4 BKTR
    Bytes payload;     // the section's plain bytes (for BKTR: already laid out, encrypted by `encrypt`)
    uint64_t inner_offset = 0;  // PFS0 / IVFC level-6 offset in the section
    uint64_t inner_size = 0;
    uint64_t ctr = 0;  // the section's counter (upper IV)
    std::function<void(Bytes& section, uint64_t abs_start, const nsp::Key16& key)> encrypt;  // BKTR's own
    std::function<void(Bytes& fs_header)> fill;  // more fs header fields
};

Bytes make_nca(const TestKeys& keys, nsp::ContentType type, uint64_t tid, std::vector<SectionSpec> sections, const nsp::Key16& content_key,
               const std::optional<nsp::RightsId>& rights) {
    Bytes header(0xC00);
    std::memcpy(header.data() + 0x200, "NCA3", 4);
    header[0x205] = static_cast<uint8_t>(type);
    header[0x206] = 0;
    header[0x207] = 0;
    put64(header, 0x210, tid);
    header[0x220] = 0;
    if (rights) std::memcpy(header.data() + 0x230, rights->data(), 16);
    std::array<uint8_t, 0x40> area{};
    std::memcpy(area.data() + 0x20, content_key.data(), 16);
    crypto::Aes128(std::span<const uint8_t, 16>(keys.kaek.data(), 16)).encrypt_ecb(area);
    std::memcpy(header.data() + 0x300, area.data(), area.size());
    Bytes body;
    uint64_t at = 0xC00;
    for (size_t i = 0; i < sections.size(); ++i) {
        SectionSpec& s = sections[i];
        Bytes data = s.payload;
        pad_to(data, 0x200);
        const size_t h = 0x400 + i * 0x200;
        put32(header, 0x240 + i * 0x10, static_cast<uint32_t>(at / 0x200));
        put32(header, 0x240 + i * 0x10 + 4, static_cast<uint32_t>((at + data.size()) / 0x200));
        header[h + 2] = s.fs_type;
        header[h + 3] = s.fs_type == 0 ? 3 : 2;
        header[h + 4] = s.enc_type;
        if (s.fs_type == 1) {
            put64(header, h + 0x40, s.inner_offset);
            put64(header, h + 0x48, s.inner_size);
        } else {
            std::memcpy(header.data() + h + 8, "IVFC", 4);
            put64(header, h + 0x90, s.inner_offset);
            put64(header, h + 0x98, s.inner_size);
        }
        put64(header, h + 0x140, s.ctr);
        Bytes fsh(header.begin() + static_cast<long>(h), header.begin() + static_cast<long>(h + 0x200));
        if (s.fill) {
            s.fill(fsh);
            std::memcpy(header.data() + h, fsh.data(), 0x200);
        }
        std::array<uint8_t, 8> upper{};
        for (size_t k = 0; k < 8; ++k) upper[k] = static_cast<uint8_t>(s.ctr >> (8 * (7 - k)));
        if (s.encrypt) {
            s.encrypt(data, at, content_key);
        } else if (s.enc_type == 3) {
            crypto::ctr_crypt(crypto::Aes128(content_key), crypto::ctr_counter(upper, at), data);
        }
        body.insert(body.end(), data.begin(), data.end());
        at += data.size();
    }
    crypto::xts_encrypt(std::span<const uint8_t, 32>(keys.header.data(), 32), header, 0);
    header.insert(header.end(), body.begin(), body.end());
    return header;
}

Bytes make_ticket(const nsp::RightsId& rights, const nsp::Key16& encrypted_title_key) {
    Bytes t(0x140 + 0x2C0);
    put32(t, 0, 0x10004);
    std::memcpy(t.data() + 0x140 + 0x40, encrypted_title_key.data(), 16);
    t[0x140 + 0x141] = 0;  // common
    std::memcpy(t.data() + 0x140 + 0x160, rights.data(), 16);
    return t;
}

Bytes fake_nso(std::string_view build_id_hex) {
    Bytes b(0x100);
    std::memcpy(b.data(), "NSO0", 4);
    const Bytes id = from_hex(build_id_hex);
    std::memcpy(b.data() + 0x40, id.data(), id.size());
    return b;
}

nsp::Key16 key16(uint32_t seed) {
    nsp::Key16 k{};
    const Bytes b = pattern(16, seed);
    std::memcpy(k.data(), b.data(), 16);
    return k;
}

// A bucket tree blob with one bucket.
Bytes bucket_tree(const Bytes& entries, uint32_t count, size_t entry_size, uint64_t total) {
    Bytes b(0x4000);
    put32(b, 4, 1);
    put64(b, 8, total);
    b.resize(0x8000);
    put32(b, 0x4000, 0);
    put32(b, 0x4004, count);
    put64(b, 0x4008, total);
    std::memcpy(b.data() + 0x4010, entries.data(), std::min(entries.size(), size_t(count) * entry_size));
    return b;
}

// ---- the tests ----

void test_aes() {
    const Bytes key = from_hex("000102030405060708090a0b0c0d0e0f");
    const Bytes pt = from_hex("00112233445566778899aabbccddeeff");
    crypto::Aes128 aes(std::span<const uint8_t, 16>(key.data(), 16));
    uint8_t out[16], back[16];
    aes.encrypt(pt.data(), out);
    check(Bytes(out, out + 16) == from_hex("69c4e0d86a7b0430d8cdb78070b4c55a"), "AES-128 FIPS-197 C.1");
    aes.decrypt(out, back);
    check(Bytes(back, back + 16) == pt, "AES-128 decrypt");

    // NIST SP 800-38A F.5.1: CTR, the counter's low bytes wrapping.
    const Bytes ck = from_hex("2b7e151628aed2a6abf7158809cf4f3c");
    Bytes data = from_hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    crypto::Block counter{};
    const Bytes ctr = from_hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    std::memcpy(counter.data(), ctr.data(), 16);
    crypto::ctr_crypt(crypto::Aes128(std::span<const uint8_t, 16>(ck.data(), 16)), counter, data);
    check(data == from_hex("874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff"), "AES-128-CTR SP 800-38A");

    // IEEE 1619 XTS vector 1 (zero keys, sector 0: the same tweak either byte order).
    Bytes xts(32, 0);
    const Bytes zero_key(32, 0);
    crypto::xts_encrypt(std::span<const uint8_t, 32>(zero_key.data(), 32), xts, 0, 32);
    check(xts == from_hex("917cf69ebd68b2ec9b9fe9a3eadda692cd43d2f59598ed858c02c2652fbf922e"), "AES-XTS IEEE 1619 vector 1");
    // Big-endian sector numbers: a round trip from sector 5, and sector 5 isn't sector 5 << 120.
    Bytes plain = pattern(0x400, 9), enc = plain, other = plain;
    const Bytes k32 = pattern(32, 10);
    crypto::xts_encrypt(std::span<const uint8_t, 32>(k32.data(), 32), enc, 5);
    Bytes dec = enc;
    crypto::xts_decrypt(std::span<const uint8_t, 32>(k32.data(), 32), dec, 5);
    check(dec == plain, "XTS round trip");
    crypto::xts_encrypt(std::span<const uint8_t, 32>(k32.data(), 32), other, uint64_t(5) << 56);
    check(other != enc, "XTS tweak is the big-endian sector number");
}

void test_pfs0_romfs() {
    const Bytes pfs = make_pfs0({{"main", Bytes(10, 'A')}, {"main.npdm", text("npdm")}, {"sdk", {}}});
    const nsp::MemoryStorage s(pfs);
    const auto es = nsp::parse_pfs0(s);
    check(es.size() == 3 && es[0].name == "main" && es[1].name == "main.npdm" && es[2].name == "sdk", "PFS0 names");
    check(es.size() == 3 && s.read(es[1].offset, es[1].size) == text("npdm"), "PFS0 data offset");

    const Bytes rom = make_romfs({{"a.txt", text("hello")}, {"d/b.bin", text("xyz")}, {"c.dat", pattern(40, 4)}});
    const nsp::MemoryStorage r(rom);
    std::map<std::string, Bytes> got;
    for (const auto& f : nsp::romfs_files(r)) got[f.path] = r.read(f.offset, f.size);
    check(got.size() == 3 && got["/a.txt"] == text("hello") && got["/d/b.bin"] == text("xyz") && got["/c.dat"] == pattern(40, 4), "RomFS walk");

    Bytes bad = rom;
    put32(bad, 0x50 + 12, 0x7FFFFFF0);  // root's first file far outside the table
    bool threw = false;
    try {
        (void)nsp::romfs_files(nsp::MemoryStorage(bad));
    } catch (const nsp::Error&) {
        threw = true;
    }
    check(threw, "a damaged RomFS is refused, not read past");
}

struct GameSet {
    fs::path folder;
    Bytes base_romfs, update_romfs, aoc_romfs;
    Bytes update_main;
};

// The base game, its 1.3.0 update (title key in a ticket, RomFS as a BKTR
// patch over the base's) and one add-on, as NSPs in `folder`.
GameSet make_game(const TestKeys& keys, const fs::path& folder, bool with_update = true, bool with_ticket = true) {
    GameSet g;
    g.folder = folder;
    // Base: ExeFS (an old main), RomFS at 0x200 in its section (IVFC levels before it).
    const nsp::Key16 base_key = key16(20);
    const Bytes base_exefs = make_pfs0({{"main", fake_nso("f87603933acaa161726e465373dd020c")}, {"sdk", Bytes(64, 1)}, {"main.npdm", Bytes(32, 2)}});
    g.base_romfs = make_romfs({{"a.txt", text("hello")}, {"d/b.bin", pattern(3000, 5)}, {"c.dat", pattern(5000, 6)}});
    Bytes base_romfs_section(0x200, 0);
    base_romfs_section.insert(base_romfs_section.end(), g.base_romfs.begin(), g.base_romfs.end());
    pad_to(base_romfs_section, 0x200);
    const Bytes base_program = make_nca(keys, nsp::ContentType::Program, kBaseTitleId,
                                        {{1, 3, base_exefs, 0, base_exefs.size(), 0x0102030405060708ull, {}, {}},
                                         {0, 3, base_romfs_section, 0x200, g.base_romfs.size(), 0x1112131415161718ull, {}, {}}},
                                        base_key, std::nullopt);
    const Bytes base_meta_pfs = make_pfs0({{"Application_01009bf0072d4000.cnmt", make_cnmt(kBaseTitleId, 0, 0x80, 0)}});
    const Bytes base_meta = make_nca(keys, nsp::ContentType::Meta, kBaseTitleId, {{1, 3, base_meta_pfs, 0, base_meta_pfs.size(), 7, {}, {}}}, key16(21),
                                     std::nullopt);
    write_file(folder / "Captain Toad [01009BF0072D4000][v0].nsp", make_pfs0({{"aa.nca", base_program}, {"bb.cnmt.nca", base_meta}}));

    if (with_update) {
        // Update: RomFS = the base's with c.dat's bytes replaced (same size),
        // so the tail comes from the patch, in two subsections.
        g.update_romfs = g.base_romfs;
        const Bytes new_tail = pattern(5000, 7);
        // c.dat is the last file: its data is the image's last 5000 bytes (+pad).
        const size_t c_off = g.update_romfs.size() - ((5000 + 15) & ~size_t(15));
        std::memcpy(g.update_romfs.data() + c_off, new_tail.data(), new_tail.size());
        Bytes virtual_section(0x200, 0);
        virtual_section.insert(virtual_section.end(), g.update_romfs.begin(), g.update_romfs.end());
        const uint64_t split = 0x200 + c_off;  // virtual offset where the patch's data begins
        const uint64_t vsize = virtual_section.size();
        Bytes patch_data(virtual_section.begin() + static_cast<long>(split), virtual_section.end());
        pad_to(patch_data, 0x10);
        const uint64_t half = (patch_data.size() / 2) & ~uint64_t(15);
        Bytes rel(2 * 0x14);
        put64(rel, 0, 0);
        put64(rel, 8, 0);
        put32(rel, 16, 0);
        put64(rel, 0x14, split);
        put64(rel, 0x14 + 8, 0);
        put32(rel, 0x14 + 16, 1);
        Bytes sub(2 * 0x10);
        put64(sub, 0, 0);
        put32(sub, 12, 1);
        put64(sub, 0x10, half);
        put32(sub, 0x10 + 12, 2);
        const Bytes rel_blob = bucket_tree(rel, 2, 0x14, vsize);
        const Bytes sub_blob = bucket_tree(sub, 2, 0x10, patch_data.size());
        Bytes section = patch_data;
        const uint64_t r_off = section.size();
        section.insert(section.end(), rel_blob.begin(), rel_blob.end());
        const uint64_t s_off = section.size();
        section.insert(section.end(), sub_blob.begin(), sub_blob.end());
        constexpr uint64_t ctr = 0xA1A2A3A4B1B2B3B4ull;
        const Bytes update_main = fake_nso(kMainBuildId);
        g.update_main = update_main;
        const Bytes update_exefs = make_pfs0({{"main", update_main}, {"sdk", Bytes(80, 3)}, {"main.npdm", Bytes(32, 4)}, {"rtld", Bytes(16, 5)}});
        const nsp::Key16 title_key = key16(30);
        nsp::RightsId rights{};
        const Bytes rid = from_hex("01009bf0072d48000000000000000003");
        std::memcpy(rights.data(), rid.data(), 16);
        SectionSpec romfs{0, 4, section, 0x200, g.update_romfs.size(), ctr, {}, {}};
        romfs.fill = [&](Bytes& h) {
            put64(h, 0x100, r_off);
            put64(h, 0x108, rel_blob.size());
            std::memcpy(h.data() + 0x110, "BKTR", 4);
            put64(h, 0x120, s_off);
            put64(h, 0x128, sub_blob.size());
            std::memcpy(h.data() + 0x130, "BKTR", 4);
        };
        romfs.encrypt = [&](Bytes& data, uint64_t abs, const nsp::Key16& key) {
            const crypto::Aes128 aes(key);
            std::array<uint8_t, 8> upper{};
            for (size_t k = 0; k < 8; ++k) upper[k] = static_cast<uint8_t>(ctr >> (8 * (7 - k)));
            // Patch data: two generations; the tables: the section's own counter.
            auto gen_upper = [&](uint32_t gen) {
                auto u = upper;
                for (int i = 0; i < 4; ++i) u[static_cast<size_t>(4 + i)] = static_cast<uint8_t>(gen >> (24 - 8 * i));
                return u;
            };
            std::span<uint8_t> all(data);
            crypto::ctr_crypt(aes, crypto::ctr_counter(gen_upper(1), abs), all.subspan(0, half));
            crypto::ctr_crypt(aes, crypto::ctr_counter(gen_upper(2), abs + half), all.subspan(half, r_off - half));
            crypto::ctr_crypt(aes, crypto::ctr_counter(upper, abs + r_off), all.subspan(r_off));
        };
        const Bytes update_program = make_nca(keys, nsp::ContentType::Program, kBaseTitleId,
                                              {{1, 3, update_exefs, 0, update_exefs.size(), 0x2122232425262728ull, {}, {}}, romfs}, title_key, rights);
        const Bytes update_meta_pfs = make_pfs0({{"Patch_01009bf0072d4800.cnmt", make_cnmt(kUpdateTitleId, kUpdateVersion, 0x81, kBaseTitleId)}});
        const Bytes update_meta = make_nca(keys, nsp::ContentType::Meta, kUpdateTitleId, {{1, 3, update_meta_pfs, 0, update_meta_pfs.size(), 9, {}, {}}},
                                           key16(31), std::nullopt);
        nsp::Key16 enc_title_key = title_key;
        crypto::Aes128(std::span<const uint8_t, 16>(keys.titlekek.data(), 16)).encrypt_ecb(enc_title_key);
        std::vector<std::pair<std::string, Bytes>> files{{"cc.nca", update_program}, {"dd.cnmt.nca", update_meta}};
        if (with_ticket) files.emplace_back("01009bf0072d48000000000000000003.tik", make_ticket(rights, enc_title_key));
        fs::create_directories(folder / "update");
        write_file(folder / "update" / "Captain Toad [01009BF0072D4800][v196608].nsp", make_pfs0(files));
    }

    // One add-on: a data NCA's RomFS.
    g.aoc_romfs = make_romfs({{"Stage.txt", text("bonus")}});
    const Bytes aoc_data = make_nca(keys, nsp::ContentType::Data, kBaseTitleId + 0x1001, {{0, 3, g.aoc_romfs, 0, g.aoc_romfs.size(), 11, {}, {}}},
                                    key16(40), std::nullopt);
    const Bytes aoc_meta_pfs = make_pfs0({{"AddOnContent_01009bf0072d5001.cnmt", make_cnmt(kBaseTitleId + 0x1001, 65536, 0x82, kBaseTitleId)}});
    const Bytes aoc_meta = make_nca(keys, nsp::ContentType::Meta, kBaseTitleId + 0x1001, {{1, 3, aoc_meta_pfs, 0, aoc_meta_pfs.size(), 12, {}, {}}},
                                    key16(41), std::nullopt);
    write_file(folder / "DLC.nsp", make_pfs0({{"ee.nca", aoc_data}, {"ff.cnmt.nca", aoc_meta}}));
    return g;
}

void test_nca(const TestKeys& keys, const fs::path& tmp) {
    const GameSet g = make_game(keys, tmp / "nca");
    const nsp::KeySet set = keys.set();
    const nsp::Nsp base(g.folder / "Captain Toad [01009BF0072D4000][v0].nsp", set);
    const nsp::Nsp update(g.folder / "update" / "Captain Toad [01009BF0072D4800][v196608].nsp", set);
    const auto bm = base.meta(), um = update.meta();
    check(bm.title_id == kBaseTitleId && bm.type == 0x80 && bm.version == 0, "base content meta");
    check(um.title_id == kUpdateTitleId && um.type == 0x81 && um.version == kUpdateVersion && um.application_id == kBaseTitleId, "update content meta");
    const nsp::Nca* program = update.find(nsp::ContentType::Program);
    check(program && program->has_rights_id(), "update program with a rights ID");
    if (!program) return;
    const nsp::Nca* base_program = base.find(nsp::ContentType::Program);
    const auto romfs = program->romfs_data(*program->first_section(0), base_program);
    check(romfs->read(0, g.update_romfs.size()) == g.update_romfs, "BKTR patch RomFS = base + patch, both generations");
    check(base_program->romfs_data(*base_program->first_section(0), nullptr)->read(0, g.base_romfs.size()) == g.base_romfs, "base RomFS (CTR, offset)");
    bool needs_base = false;
    try {
        (void)program->romfs_data(*program->first_section(0), nullptr)->read(0, g.update_romfs.size());
    } catch (const nsp::Error&) {
        needs_base = true;
    }
    check(needs_base, "a patch RomFS without the base game says so");

    // A wrong header key: refused with a message that names no key bytes.
    nsp::KeySet wrong = set;
    wrong.set("header_key", pattern(32, 99));
    std::string message;
    try {
        const nsp::Nsp bad(g.folder / "DLC.nsp", wrong);
    } catch (const nsp::Error& e) {
        message = e.what();
    }
    check(message.find("header_key") != std::string::npos, "wrong header key: " + message);
    for (const Bytes* k : {&keys.header, &keys.kaek, &keys.titlekek})
        check(message.find(nsp::hex(*k).substr(0, 16)) == std::string::npos, "error messages carry no key bytes");
}

void test_identify_extract(const TestKeys& keys, const fs::path& tmp) {
    // Keys only where the test puts them: no home folder, no emulator's.
    for (const char* v : {"QILIN_SWITCH_KEYS", "HOME", "USERPROFILE", "APPDATA", "XDG_DATA_HOME", "XDG_CONFIG_HOME"})
        set_env(v, qilin::utf8_path(tmp / "nowhere"));
    set_env("QILIN_SWITCH_KEYS", "");
    const fs::path folder = tmp / u8"ゲーム files";
    const GameSet g = make_game(keys, folder);

    Identity i = identify(folder, kBuildName, {});
    check(i.code == 2 && !i.ok && i.message.find("prod.keys") != std::string::npos, "no keys: exit 2 saying where to put them: " + i.message);

    write_file(folder / "keys" / "prod.keys", text(keys.file_text()));
    i = identify(folder, kBuildName, {});
    check(i.code == 0 && i.ok && i.version == "1.3.0" && i.message.find("1 add-on") != std::string::npos, "identify NSPs: " + i.message);
    check(to_json(i).starts_with("{\"ok\": true, \"title\": \"Captain Toad: Treasure Tracker\""), "identify JSON");
    check(identify(folder, "Another Game (USA)", {}).code == 2, "an unknown --build");

    const fs::path out = tmp / "work" / "game";
    std::string error;
    std::vector<std::string> said;
    int code = extract(folder, out, {}, [&](const std::string& s) { said.push_back(s); }, error);
    check(code == 0, "extract: " + error);
    check(read_file(out / "exefs" / "main") == g.update_main, "extracted ExeFS main is the update's");
    check(read_file(out / "romfs" / "c.dat") == pattern(5000, 7), "extracted RomFS has the update's file");
    check(read_file(out / "romfs" / "d" / "b.bin") == pattern(3000, 5), "extracted RomFS keeps the base's file");
    check(read_file(out / "aoc" / "01009BF0072D5001" / "Stage.txt") == text("bonus"), "extracted add-on content");
    const auto layout = read_layout(out, error);
    check(layout && layout->aoc.size() == 1 && layout->aoc[0].first == kBaseTitleId + 0x1001 &&
              fs::equivalent(layout->romfs, out / "romfs"),
          "layout.txt");
    // Nothing written holds a key.
    for (const auto& e : fs::recursive_directory_iterator(out)) {
        if (!e.is_regular_file()) continue;
        const Bytes b = read_file(e.path());
        const std::string s(b.begin(), b.end());
        for (const Bytes* k : {&keys.header, &keys.kaek, &keys.titlekek})
            check(s.find(nsp::hex(*k)) == std::string::npos && std::search(b.begin(), b.end(), k->begin(), k->end()) == b.end(),
                  "no key in " + qilin::utf8_path(e.path()));
    }
    said.clear();
    code = extract(folder, out, {}, [&](const std::string& s) { said.push_back(s); }, error);
    check(code == 0 && said.size() == 1 && said[0].find("already") != std::string::npos, "a second extract is skipped");
    // What it made gone (a folder deleted, a file a virus scanner took): extracted again, not "already".
    fs::remove_all(out / "romfs");
    said.clear();
    code = extract(folder, out, {}, [&](const std::string& s) { said.push_back(s); }, error);
    check(code == 0 && said.size() > 1 && read_file(out / "romfs" / "c.dat") == pattern(5000, 7),
          "an extraction whose romfs was deleted is done again: " + error);
    // Another, unreadable NSP in the folder (a partial download, another game's): the game is still found.
    write_file(folder / "Partial.nsp", Bytes{'P', 'F', 'S', '0', 9, 9});
    i = identify(folder, kBuildName, {});
    check(i.code == 0 && i.ok, "an unreadable NSP beside the game's doesn't stop identify: " + i.message);
    fs::remove(folder / "Partial.nsp");
    // layout.txt written by hand, as the README shows: a BOM, no blanks around '=', paths relative to its folder.
    {
        const fs::path hand = tmp / "hand-layout";
        write_file(hand / "layout.txt", text("\xEF\xBB\xBF# mine\r\nexefs=exefs\r  romfs   =  data/romfs  \n"));
        const auto l = read_layout(hand, error);
        check(l && l->exefs == hand / "exefs" && l->romfs == hand / "data" / "romfs", "a hand-written layout.txt: " + error);
        write_file(hand / "layout.txt", text("exefs=exefs\nromfs=\" romfs #2\" # comment with \"quotes\"\n"
                                             "aoc.01009BF0072D5001=old\naoc.0x01009bf0072d5001=new\n"));
        const auto quoted = read_layout(hand, error);
        check(quoted && quoted->romfs == hand / " romfs #2" && quoted->aoc.size() == 1 &&
                  quoted->aoc[0].second == hand / "new" && error.empty(),
              "the tool preserves quoted paths and uses the last path for each add-on");
        write_file(hand / "layout.txt", text("exefs=exefs\nromfs=romfs\naoc.0=missing\n"));
        check(!read_layout(hand, error) && error == "layout.txt line 3: bad title id",
              "the tool reports an invalid add-on ID on the same line as the runtime");
        fs::remove(hand / "layout.txt");
        fs::create_directory(hand / "layout.txt");
        check(!read_layout(hand, error) && fs::is_directory(hand / "layout.txt"),
              "a directory cannot be opened as a layout file");
    }
    // --keys naming a folder with no prod.keys: said, not keys taken from elsewhere.
    fs::create_directories(tmp / "no-keys-here");
    Options named;
    named.keys = tmp / "no-keys-here";
    i = identify(folder, kBuildName, named);
    check(i.code == 2 && i.message.find("--keys") != std::string::npos, "--keys without prod.keys: " + i.message);

    // An extraction that stops part way (here an add-on whose data isn't in its NSP, found after the ExeFS and the
    // RomFS are written) says why and leaves nothing of itself behind in the work folder.
    {
        const GameSet broken = make_game(keys, tmp / "broken");
        write_file(broken.folder / "prod.keys", text(keys.file_text()));
        const Bytes meta_pfs = make_pfs0({{"AddOnContent_01009bf0072d5001.cnmt", make_cnmt(kBaseTitleId + 0x1001, 65536, 0x82, kBaseTitleId)}});
        const Bytes meta = make_nca(keys, nsp::ContentType::Meta, kBaseTitleId + 0x1001, {{1, 3, meta_pfs, 0, meta_pfs.size(), 12, {}, {}}},
                                    key16(41), std::nullopt);
        write_file(broken.folder / "DLC.nsp", make_pfs0({{"ff.cnmt.nca", meta}}));
        const fs::path broken_out = tmp / "work-broken" / "game";
        error.clear();
        code = extract(broken.folder, broken_out, {}, [](const std::string&) {}, error);
        check(code == 2 && error.find("add-on") != std::string::npos, "a failed extract says why: " + error);
        check(!fs::exists(broken_out / "extract.part") && !fs::exists(broken_out / "layout.txt") &&
                  !fs::exists(broken_out / "extract-stamp.txt"),
              "a failed extract leaves no extract.part, layout.txt or stamp");
    }

    // The update missing: exit 3. Its ticket missing (no title.keys): exit 2.
    const GameSet only_base = make_game(keys, tmp / "base-only", false);
    write_file(only_base.folder / "prod.keys", text(keys.file_text()));
    i = identify(only_base.folder, kBuildName, {});
    check(i.code == 3 && i.message.find("1.3.0 update") != std::string::npos, "no update: exit 3: " + i.message);
    const GameSet no_ticket = make_game(keys, tmp / "no-ticket", true, false);
    write_file(no_ticket.folder / "prod.keys", text(keys.file_text()));
    i = identify(no_ticket.folder, kBuildName, {});
    check(i.code == 2 && i.message.find("title key") != std::string::npos, "no title key: exit 2: " + i.message);
    // ...and with title.keys beside prod.keys it's fine.
    nsp::Key16 enc = key16(30);
    crypto::Aes128(std::span<const uint8_t, 16>(keys.titlekek.data(), 16)).encrypt_ecb(enc);
    write_file(no_ticket.folder / "title.keys", text("01009bf0072d48000000000000000003 = " + nsp::hex(enc) + "\n"));
    check(identify(no_ticket.folder, kBuildName, {}).code == 0, "title key from title.keys");
    // title.keys in the keys folder while prod.keys is beside the NSPs, and a prod.keys saved with a BOM.
    fs::create_directories(no_ticket.folder / "keys");
    fs::rename(no_ticket.folder / "title.keys", no_ticket.folder / "keys" / "title.keys");
    write_file(no_ticket.folder / "prod.keys", text("\xEF\xBB\xBF" + keys.file_text().substr(keys.file_text().find('\n') + 1)));
    i = identify(no_ticket.folder, kBuildName, {});
    check(i.code == 0, "title.keys apart from prod.keys, prod.keys with a BOM: " + i.message);

    // An extracted folder: the right main, then another.
    const fs::path ex = tmp / "extracted";
    write_file(ex / "exefs" / "main", fake_nso(kMainBuildId));
    write_file(ex / "exefs" / "sdk", Bytes(16, 1));
    write_file(ex / "romfs" / "a.txt", text("x"));
    write_file(ex / "aoc" / "01009BF0072D5002" / "romfs" / "b.txt", text("y"));
    i = identify(ex, kBuildName, {});
    check(i.code == 0 && i.message.find("extracted") != std::string::npos, "identify an extracted folder: " + i.message);
    code = extract(ex, tmp / "work2" / "game", {}, [](const std::string&) {}, error);
    const auto l2 = read_layout(tmp / "work2" / "game", error);
    check(code == 0 && l2 && fs::equivalent(l2->exefs, ex / "exefs") && l2->aoc.size() == 1, "an extracted folder's layout.txt names it");
    i = identify(ex / "exefs" / "", kBuildName, {});
    check(i.ok && i.message.find("1 add-on content pack") != std::string::npos, "an ExeFS folder uses its sibling RomFS and add-on content");
    write_file(ex / "exefs" / "main", fake_nso("f87603933acaa161726e465373dd020c"));
    i = identify(ex, kBuildName, {});
    check(i.code == 3 && i.message.find("1.3.0") != std::string::npos, "the base game's ExeFS: exit 3: " + i.message);

    const fs::path collection = tmp / "versioned files", version = collection / "v196608";
    write_file(collection / "v0" / "exefs" / "main", fake_nso("f87603933acaa161726e465373dd020c"));
    write_file(collection / "v0" / "romfs" / "base.txt", text("base"));
    write_file(collection / "exefs" / "main", fake_nso("f87603933acaa161726e465373dd020c"));
    write_file(version / "exefs" / "main", fake_nso(kMainBuildId));
    write_file(version / "exefs" / "sdk", Bytes(16, 1));
    check(!identify(collection, kBuildName, {}).ok, "an update without its own RomFS does not use the base RomFS");
    write_file(version / "romfs" / "updated.txt", text("updated"));
    write_file(collection / "aoc" / "01009BF0072D5001" / "one.txt", text("shared"));
    write_file(collection / "aoc" / "01009BF0072D5002" / "old.txt", text("shared"));
    write_file(version / "aoc" / "01009BF0072D5002" / "romfs" / "two.txt", text("local"));
    i = identify(collection, kBuildName, {});
    check(i.ok && i.message.find("2 add-on content packs") != std::string::npos, "the collection selects the verified build and both add-ons");
    const fs::path collection_work = tmp / "work collection";
    code = extract(collection, collection_work, {}, [](const std::string&) {}, error);
    const auto collected = read_layout(collection_work, error);
    check(code == 0 && collected && fs::equivalent(collected->exefs, version / "exefs") &&
              fs::equivalent(collected->romfs, version / "romfs") && collected->aoc.size() == 2 &&
              fs::equivalent(collected->aoc[0].second, collection / "aoc" / "01009BF0072D5001") &&
              fs::equivalent(collected->aoc[1].second, version / "aoc" / "01009BF0072D5002" / "romfs"),
          "layout.txt points to the selected build and prefers its own copy of an add-on");
    const fs::path second = collection / "update copy";
    write_file(second / "exefs" / "main", fake_nso(kMainBuildId));
    write_file(second / "exefs" / "sdk", Bytes(16, 1));
    write_file(second / "romfs" / "updated.txt", text("another copy"));
    i = identify(collection, kBuildName, {});
    check(!i.ok && i.message.find("more than one extracted") != std::string::npos &&
              i.message.find("update copy") != std::string::npos && i.message.find("v196608") != std::string::npos,
          "a collection with two matching builds asks for a specific folder");

    // Another game's NSP: named by its title ID and version, exit 3.
    {
        const fs::path other = tmp / "other-game";
        write_file(other / "prod.keys", text(keys.file_text()));
        const Bytes meta_pfs = make_pfs0({{"Application_0100000000010000.cnmt", make_cnmt(0x0100000000010000ull, 0, 0x80, 0)}});
        const Bytes meta = make_nca(keys, nsp::ContentType::Meta, 0x0100000000010000ull, {{1, 3, meta_pfs, 0, meta_pfs.size(), 12, {}, {}}},
                                    key16(42), std::nullopt);
        write_file(other / "Other.nsp", make_pfs0({{"ee.cnmt.nca", meta}}));
        i = identify(other, kBuildName, {});
        check(i.code == 3 && i.id == "0100000000010000" && i.message.find("title 0100000000010000 version 1.0.0") != std::string::npos,
              "another game's NSP: exit 3 naming it: " + i.message);
    }

    // A file, a missing path, an empty folder.
    write_file(tmp / u8"ü.bin", Bytes{1, 2});
    check(identify(tmp / u8"ü.bin", kBuildName, {}).code == 2, "a file: exit 2");
    write_file(tmp / "Game.NSP", Bytes{1, 2});
    i = identify(tmp / "Game.NSP", kBuildName, {});
    check(i.code == 2 && i.message.find("one NSP file, not a folder") != std::string::npos, "one NSP chosen: exit 2: " + i.message);
    write_file(tmp / "cart" / "Game.xci", Bytes{1, 2});
    i = identify(tmp / "cart" / "Game.xci", kBuildName, {});
    check(i.code == 2 && i.message.find("(XCI)") != std::string::npos, "an XCI chosen: exit 2: " + i.message);
    i = identify(tmp / "cart", kBuildName, {});
    check(i.code == 2 && i.message.find("cartridge image (XCI)") != std::string::npos, "a folder of XCI: exit 2: " + i.message);
    check(identify(tmp / "missing", kBuildName, {}).code == 2, "missing: exit 2");
    fs::create_directories(tmp / "empty");
    check(identify(tmp / "empty", kBuildName, {}).code == 2, "an empty folder: exit 2");
}

void test_quoting() {
    check(quote_windows_argument(L"plain") == L"plain", "quote: plain");
    check(quote_windows_argument(L"a b") == L"\"a b\"", "quote: space");
    check(quote_windows_argument(L"C:\\dir with space\\") == L"\"C:\\dir with space\\\\\"", "quote: trailing backslash");
    check(quote_windows_argument(L"say \"hi\"") == L"\"say \\\"hi\\\"\"", "quote: quotes");
    check(quote_windows_argument(L"") == L"\"\"", "quote: empty");
}

}  // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / ("qilin_test_" + std::to_string(std::rand()) + std::to_string(reinterpret_cast<uintptr_t>(&failures) & 0xFFFF));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);
    try {
        const TestKeys keys;
        test_aes();
        test_pfs0_romfs();
        test_nca(keys, tmp);
        test_identify_extract(keys, tmp);
        test_quoting();
    } catch (const std::exception& e) {
        check(false, std::string("exception: ") + e.what());
    }
    fs::remove_all(tmp, ec);
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("qilin_test: all checks passed");
    return 0;
}
