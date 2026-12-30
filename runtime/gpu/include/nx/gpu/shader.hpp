// Maxwell (GM20B) shader programs as SPIR-V, for the NVN layer.
//
// The game's programs are translated ahead of time, where the game is installed (tools/gpu/build_shader_cache.py
// runs the Ryubing shader translator over every shader archive in the RomFS and the ones built into main). The
// result is one file, the shader pack; at run time a program is found in it by the key of its code block, so the
// runtime needs no translator and no .NET. runtime/gpu/README.md has the whole picture.
//
// Bindings follow the translator's Vulkan scheme (one descriptor set per resource kind, a fixed binding range per
// stage); the constants below are those ranges. What each binding means in Maxwell terms comes with it:
//   uniform buffer  slot k          = constant bank c[k]: c[0] driver constants, c[1] the program's constant data
//                                     (ShaderInfo::constant_offset/size in the code block), c[3 + n] the game's
//                                     uniform buffer binding n (graphics stages)
//   storage buffer  address_bank/offset = where in c[...] the shader loads the buffer's address, in bytes (the
//                                     pack holds the translator's word offset; ShaderPack turns it into bytes): c[0]
//                                     at 0x110 + 0x100 * stage + 0x10 * n is storage binding n (graphics); compute
//                                     reads uniform blocks at 0x210 + 0x10 * n and storage blocks at 0x310 + 0x10 * n
//   texture/image   handle_bank/word = the 32-bit word of c[handle_bank] holding the texture handle: c[2] word
//                                     8 + 2n is sampler binding n; other banks are handles the game wrote into its
//                                     own uniform buffer (bank 3 + n), to be read from that buffer at draw time
// The translator's support buffer (support_buffer_defaults()) is set 0, binding 0, the same one for every stage;
// stage s's constant bank c[k] is set 0, binding 18 * binding_slot(s) + 1 + k (UniformBuffer says so per program).
#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace nx::gpu {

// nn::gfx / NVN stage order.
enum class Stage : uint8_t { vertex, tess_control, tess_eval, geometry, fragment, compute };

// Descriptor sets and per-stage binding ranges of the translated SPIR-V.
inline constexpr uint32_t kUniformSet = 0, kStorageSet = 1, kTextureSet = 2, kImageSet = 3;
inline constexpr uint32_t kUniformBindingsPerStage = 18, kStorageBindingsPerStage = 16;
inline constexpr uint32_t kTextureBindingsPerStage = 128, kImageBindingsPerStage = 32;  // 2x: buffer ones in the upper half
// Which range a stage uses: 0 vertex and compute, 1 fragment, 2 geometry, 3 tessellation control, 4 evaluation.
constexpr uint32_t binding_slot(Stage s) {
    switch (s) {
        case Stage::fragment: return 1;
        case Stage::geometry: return 2;
        case Stage::tess_control: return 3;
        case Stage::tess_eval: return 4;
        default: return 0;
    }
}

// Sampler types (the translator's SamplerType): the low byte is the dimension, the rest are flags.
enum SamplerType : uint32_t {
    kSampler1D = 1, kSamplerBuffer = 2, kSampler2D = 3, kSampler3D = 4, kSamplerCube = 5,
    kSamplerDimMask = 0xff, kSamplerArray = 1u << 8, kSamplerMultisample = 1u << 9, kSamplerShadow = 1u << 10,
};
// Numeric type of a vertex input or fragment output location.
enum class NumericType : uint8_t { float_, sint, uint };

struct UniformBuffer {
    uint32_t set, binding, slot, flags;  // slot: the constant bank c[slot]
};
struct StorageBuffer {
    uint32_t set, binding, slot, address_bank, address_offset, flags;  // address_offset in bytes; flags bit 0: written
};
inline constexpr uint32_t kImageStore = 1u << 10;  // TextureBinding::flags usage bit: stored to, or worked on with atomics

struct TextureBinding {
    uint32_t set, binding;
    uint32_t sampler_type;   // SamplerType
    uint32_t format;         // images: the translator's TextureFormat (0 = none declared)
    uint32_t handle_bank;    // c[handle_bank] word handle_word holds the handle
    uint32_t handle_word;
    uint32_t array_length;   // 1 unless the shader indexes an array of textures
    uint32_t flags;          // bit 0: separate sampler; bits 8..: usage (image store 1 << 10, coherent 1 << 11)
};

// One translated program and what it binds. Points into the pack's memory: valid while the pack lives.
// A hash of a shader's content, kept beside it by the first that worked it out (the renderer asks for the same one's
// with each program the game makes). Any thread; a copy of the shader begins without.
class KeptHash {
public:
    KeptHash() = default;
    KeptHash(const KeptHash&) {}
    KeptHash& operator=(const KeptHash&) {
        there_.store(false, std::memory_order_relaxed);
        return *this;
    }
    bool get(uint64_t& lo, uint64_t& hi) const {
        if (!there_.load(std::memory_order_acquire)) return false;
        lo = lo_.load(std::memory_order_relaxed), hi = hi_.load(std::memory_order_relaxed);
        return true;
    }
    void set(uint64_t lo, uint64_t hi) const {
        lo_.store(lo, std::memory_order_relaxed), hi_.store(hi, std::memory_order_relaxed);
        there_.store(true, std::memory_order_release);
    }

private:
    mutable std::atomic<uint64_t> lo_{0}, hi_{0};
    mutable std::atomic<bool> there_{false};
};

// The renderer's stage hash (pipeline_store.hpp): changed when what goes into it does, as the hashes kept on disk by both
// (its journal, ShaderPack::keep) are then of no use.
inline constexpr uint32_t kStageHashVersion = 1;

// SPIR-V as it was asked for: in place (`words` alone), or read for this once (`words` are `own`'s).
struct ShaderCode {
    std::span<const uint32_t> words;  // empty: it can't be read
    std::vector<uint32_t> own;
};
class ShaderCodeSource {
public:
    virtual ShaderCode read() const = 0;  // any thread

protected:
    ~ShaderCodeSource() = default;
};

struct ShaderInfo {
    Stage stage = Stage::vertex;
    uint32_t flags = 0;  // kUses* below
    std::array<uint32_t, 3> local_size{};  // compute work group
    uint32_t shared_memory = 0;            // compute shared memory bytes
    uint32_t fragment_output_map = 0;      // render target components written (4 bits per target)
    uint32_t clip_distances = 0;
    uint32_t input_mask = 0, output_mask = 0;  // user locations read / written
    uint64_t input_types = 0, output_types = 0;
    uint32_t constant_offset = 0, constant_size = 0;  // c[1]: the program's constant data in its code block
    std::span<const UniformBuffer> uniform_buffers;
    std::span<const StorageBuffer> storage_buffers;
    std::span<const TextureBinding> textures, images;
    std::span<const uint32_t> spirv;           // empty where `late` is set:
    const ShaderCodeSource* late = nullptr;    // the code isn't read yet, and hasn't been compared with kept_hash
    ShaderCode code() const { return late ? late->read() : ShaderCode{spirv, {}}; }
    KeptHash kept_hash;  // (the renderer's; the shader isn't changed once it was asked for)

    NumericType input_type(uint32_t location) const { return numeric_type(input_types, location); }
    NumericType output_type(uint32_t location) const { return numeric_type(output_types, location); }

private:
    static NumericType numeric_type(uint64_t types, uint32_t location) {
        if (location >= 32) return NumericType::float_;
        const auto type = (types >> (2 * location)) & 3;
        return type <= static_cast<uint32_t>(NumericType::uint) ? NumericType(type) : NumericType::float_;
    }
};
inline constexpr uint32_t kUsesFragCoord = 1, kUsesInstanceId = 2, kUsesDrawParameters = 4, kUsesRtLayer = 8,
                          kTranslatedInDebugMode = 16, kHasDepthRemap = 32, kHasAlphaTest = 64;

// NVN's default depth mode is NEAR_IS_MINUS_W (clip z in -w..w); the SPIR-V is for Vulkan's 0..w. Where the device
// has VK_EXT_depth_clip_control, set negativeOneToOne and leave this alone. Otherwise, set this boolean
// specialization constant to true (VkSpecializationInfo, 4-byte VkBool32) in the last stage before the rasterizer
// only: it then ends with z = (z + w) / 2 at each return (vertex, tessellation evaluation) and before each
// EmitVertex (geometry). Present in every vertex, tessellation evaluation and geometry program that writes
// gl_Position (flags & kHasDepthRemap); default false.
inline constexpr uint32_t kDepthRemapSpecId = 1;

// A program's key: the first 16 bytes of SHA-256 over its code block (the size comes from its control section).
using ShaderKey = std::array<uint8_t, 16>;
ShaderKey shader_key(std::span<const uint8_t> code_block);
std::string to_hex(const ShaderKey& key);

// What NVN hands a program: its control section (host memory) and its code block (from the GPU address of the
// code, turned into a host pointer by the caller). The code block's size is control +0x704.
inline constexpr size_t kControlSectionMin = 0x760;
uint32_t code_block_size(const void* control);

enum class ShaderError { bad_control, not_in_pack, bad_record };
const char* to_string(ShaderError e);

// The shader pack written by tools/gpu/build_shader_cache.py. Records are looked at on first use, in the file's own
// mapped pages; lookups are safe from several threads.
class ShaderPack {
public:
    // `kept`: a file of this program's own beside its other caches (or none). What keep() wrote there, if it is of this
    // very pack (its place, size, date and index), describes every record without reading any: ShaderInfo::late.
    // `hash`: sets a shader's kept_hash. Asked at a record's first look, while its code is there: later it would be read once
    // more for it, by the thread that draws.
    using HashStage = void (*)(const ShaderInfo&);
    static std::expected<ShaderPack, std::string> open(const std::filesystem::path& path, const std::filesystem::path& kept = {},
                                                       HashStage hash = nullptr);
    static std::expected<ShaderPack, std::string> from_bytes(std::vector<uint8_t> bytes);
    ShaderPack(ShaderPack&&) noexcept;
    ShaderPack& operator=(ShaderPack&&) noexcept;
    ~ShaderPack();

    size_t size() const;
    // Read only the stage in the record header, without decoding or caching SPIR-V.
    std::expected<Stage, ShaderError> record_stage(const ShaderKey& key) const;
    std::expected<const ShaderInfo*, ShaderError> find(const ShaderKey& key) const;
    std::vector<ShaderKey> keys() const;
    bool from_kept() const;
    // Writes `kept`, once every record was found and has its stage's hash (kept_hash). False: not all, or not written.
    bool keep() const;
    // These records' bytes into the system's cache of files, once through the file from its front to its back, in large
    // pieces: asked for one by one in the order of use, a hard disk takes some 10 ms for each. Returns the bytes read.
    uint64_t read_ahead(std::span<const ShaderKey> keys, const std::atomic<bool>& stop) const;
    struct Audit {
        size_t valid = 0, invalid = 0, unreadable = 0;
        uint64_t spirv_bytes = 0, record_bytes = 0;
        uint32_t largest_record = 0;
        std::array<size_t, static_cast<size_t>(Stage::compute) + 1> stages{};
        std::vector<uint64_t> bad_offsets;
    };
    // Inspect records one at a time without populating the runtime's lookup cache.
    Audit audit(size_t reported_errors = 8) const;

private:
    struct State;
    explicit ShaderPack(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

// The program NVN was given, as SPIR-V: its key, looked up in the pack. A miss is ShaderError::not_in_pack (a
// program the installer did not see). When requested, key holds the validated code block's lookup key even on a miss.
std::expected<const ShaderInfo*, ShaderError> translate_shader(const ShaderPack& pack, std::span<const uint8_t> control,
                                                               std::span<const uint8_t> code,
                                                               std::optional<ShaderKey>* key = nullptr);

// The translator's support buffer (std140, set 0 binding 0, shared by all stages), with neutral values: alpha test
// off, no BGRA targets, render scale 1 everywhere. viewport_inverse / viewport_size and the alpha test word are
// filled per draw.
inline constexpr size_t kSupportBufferSize = 0x570;
inline constexpr size_t kSupportAlphaTest = 0x000, kSupportViewportInverse = 0x090, kSupportViewportSize = 0x0a0, kSupportRenderScale = 0x0c0;
std::array<uint8_t, kSupportBufferSize> support_buffer_defaults();

// NVN's alpha test, as the u32 at kSupportAlphaTest. Every fragment program with a float colour target 0
// (flags & kHasAlphaTest) discards the fragment, after its outputs, unless out0.a <func> reference passes; the
// pipeline does not depend on it. nvn_alpha_func is the colour state's NVNalphaFunc (NEVER 1 .. ALWAYS 8; anything
// else is ALWAYS), reference the command buffer's SetAlphaRef value (its low 3 mantissa bits are dropped). The
// word is (func - 1) ^ 7 in bits 0-2 (a VkCompareOp, inverted so that 0 is ALWAYS) and the reference's bits above.
// ALWAYS ignores its reference, so its whole word is zero.
constexpr uint32_t alpha_test_word(uint32_t nvn_alpha_func, float reference) {
    const uint32_t op = nvn_alpha_func >= 1 && nvn_alpha_func <= 8 ? nvn_alpha_func - 1 : 7;
    return op == 7 ? 0 : (std::bit_cast<uint32_t>(reference) & ~7u) | (op ^ 7);
}

}  // namespace nx::gpu
