// The shader pack reader on packs built here in the layout tools/gpu/shader_xlate/Pack.cs writes, SHA-256 on the
// FIPS 180-4 examples, lookup through a control section and a code block, and refusal of damaged packs.
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <thread>
#include <vector>

#include "check.hpp"
#include "nx/gpu/shader.hpp"
#include "sha256.hpp"

using namespace nx::gpu;

namespace {

std::string hex(std::span<const uint8_t> b) {
    std::string s;
    for (uint8_t x : b) {
        char t[3];
        std::snprintf(t, sizeof t, "%02x", x);
        s += t;
    }
    return s;
}

void put32(std::vector<uint8_t>& out, uint32_t v) { out.insert(out.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); }
void put64(std::vector<uint8_t>& out, uint64_t v) { out.insert(out.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8); }

// A fragment program: one uniform buffer (c[3]), one storage buffer, two textures, SPIR-V of `spv_words` words.
std::vector<uint32_t> record(uint32_t tag, uint32_t spv_words) {
    std::vector<uint32_t> w = {4 /* fragment */, kUsesFragCoord, 0, 0, 0, 0, 0xF, 0, 0x3, 0x1,
                               0b0100, 0, 0b10, 0, 0x100, 0x40, 2, 1, 2, 0, spv_words};
    for (uint32_t k : {0u, 3u}) w.insert(w.end(), {kUniformSet, kUniformBindingsPerStage + 1 + k, k, 0});
    w.insert(w.end(), {kStorageSet, kStorageBindingsPerStage, 0, 0, 0x210 / 4, 1});  // (in words, as the pack has it)
    w.insert(w.end(), {kTextureSet, 128, kSampler2D, 0, 2, 8, 1, 0});
    w.insert(w.end(), {kTextureSet, 129, kSampler2D | kSamplerArray | kSamplerShadow, 0, 2, 10, 1, 0});
    w.push_back(0x07230203);
    for (uint32_t k = 1; k < spv_words; k++) w.push_back(tag + k);
    return w;
}

std::vector<uint8_t> pack(const std::map<ShaderKey, std::vector<uint32_t>>& records) {
    std::vector<uint8_t> out = {'T', 'O', 'A', 'D', 'S', 'P', 'V', '1'};
    put32(out, 1);
    put32(out, uint32_t(records.size()));
    put64(out, 0);  // index offset, below
    std::vector<std::pair<uint64_t, uint32_t>> where;
    for (const auto& [key, words] : records) {
        while (out.size() % 8) out.push_back(0);
        where.emplace_back(out.size(), uint32_t(words.size() * 4));
        out.insert(out.end(), reinterpret_cast<const uint8_t*>(words.data()),
                   reinterpret_cast<const uint8_t*>(words.data() + words.size()));
    }
    while (out.size() % 8) out.push_back(0);
    const uint64_t index = out.size();
    std::memcpy(out.data() + 16, &index, 8);
    size_t k = 0;
    for (const auto& [key, words] : records) {
        out.insert(out.end(), key.begin(), key.end());
        put64(out, where[k].first);
        put32(out, where[k].second);
        put32(out, 0);
        k++;
    }
    return out;
}

// A compute program with four images at bindings 0..3, all without the translator's store flag but the last: an atomic on
// the first, one on the second through an access chain (an array), a plain load's image and a stored one.
std::vector<uint32_t> atomic_record(bool followed) {
    const uint32_t first = binding_slot(Stage::compute) * kImageBindingsPerStage;
    std::vector<uint32_t> spv = {0x07230203, 0x10500, 0, 40, 0};
    const auto op = [&](uint32_t code, std::initializer_list<uint32_t> operands) {
        spv.push_back(uint32_t(operands.size() + 1) << 16 | code);
        spv.insert(spv.end(), operands);
    };
    for (uint32_t k = 0; k < 4; ++k) {
        op(71, {10 + k, 34, kImageSet});              // OpDecorate DescriptorSet
        if (k || followed) op(71, {10 + k, 33, first + k});  // OpDecorate Binding
    }
    op(60, {1, 20, 10, 30, 31});  // OpImageTexelPointer
    op(65, {2, 21, 11, 32});      // OpAccessChain
    op(60, {1, 22, 21, 30, 31});
    std::vector<uint32_t> w(21);
    w[0] = uint32_t(Stage::compute);
    w[2] = w[3] = w[4] = 1;
    w[19] = 4, w[20] = uint32_t(spv.size());
    for (uint32_t k = 0; k < 4; ++k)
        w.insert(w.end(), {kImageSet, first + k, kSampler2D, 0, 2, 8 + k, k == 1 ? 2u : 1u, k == 3 ? kImageStore : 1u << 11});
    w.insert(w.end(), spv.begin(), spv.end());
    return w;
}

void test_atomic_images() {
    const ShaderKey known{1}, unknown{2};
    const auto bytes = pack({{known, atomic_record(true)}, {unknown, atomic_record(false)}});
    const auto right = [&](const ShaderPack& p) {
        const auto a = p.find(known), b = p.find(unknown);
        CHECK(a && b);
        if (!a || !b) return;
        const auto images = (*a)->images;
        CHECK(images.size() == 4 && (images[0].flags & kImageStore) && (images[1].flags & kImageStore));
        CHECK(images[2].flags == 1u << 11 && images[3].flags == kImageStore);  // (only read: still so)
        CHECK(images[0].flags == (kImageStore | 1u << 11));
        for (const auto& image : (*b)->images) CHECK(image.flags & kImageStore);  // (which one it is can't be told: all)
    };
    const auto whole = ShaderPack::from_bytes(bytes);
    CHECK(whole.has_value());
    if (whole) right(*whole);
    // The next start doesn't read the code: it has to be told.
    const auto directory = std::filesystem::temp_directory_path() / ("toad-atomic-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    CHECK(std::filesystem::create_directory(directory));
    const auto path = directory / "shaders.pack", kept = directory / "kept";
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    {
        const auto first = ShaderPack::open(path, kept, [](const ShaderInfo& i) { i.kept_hash.set(1, 1); });
        CHECK(first.has_value());
        if (first) {
            right(*first);
            CHECK(first->keep());
        }
        const auto second = ShaderPack::open(path, kept);
        CHECK(second && second->from_kept());
        if (second) {
            right(*second);
            CHECK((*second->find(known))->late);
        }
    }
    std::filesystem::remove(path);
    std::filesystem::remove(kept);
    std::filesystem::remove(directory);
}

}  // namespace

int main(int argc, char** argv) {
    // FIPS 180-4 / NIST examples: "", "abc", and the two-block 448-bit message; plus a 1 MiB run.
    CHECK(hex(sha256({})) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string abc = "abc", two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(hex(sha256({reinterpret_cast<const uint8_t*>(abc.data()), abc.size()})) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hex(sha256({reinterpret_cast<const uint8_t*>(two.data()), two.size()})) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    std::vector<uint8_t> million(1000000, 'a');
    CHECK(hex(sha256(million)) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    Sha256 pieces;  // of every size around a chunk's
    for (size_t at = 0, n = 0; at < std::size(million); at += n, n = (n + 1) % 200)
        pieces.update(std::span<const uint8_t>(million).subspan(at, std::min(n, std::size(million) - at)));
    CHECK(pieces.finish() == sha256(million));
    for (size_t n = 0; n < 400; ++n) {  // the processor's own instructions, where it has them, against the plain rounds
        std::vector<uint8_t> some(n);
        for (size_t k = 0; k < n; ++k) some[k] = uint8_t(k * 37 + n * 101 + (k >> 3));
        Sha256 plain(true);
        plain.update(some);
        CHECK(plain.finish() == sha256(some));
    }
    for (size_t n : {55u, 56u, 63u, 64u, 119u, 120u}) {  // the padding boundaries: no crash, distinct digests
        std::vector<uint8_t> a(n, 1), b(n, 1);
        b.back() = 2;
        CHECK(sha256(a) != sha256(b));
    }

    test_atomic_images();

    // A code block and its control section: the key is SHA-256 of the code block, cut to 16 bytes.
    std::vector<uint8_t> code(0x200);
    for (size_t i = 0; i < code.size(); i++) code[i] = uint8_t(i * 7);
    std::vector<uint8_t> control(kControlSectionMin, 0);
    const uint32_t magic = 0x98761234, size = uint32_t(code.size());
    std::memcpy(control.data(), &magic, 4);
    std::memcpy(control.data() + 0x704, &size, 4);
    CHECK(code_block_size(control.data()) == 0x200);
    const ShaderKey key = shader_key(code);
    CHECK(to_hex(key) == hex(sha256(code)).substr(0, 32));

    std::map<ShaderKey, std::vector<uint32_t>> records;
    records[key] = record(100, 40);
    for (uint8_t k = 0; k < 20; k++) {
        ShaderKey other{};
        other[0] = k;
        other[15] = 0x5a;
        records[other] = record(1000u * k, 5u + k);
    }
    const std::vector<uint8_t> bytes = pack(records);

    auto p = ShaderPack::from_bytes(bytes);
    CHECK(p.has_value());
    if (p) {
        CHECK(p->size() == 21);
        const auto keys = p->keys();
        CHECK(keys.size() == 21 && std::is_sorted(keys.begin(), keys.end()));
        std::optional<ShaderKey> looked_up;
        auto r = translate_shader(*p, control, code, &looked_up);
        CHECK(r.has_value());
        CHECK(looked_up == key);
        if (r) {
            const ShaderInfo& i = **r;
            CHECK(i.stage == Stage::fragment && binding_slot(i.stage) == 1);
            CHECK(i.flags == kUsesFragCoord && i.fragment_output_map == 0xF);
            CHECK(i.input_mask == 3 && i.input_type(0) == NumericType::float_ && i.input_type(1) == NumericType::sint);
            CHECK(i.output_type(0) == NumericType::uint);
            CHECK(i.constant_offset == 0x100 && i.constant_size == 0x40);
            CHECK(i.uniform_buffers.size() == 2 && i.uniform_buffers[1].slot == 3);
            CHECK(i.storage_buffers.size() == 1 && i.storage_buffers[0].address_offset == 0x210);
            CHECK(i.textures.size() == 2 && i.images.empty());
            CHECK(i.textures[1].handle_word == 10 && (i.textures[1].sampler_type & kSamplerShadow));
            CHECK(i.spirv.size() == 40 && i.spirv[0] == 0x07230203 && i.spirv[39] == 139);
            // The second lookup returns the same record.
            CHECK(*translate_shader(*p, control, code) == *r);
        }
        ShaderKey other{};
        other[0] = 19;
        other[15] = 0x5a;
        auto o = p->find(other);
        CHECK(o && (*o)->spirv.size() == 24);
        ShaderKey missing{};
        missing[0] = 0xEE;
        CHECK(!p->find(missing) && p->find(missing).error() == ShaderError::not_in_pack);
        std::vector<uint8_t> bad = control;
        bad[0] = 0;
        CHECK(translate_shader(*p, bad, code).error() == ShaderError::bad_control);
        const auto short_control = std::span(control).first(kControlSectionMin - 1);
        CHECK(translate_shader(*p, short_control, code).error() == ShaderError::bad_control);
        const auto short_code = std::span(code).first(code.size() - 1);
        CHECK(translate_shader(*p, control, short_code, &looked_up).error() == ShaderError::bad_control && !looked_up);
        code[5] ^= 1;  // different code: a different key
        CHECK(translate_shader(*p, control, code, &looked_up).error() == ShaderError::not_in_pack && looked_up == shader_key(code));
        code[5] ^= 1;
    }

    // The same pack from a file.
    const auto directory = std::filesystem::temp_directory_path() / ("toad-shader-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    CHECK(std::filesystem::create_directory(directory));
    const auto path = directory / std::filesystem::path(u8"シェーダー.pack");
    auto not_file = ShaderPack::open(directory);
    CHECK(!not_file && not_file.error().find("not a regular") != std::string::npos);
    {
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    {
        auto f = ShaderPack::open(path);
        CHECK(f.has_value());
        if (f) {
            auto r = translate_shader(*f, control, code);
            CHECK(r && (*r)->spirv.size() == 40);
            ShaderPack moved = std::move(*f);
            CHECK(moved.size() == 21 && moved.find(key).has_value());
        }
    }
    // A larger index spans several reads. Concurrent lookups must publish one immutable record per key.
    std::map<ShaderKey, std::vector<uint32_t>> larger;
    for (uint32_t i = 0; i < 2500; ++i) {
        ShaderKey synthetic{};
        synthetic[0] = static_cast<uint8_t>(i >> 8);
        synthetic[1] = static_cast<uint8_t>(i);
        larger.emplace(synthetic, record(i, 6));
    }
    {
        const auto encoded = pack(larger);
        std::ofstream file(path, std::ios::binary);
        file.write(reinterpret_cast<const char*>(encoded.data()), std::streamsize(encoded.size()));
    }
    {
        static std::atomic<unsigned> last_hashes{0};
        const auto hash = [](const ShaderInfo& info) {
            if (info.spirv.back() != 2504) return;
            last_hashes.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        };
        auto file = ShaderPack::open(path, {}, hash);
        CHECK(file && file->size() == 2500);
        if (file) {
            const auto keys = file->keys();
            const ShaderKey last = keys.back();
            const ShaderInfo* lookup[8]{};
            std::barrier same_record(std::ssize(lookup));
            std::vector<std::thread> readers;
            for (size_t i = 0; i < std::size(lookup); ++i)
                readers.emplace_back([&, i] {
                    auto earlier = file->find(keys[i * 300]);
                    same_record.arrive_and_wait();
                    auto latest = file->find(last);
                    if (earlier && latest) lookup[i] = *latest;
                });
            for (auto& reader : readers) reader.join();
            for (const auto* info : lookup) CHECK(info && info == lookup[0] && info->spirv.back() == 2504);
            CHECK(last_hashes == 1);
        }
    }
    {
        static unsigned attempts = 0;
        static std::atomic<bool> hashing{false}, release{false};
        const auto hash = [](const ShaderInfo& info) {
            if (++attempts == 1) throw std::runtime_error("injected shader load failure");
            info.kept_hash.set(1, 2);
            hashing.store(true);
            hashing.notify_one();
            release.wait(false);
        };
        const auto retry_path = directory / "retry.pack";
        const auto retry_index = directory / "retry.index";
        {
            const auto one = pack({{key, record(100, 40)}});
            std::ofstream file(retry_path, std::ios::binary);
            file.write(reinterpret_cast<const char*>(one.data()), std::streamsize(one.size()));
        }
        {
            auto retry = ShaderPack::open(retry_path, retry_index, hash);
            CHECK(retry);
            if (!retry) return 1;
            bool threw = false;
            try {
                (void)retry->find(key);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            bool found = false;
            std::thread reader([&] { found = retry->find(key).has_value(); });
            hashing.wait(false);
            CHECK(!retry->keep());
            release.store(true);
            release.notify_one();
            reader.join();
            CHECK(threw && found && attempts == 2 && retry->keep());
        }
        std::filesystem::remove(retry_index);
        std::filesystem::remove(retry_path);
    }
    {
        // What is noted of a pack read whole (keep): the next start's shaders described without reading them.
        const auto kept = directory / "more" / std::filesystem::path(u8"notes-\u00e9.index");
        const auto note = [](const ShaderKey& k) { return std::pair(uint64_t(k[0]) << 8 | k[1], uint64_t(k[15]) + 7); };
        std::atomic<bool> stop{false};
        {
            auto first = ShaderPack::open(path, kept);
            CHECK(first && !first->from_kept() && !first->keep());  // (nothing was looked at)
            if (!first) return 1;
            for (const auto& k : first->keys()) {
                const auto info = first->find(k);
                // (From a drive that can go away its code isn't held even now.)
                CHECK(info && ((*info)->late ? (*info)->spirv.empty() && (*info)->code().words.back() == uint32_t(k[0] << 8 | k[1]) + 5
                                             : (*info)->code().words.data() == (*info)->spirv.data()));
                if (k == first->keys().back()) CHECK(!first->keep());  // (one without its hash)
                if (info) (*info)->kept_hash.set(note(k).first, note(k).second);
            }
            CHECK(first->keep() && std::filesystem::exists(kept));
        }
        {
            // With the hash asked for at the first look: the code is there for it, and nothing is left to ask before keep.
            static size_t asked, without_code;
            asked = without_code = 0;
            const auto hash = [](const ShaderInfo& i) {
                ++asked, without_code += i.late || i.spirv.empty();
                i.kept_hash.set(i.spirv.back(), 1);
            };
            const auto other = directory / "more" / "hashed.index";
            const auto pack = ShaderPack::open(path, other, hash);
            CHECK(pack);
            if (!pack) return 1;
            for (int again = 0; again < 2; ++again)
                for (const auto& k : pack->keys()) {
                    uint64_t lo = 0, hi = 0;
                    const auto info = pack->find(k);
                    CHECK(info && (*info)->kept_hash.get(lo, hi) && lo == uint32_t(k[0] << 8 | k[1]) + 5);
                }
            CHECK(asked == pack->size() && !without_code && pack->keep());
            std::filesystem::remove(other);
        }
        const auto same = [&](const ShaderPack& a, const ShaderPack& b) {
            size_t wrong = 0;
            for (const auto& k : a.keys()) {
                const auto x = a.find(k), y = b.find(k);
                uint64_t lo = 0, hi = 0;
                if (!x || !y) { ++wrong; continue; }
                const ShaderInfo &i = **x, &j = **y;
                const auto words = j.code();
                const auto kept_stage = b.record_stage(k);
                wrong += !j.late || !j.spirv.empty() || !j.kept_hash.get(lo, hi) || std::pair(lo, hi) != note(k) || i.stage != j.stage ||
                         i.flags != j.flags || i.input_mask != j.input_mask || i.uniform_buffers.size() != j.uniform_buffers.size() ||
                         i.textures.size() != j.textures.size() || !kept_stage || *kept_stage != i.stage ||
                         !std::ranges::equal(i.spirv, words.words);
            }
            return wrong == 0;
        };
        const auto plain = ShaderPack::open(path);
        {
            const auto second = ShaderPack::open(path, kept);
            CHECK(second && second->from_kept() && plain && same(*plain, *second) && !second->keep());
            const auto keys = plain->keys();
            const uint64_t full_read = second->read_ahead(keys, stop);
            CHECK(full_read >= 2500u * 26 * 4);
            auto repeated = keys;
            repeated.push_back(keys[keys.size() / 2]);
            repeated.push_back(ShaderKey{0xEE});
            std::ranges::sort(repeated);
            CHECK(second->read_ahead(repeated, stop) == full_read);
            std::ranges::reverse(repeated);
            CHECK(second->read_ahead(repeated, stop) == full_read);
            const std::atomic<bool> cancelled{true};
            CHECK(second->read_ahead(keys, cancelled) == 0);
            CHECK(second->read_ahead({}, stop) == 0 && second->read_ahead(std::array<ShaderKey, 1>{ShaderKey{0xEE}}, stop) == 0);
        }
        // Damaged or cut short: as if it weren't there. Of a pack with another date: the same.
        const auto bytes_of = [](const std::filesystem::path& from) {
            std::ifstream in(from, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const auto put = [](const std::filesystem::path& to, const std::string& all) { std::ofstream(to, std::ios::binary | std::ios::trunc) << all; };
        const std::string good = bytes_of(kept);
        for (const size_t at : {size_t{0}, size_t{20}, size_t{41}, size_t{60}, good.size() / 2, good.size() - 1}) {
            std::string bad = good;
            bad[at] = char(bad[at] ^ 1);
            put(kept, bad);
            const auto again = ShaderPack::open(path, kept);
            CHECK(again && !again->from_kept());
            put(kept, good.substr(0, at));
            const auto cut = ShaderPack::open(path, kept);
            CHECK(cut && !cut->from_kept());
        }
        put(kept, good);
        CHECK(ShaderPack::open(path, kept)->from_kept());
        const auto date = std::filesystem::last_write_time(path);
        std::filesystem::last_write_time(path, date + std::chrono::seconds(4));
        CHECK(!ShaderPack::open(path, kept)->from_kept());
        std::filesystem::last_write_time(path, date);
        CHECK(ShaderPack::open(path, kept)->from_kept());
        std::filesystem::remove_all(directory / "more");
    }
    std::filesystem::remove(path);
    auto missing = ShaderPack::open(path);
    const std::u8string name = path.filename().u8string();
    CHECK(!missing && missing.error().find(std::string(name.begin(), name.end())) != std::string::npos);
    std::filesystem::remove(directory);

    // Damage: magic, version, index out of the file, unsorted index, a record whose counts do not add up.
    auto damaged = [&](auto&& change) {
        std::vector<uint8_t> b = bytes;
        change(b);
        return ShaderPack::from_bytes(std::move(b));
    };
    CHECK(!damaged([](auto& b) { b[0] = 'X'; }));
    CHECK(!damaged([](auto& b) { b[8] = 2; }));
    CHECK(!damaged([](auto& b) { b[16] = 0xFF, b[17] = 0xFF, b[18] = 0xFF; }));
    CHECK(!damaged([](auto& b) { b.resize(b.size() - 1); }));
    uint64_t index_at;
    std::memcpy(&index_at, bytes.data() + 16, 8);
    const auto write = [](auto& b, size_t at, auto value) { std::memcpy(b.data() + at, &value, sizeof value); };
    CHECK(!damaged([&](auto& b) { std::swap_ranges(b.begin() + long(index_at), b.begin() + long(index_at) + 32, b.begin() + long(index_at) + 32); }));
    auto reserved = damaged([&](auto& b) { b[index_at + 28] = 1; });
    CHECK(!reserved && reserved.error().find("reserved field") != std::string::npos);
    CHECK(!damaged([&](auto& b) { write(b, index_at + 16, uint64_t{0}); }));
    CHECK(!damaged([&](auto& b) { write(b, index_at + 24, uint32_t{0}); }));
    auto overlap = damaged([&](auto& b) { std::memcpy(b.data() + index_at + 48, b.data() + index_at + 16, 12); });
    CHECK(!overlap && overlap.error().find("overlap") != std::string::npos);
    const auto shuffled = damaged([&](auto& b) {
        auto first = b.begin() + static_cast<std::ptrdiff_t>(index_at + 16);
        std::swap_ranges(first, first + 12, first + 32);
    });
    CHECK(shuffled && shuffled->find(records.begin()->first).has_value());
    auto impossible_count = damaged([&](auto& b) { write(b, 16, uint64_t{24}); });
    CHECK(!impossible_count && impossible_count.error().find("more records") != std::string::npos);
    auto empty = ShaderPack::from_bytes(pack({}));
    CHECK(empty && empty->size() == 0 && empty->keys().empty());
    {
        // Record of `key` with a wrong SPIR-V count: the pack opens, the lookup reports a bad record.
        auto p2 = damaged([&](auto& b) {
            for (size_t e = 0; e < records.size(); e++) {
                const uint8_t* entry = b.data() + index_at + 32 * e;
                if (std::memcmp(entry, key.data(), 16) == 0) {
                    uint64_t at;
                    std::memcpy(&at, entry + 16, 8);
                    b[at + 20 * 4] ^= 1;
                }
            }
        });
        CHECK(p2.has_value());
        if (p2) CHECK(!p2->find(key) && p2->find(key).error() == ShaderError::bad_record);
    }
    CHECK(!ShaderPack::from_bytes({}).has_value());
    const auto bad_record = [&](size_t word, uint32_t value) {
        auto altered = record(100, 40);
        altered[word] = value;
        return ShaderPack::from_bytes(pack({{key, altered}}));
    };
    for (const auto& [word, value] : {std::pair{21u, kStorageSet},       // descriptor in the wrong set
                                    std::pair{22u, 1u},               // binding belongs to a different stage
                                    std::pair{23u, UINT32_MAX},       // constant bank is outside the supported range
                                    std::pair{26u, 19u},              // duplicate binding in the same stage
                                    std::pair{37u, 0u},               // invalid sampler dimension
                                    std::pair{41u, UINT32_MAX},       // unreasonable array length
                                    std::pair{41u, 128u}}) {         // aggregate array budget overflow
        auto invalid = bad_record(word, value);
        CHECK(invalid.has_value());
        if (invalid) {
            auto result = invalid->find(key);
            CHECK(!result && result.error() == ShaderError::bad_record);
        }
    }
    for (auto [word, value] : {std::pair{14u, UINT32_MAX}, std::pair{15u, 0x101u}}) {
        auto invalid = bad_record(word, value);
        CHECK(invalid && invalid->find(key).has_value());
        if (invalid) {
            auto result = translate_shader(*invalid, control, code);
            CHECK(!result && result.error() == ShaderError::bad_record);
        }
    }
    std::vector<uint32_t> compute(26);
    compute[0] = uint32_t(Stage::compute);
    compute[2] = compute[3] = compute[4] = 1;
    compute[20] = 5;
    compute[21] = 0x07230203;
    auto ok_compute = ShaderPack::from_bytes(pack({{key, compute}}));
    CHECK(ok_compute && ok_compute->find(key));
    compute[3] = 0;
    auto bad_compute = ShaderPack::from_bytes(pack({{key, compute}}));
    CHECK(bad_compute && !bad_compute->find(key));
    ShaderInfo bad_types;
    bad_types.input_types = UINT64_MAX;
    bad_types.output_types = static_cast<uint64_t>(NumericType::uint) << 62;
    CHECK(bad_types.input_type(0) == NumericType::float_ && bad_types.input_type(32) == NumericType::float_);
    CHECK(bad_types.output_type(31) == NumericType::uint && bad_types.output_type(UINT32_MAX) == NumericType::float_);

    // The support buffer's defaults: render scale 1, the rest zero.
    const auto sb = support_buffer_defaults();
    float scale;
    std::memcpy(&scale, sb.data() + kSupportRenderScale, 4);
    CHECK(scale == 1.0f);
    std::memcpy(&scale, sb.data() + kSupportRenderScale + 72 * 16, 4);
    CHECK(scale == 1.0f);
    static_assert(kSupportRenderScale + 73 * 16 <= kSupportBufferSize);
    CHECK(sb[0] == 0 && sb[kSupportViewportInverse] == 0);
    if (argc > 1) {
        auto installed = ShaderPack::open(argv[1]);
        CHECK(installed && installed->size() != 0);
        if (installed) {
            size_t loaded = 0;
            for (const auto& k : installed->keys()) {
                auto record = installed->find(k);
                CHECK(record.has_value());
                if (record) ++loaded;
            }
            std::printf("%zu installed shader pack records loaded\n", loaded);
        }
    }
    return test::check_result();
}
