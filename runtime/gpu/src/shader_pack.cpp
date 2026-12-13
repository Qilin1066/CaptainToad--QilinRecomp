// The shader pack (tools/gpu/shader_xlate/Pack.cs writes it): "TOADSPV1", u32 version, u32 count, u64 index offset;
// records; the index, sorted by key: { u8 key[16], u64 offset, u32 bytes, u32 0 }. A record is u32 words: a
// header of kHeaderWords, the bindings, then the SPIR-V (shader.hpp has the fields).
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>

#include "nx/gpu/shader.hpp"
#include "sha256.hpp"

namespace nx::gpu {

namespace {

constexpr char kMagic[8] = {'T', 'O', 'A', 'D', 'S', 'P', 'V', '1'};
constexpr uint32_t kVersion = 1;
constexpr size_t kHeaderBytes = 24, kIndexEntryBytes = 32, kHeaderWords = 21;
constexpr size_t kMinRecordBytes = (kHeaderWords + 5) * sizeof(uint32_t);
constexpr uint32_t kSpirvMagic = 0x07230203;

struct IndexEntry {
    ShaderKey key;
    uint64_t offset;
    uint32_t bytes;
};

std::string path_label(const std::filesystem::path& path) {
    const auto bytes = path.u8string();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

template <class T>
T load(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

struct Loaded {
    std::vector<uint32_t> words;
    std::vector<UniformBuffer> uniforms;
    std::vector<StorageBuffer> storage;
    std::vector<TextureBinding> textures, images;
    ShaderInfo info;
};

// A record's words into a ShaderInfo whose spans point into `out`.
bool parse_record(std::vector<uint32_t> words, Loaded& out) {
    if (words.size() < kHeaderWords) return false;
    const uint32_t* w = words.data();
    const uint64_t n_cb = w[16], n_sb = w[17], n_tex = w[18], n_img = w[19], n_spv = w[20];
    const uint64_t need = kHeaderWords + 4 * n_cb + 6 * n_sb + 8 * (n_tex + n_img) + n_spv;
    if (w[0] > uint32_t(Stage::compute) || need != words.size() || n_spv < 5) return false;
    ShaderInfo& i = out.info;
    i.stage = Stage(w[0]);
    const uint32_t slot = binding_slot(i.stage);
    i.flags = w[1];
    i.local_size = {w[2], w[3], w[4]};
    if (i.stage == Stage::compute && (w[2] == 0 || w[3] == 0 || w[4] == 0)) return false;
    i.shared_memory = w[5];
    i.fragment_output_map = w[6];
    i.clip_distances = w[7];
    i.input_mask = w[8];
    i.output_mask = w[9];
    i.input_types = uint64_t(w[11]) << 32 | w[10];
    i.output_types = uint64_t(w[13]) << 32 | w[12];
    i.constant_offset = w[14];
    i.constant_size = w[15];
    std::array<bool, kTextureBindingsPerStage> used{};
    const auto claim = [&](uint32_t set, uint32_t binding, uint32_t expected_set, uint32_t first, uint32_t count) {
        if (set != expected_set || binding < first || binding - first >= count || used[binding - first]) return false;
        used[binding - first] = true;
        return true;
    };
    const uint32_t* p = w + kHeaderWords;
    for (uint64_t k = 0; k < n_cb; k++, p += 4) {
        if (!claim(p[0], p[1], kUniformSet, slot * kUniformBindingsPerStage + 1, kUniformBindingsPerStage)) return false;
        if (p[2] >= kUniformBindingsPerStage) return false;
        out.uniforms.push_back({p[0], p[1], p[2], p[3]});
    }
    used.fill(false);
    // The address's place in its bank is a word offset in the pack (the translator's constant buffer offsets count
    // 32-bit words: 68 is c[0] 0x110, the vertex stage's first storage binding); the runtime works in bytes.
    for (uint64_t k = 0; k < n_sb; k++, p += 6) {
        if (!claim(p[0], p[1], kStorageSet, slot * kStorageBindingsPerStage, kStorageBindingsPerStage)) return false;
        if (p[4] > UINT32_MAX / 4) return false;
        out.storage.push_back({p[0], p[1], p[2], p[3], p[4] * 4, p[5]});
    }
    const auto read_textures = [&](auto& bindings, uint64_t count, uint32_t set, uint32_t width) {
        used.fill(false);
        uint32_t remaining = width;
        for (uint64_t k = 0; k < count; k++, p += 8) {
            if (!claim(p[0], p[1], set, slot * width, width)) return false;
            const uint32_t dimension = p[2] & kSamplerDimMask;
            if (dimension < kSampler1D || dimension > kSamplerCube) return false;
            const uint32_t elements = std::max(1u, p[6]);
            if (elements > remaining) return false;
            remaining -= elements;
            bindings.push_back({p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]});
        }
        return true;
    };
    if (!read_textures(out.textures, n_tex, kTextureSet, kTextureBindingsPerStage) ||
        !read_textures(out.images, n_img, kImageSet, kImageBindingsPerStage)) return false;
    if (p[0] != kSpirvMagic) return false;
    const size_t spirv_at = size_t(p - w);
    out.words = std::move(words);
    i.uniform_buffers = out.uniforms;
    i.storage_buffers = out.storage;
    i.textures = out.textures;
    i.images = out.images;
    i.spirv = std::span<const uint32_t>(out.words).subspan(spirv_at);
    return true;
}

}  // namespace

struct ShaderPack::State {
    std::vector<IndexEntry> index;
    std::vector<uint8_t> bytes;  // the whole pack (from_bytes), or empty: read from `file`
    std::filesystem::path path;
    mutable std::mutex mutex;
    mutable std::ifstream file;
    mutable std::unordered_map<size_t, std::unique_ptr<Loaded>> loaded;  // by index position
};

ShaderPack::ShaderPack(std::unique_ptr<State> state) : state_(std::move(state)) {}
ShaderPack::ShaderPack(ShaderPack&&) noexcept = default;
ShaderPack& ShaderPack::operator=(ShaderPack&&) noexcept = default;
ShaderPack::~ShaderPack() = default;

namespace {

// Header and index, from the first kHeaderBytes and the index bytes.
std::expected<std::vector<IndexEntry>, std::string> read_index(const uint8_t* header, uint64_t file_size,
                                                                 auto&& read_at) {
    if (std::memcmp(header, kMagic, 8) != 0) return std::unexpected("not a shader pack");
    if (load<uint32_t>(header + 8) != kVersion) return std::unexpected("shader pack version " + std::to_string(load<uint32_t>(header + 8)));
    const uint32_t count = load<uint32_t>(header + 12);
    const uint64_t at = load<uint64_t>(header + 16);
    if (at < kHeaderBytes || at > file_size || (file_size - at) / kIndexEntryBytes < count)
        return std::unexpected("shader pack index out of the file");
    if (count > (at - kHeaderBytes) / kMinRecordBytes)
        return std::unexpected("shader pack declares more records than its data can hold");
    std::vector<IndexEntry> index(count);
    for (uint32_t k = 0; k < count; k++) {
        uint8_t e[kIndexEntryBytes];
        if (!read_at(at + uint64_t{k} * kIndexEntryBytes, e, sizeof e))
            return std::unexpected("shader pack index unreadable");
        std::memcpy(index[k].key.data(), e, 16);
        index[k].offset = load<uint64_t>(e + 16);
        index[k].bytes = load<uint32_t>(e + 24);
        if (index[k].offset < kHeaderBytes || index[k].offset > at || index[k].bytes > at - index[k].offset ||
            index[k].bytes < kMinRecordBytes || index[k].bytes % sizeof(uint32_t))
            return std::unexpected("shader pack record out of the file");
        if (load<uint32_t>(e + 28) != 0) return std::unexpected("shader pack index has a nonzero reserved field");
        if (k && !(index[k - 1].key < index[k].key)) return std::unexpected("shader pack index not sorted");
    }
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    ranges.reserve(count);
    for (const auto& entry : index) ranges.emplace_back(entry.offset, entry.offset + entry.bytes);
    std::sort(ranges.begin(), ranges.end());
    for (size_t k = 1; k < ranges.size(); ++k)
        if (ranges[k].first < ranges[k - 1].second) return std::unexpected("shader pack records overlap");
    return index;
}

}  // namespace

std::expected<ShaderPack, std::string> ShaderPack::open(const std::filesystem::path& path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return std::unexpected("not a regular shader pack file: " + path_label(path));
    auto state = std::make_unique<State>();
    state->path = path;
    state->file.open(path, std::ios::binary);
    if (!state->file) return std::unexpected("cannot open " + path_label(path));
    state->file.seekg(0, std::ios::end);
    const std::streamoff end = state->file.tellg();
    if (end < 0) return std::unexpected("cannot determine shader pack size: " + path_label(path));
    const uint64_t size = static_cast<uint64_t>(end);
    uint8_t header[kHeaderBytes] = {};
    uint64_t next = size;
    auto read_at = [&](uint64_t at, uint8_t* out, size_t n) {
        if (at != next) state->file.seekg(std::streamoff(at));
        state->file.read(reinterpret_cast<char*>(out), std::streamsize(n));
        if (!state->file) return false;
        next = at + n;
        return true;
    };
    if (size < kHeaderBytes || !read_at(0, header, kHeaderBytes)) return std::unexpected("shader pack too short");
    auto index = read_index(header, size, read_at);
    if (!index) return std::unexpected(index.error() + ": " + path_label(path));
    state->index = std::move(*index);
    return ShaderPack(std::move(state));
}

std::expected<ShaderPack, std::string> ShaderPack::from_bytes(std::vector<uint8_t> bytes) {
    auto state = std::make_unique<State>();
    state->bytes = std::move(bytes);
    const std::vector<uint8_t>& b = state->bytes;
    if (b.size() < kHeaderBytes) return std::unexpected("shader pack too short");
    auto read_at = [&](uint64_t at, uint8_t* out, size_t n) {
        if (at > b.size() || n > b.size() - at) return false;
        std::memcpy(out, b.data() + at, n);
        return true;
    };
    auto index = read_index(b.data(), b.size(), read_at);
    if (!index) return std::unexpected(index.error());
    state->index = std::move(*index);
    return ShaderPack(std::move(state));
}

size_t ShaderPack::size() const { return state_ ? state_->index.size() : 0; }

std::vector<ShaderKey> ShaderPack::keys() const {
    std::vector<ShaderKey> out;
    if (state_)
        for (const IndexEntry& e : state_->index) out.push_back(e.key);
    return out;
}

std::expected<const ShaderInfo*, ShaderError> ShaderPack::find(const ShaderKey& key) const {
    if (!state_) return std::unexpected(ShaderError::not_in_pack);
    const auto& index = state_->index;
    auto it = std::lower_bound(index.begin(), index.end(), key, [](const IndexEntry& e, const ShaderKey& k) { return e.key < k; });
    if (it == index.end() || it->key != key) return std::unexpected(ShaderError::not_in_pack);
    const size_t at = size_t(it - index.begin());
    std::lock_guard lock(state_->mutex);
    if (auto found = state_->loaded.find(at); found != state_->loaded.end()) return &found->second->info;
    std::vector<uint32_t> words(it->bytes / 4);
    if (state_->bytes.empty()) {
        state_->file.clear();
        state_->file.seekg(std::streamoff(it->offset));
        state_->file.read(reinterpret_cast<char*>(words.data()), std::streamsize(it->bytes));
        if (!state_->file) return std::unexpected(ShaderError::bad_record);
    } else {
        std::memcpy(words.data(), state_->bytes.data() + it->offset, it->bytes);
    }
    auto loaded = std::make_unique<Loaded>();
    if (!parse_record(std::move(words), *loaded)) return std::unexpected(ShaderError::bad_record);
    const ShaderInfo* info = &loaded->info;
    state_->loaded.emplace(at, std::move(loaded));
    return info;
}

ShaderKey shader_key(std::span<const uint8_t> code_block) {
    const auto digest = sha256(code_block);
    ShaderKey key{};
    std::copy_n(digest.begin(), key.size(), key.begin());
    return key;
}

std::string to_hex(const ShaderKey& key) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    for (uint8_t b : key) out += kDigits[b >> 4], out += kDigits[b & 15];
    return out;
}

uint32_t code_block_size(const void* control) {
    const auto* c = static_cast<const uint8_t*>(control);
    if (!c || load<uint32_t>(c) != 0x98761234) return 0;
    return load<uint32_t>(c + 0x704);
}

const char* to_string(ShaderError e) {
    switch (e) {
        case ShaderError::bad_control: return "not an NVN control section";
        case ShaderError::not_in_pack: return "program not in the shader pack";
        case ShaderError::bad_record: return "shader pack record unreadable";
    }
    return "?";
}

std::expected<const ShaderInfo*, ShaderError> translate_shader(const ShaderPack& pack, const void* control,
                                                               const void* code) {
    const uint32_t size = code_block_size(control);
    if (!size || size > (64u << 20) || !code) return std::unexpected(ShaderError::bad_control);
    auto shader = pack.find(shader_key({static_cast<const uint8_t*>(code), size}));
    if (shader && (*shader)->constant_size &&
        ((*shader)->constant_offset > size || (*shader)->constant_size > size - (*shader)->constant_offset))
        return std::unexpected(ShaderError::bad_record);
    return shader;
}

std::array<uint8_t, kSupportBufferSize> support_buffer_defaults() {
    std::array<uint8_t, kSupportBufferSize> b{};
    const float one = 1.0f;
    for (size_t at = kSupportRenderScale; at < kSupportRenderScale + 73 * 16; at += 16) std::memcpy(b.data() + at, &one, 4);
    return b;
}

}  // namespace nx::gpu
