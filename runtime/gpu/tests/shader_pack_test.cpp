// The shader pack reader on packs built here in the layout tools/gpu/shader_xlate/Pack.cs writes, SHA-256 on the
// FIPS 180-4 examples, lookup through a control section and a code block, and refusal of damaged packs.
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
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
    for (uint32_t k : {0u, 3u}) w.insert(w.end(), {kUniformSet, kUniformBindingsPerStage + k, k, 0});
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

}  // namespace

int main() {
    // FIPS 180-4 / NIST examples: "", "abc", and the two-block 448-bit message; plus a 1 MiB run.
    CHECK(hex(sha256({})) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string abc = "abc", two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(hex(sha256({reinterpret_cast<const uint8_t*>(abc.data()), abc.size()})) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hex(sha256({reinterpret_cast<const uint8_t*>(two.data()), two.size()})) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    std::vector<uint8_t> million(1000000, 'a');
    CHECK(hex(sha256(million)) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    for (size_t n : {55u, 56u, 63u, 64u, 119u, 120u}) {  // the padding boundaries: no crash, distinct digests
        std::vector<uint8_t> a(n, 1), b(n, 1);
        b.back() = 2;
        CHECK(sha256(a) != sha256(b));
    }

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
        auto r = translate_shader(*p, control.data(), code.data());
        CHECK(r.has_value());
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
            CHECK(*translate_shader(*p, control.data(), code.data()) == *r);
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
        CHECK(translate_shader(*p, bad.data(), code.data()).error() == ShaderError::bad_control);
        code[5] ^= 1;  // different code: a different key
        CHECK(translate_shader(*p, control.data(), code.data()).error() == ShaderError::not_in_pack);
        code[5] ^= 1;
    }

    // The same pack from a file.
    const auto path = std::filesystem::temp_directory_path() / "toad_gpu_shader_pack_test.pack";
    {
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    }
    {
        auto f = ShaderPack::open(path);
        CHECK(f.has_value());
        if (f) {
            auto r = translate_shader(*f, control.data(), code.data());
            CHECK(r && (*r)->spirv.size() == 40);
            ShaderPack moved = std::move(*f);
            CHECK(moved.size() == 21 && moved.find(key).has_value());
        }
    }
    std::filesystem::remove(path);
    CHECK(!ShaderPack::open(path).has_value());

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
    CHECK(!damaged([&](auto& b) { std::swap_ranges(b.begin() + long(index_at), b.begin() + long(index_at) + 32, b.begin() + long(index_at) + 32); }));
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

    // The support buffer's defaults: render scale 1, the rest zero.
    const auto sb = support_buffer_defaults();
    float scale;
    std::memcpy(&scale, sb.data() + kSupportRenderScale, 4);
    CHECK(scale == 1.0f);
    std::memcpy(&scale, sb.data() + kSupportRenderScale + 72 * 16, 4);
    CHECK(scale == 1.0f);
    static_assert(kSupportRenderScale + 73 * 16 <= kSupportBufferSize);
    CHECK(sb[0] == 0 && sb[kSupportViewportInverse] == 0);
    return test::check_result();
}
