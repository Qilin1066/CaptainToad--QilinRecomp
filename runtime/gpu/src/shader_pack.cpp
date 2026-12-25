// The shader pack (tools/gpu/shader_xlate/Pack.cs writes it): "TOADSPV1", u32 version, u32 count, u64 index offset;
// records; the index, sorted by key: { u8 key[16], u64 offset, u32 bytes, u32 0 }. A record is u32 words: a
// header of kHeaderWords, the bindings, then the SPIR-V (shader.hpp has the fields).
#include <algorithm>
#include <array>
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
    if (w[0] > uint32_t(Stage::compute) || need != words.size() || n_spv < 5 ||
        n_cb > kUniformBindingsPerStage || n_sb > kStorageBindingsPerStage ||
        n_tex > kTextureBindingsPerStage || n_img > kImageBindingsPerStage) return false;
    out.uniforms.reserve(static_cast<size_t>(n_cb));
    out.storage.reserve(static_cast<size_t>(n_sb));
    out.textures.reserve(static_cast<size_t>(n_tex));
    out.images.reserve(static_cast<size_t>(n_img));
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
    mutable std::mutex file_mutex;    // a cold file read can block without holding up cached lookups
    mutable std::ifstream file;
    mutable std::mutex loaded_mutex;
    mutable std::unordered_map<size_t, std::unique_ptr<Loaded>> loaded;  // by index position

    enum class Record { ok, malformed, unreadable };

    bool read_at(uint64_t position, void* destination, size_t size) const {
        if (bytes.empty()) {
            const std::lock_guard lock(file_mutex);
            file.clear();
            const auto offset = static_cast<std::streamoff>(position);
            if (file.tellg() != offset) file.seekg(offset);
            return bool(file.read(static_cast<char*>(destination), std::streamsize(size)));
        } else {
            std::memcpy(destination, bytes.data() + position, size);
            return true;
        }
    }

    Record read_record(const IndexEntry& entry, Loaded& out) const {
        std::vector<uint32_t> words(entry.bytes / sizeof(uint32_t));
        if (!read_at(entry.offset, words.data(), entry.bytes)) return Record::unreadable;
        return parse_record(std::move(words), out) ? Record::ok : Record::malformed;
    }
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
    constexpr size_t batch = 1024;
    std::array<uint8_t, batch * kIndexEntryBytes> entries;
    for (size_t first = 0; first < index.size();) {
        const size_t size = std::min(batch, index.size() - first);
        if (!read_at(at + uint64_t{first} * kIndexEntryBytes, entries.data(), size * kIndexEntryBytes))
            return std::unexpected("shader pack index unreadable");
        for (size_t n = 0; n < size; ++n) {
            const size_t k = first + n;
            const uint8_t* e = entries.data() + n * kIndexEntryBytes;
            auto& entry = index[k];
            std::memcpy(entry.key.data(), e, 16);
            entry.offset = load<uint64_t>(e + 16);
            entry.bytes = load<uint32_t>(e + 24);
            if (entry.offset < kHeaderBytes || entry.offset > at || entry.bytes > at - entry.offset ||
                entry.bytes < kMinRecordBytes || entry.bytes % sizeof(uint32_t))
                return std::unexpected("shader pack record out of the file");
            if (load<uint32_t>(e + 28) != 0) return std::unexpected("shader pack index has a nonzero reserved field");
            if (k && !(index[k - 1].key < entry.key)) return std::unexpected("shader pack index not sorted");
        }
        first += size;
    }
    if (std::ranges::is_sorted(index, {}, &IndexEntry::offset)) {
        uint64_t end = kHeaderBytes;
        for (const auto& entry : index) {
            if (entry.offset < end) return std::unexpected("shader pack records overlap");
            end = entry.offset + entry.bytes;
        }
    } else {
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        ranges.reserve(count);
        for (const auto& entry : index) ranges.emplace_back(entry.offset, entry.offset + entry.bytes);
        std::sort(ranges.begin(), ranges.end());
        for (size_t k = 1; k < ranges.size(); ++k)
            if (ranges[k].first < ranges[k - 1].second) return std::unexpected("shader pack records overlap");
    }
    return index;
}

}  // namespace

std::expected<ShaderPack, std::string> ShaderPack::open(const std::filesystem::path& path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return std::unexpected("not a regular shader pack file: " + path_label(path));
    auto state = std::make_unique<State>();
    state->file.open(path, std::ios::binary | std::ios::ate);
    if (!state->file) return std::unexpected("cannot open " + path_label(path));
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

std::expected<Stage, ShaderError> ShaderPack::record_stage(const ShaderKey& key) const {
    if (!state_) return std::unexpected(ShaderError::not_in_pack);
    const auto& index = state_->index;
    const auto it = std::ranges::lower_bound(index, key, {}, &IndexEntry::key);
    if (it == index.end() || it->key != key) return std::unexpected(ShaderError::not_in_pack);
    uint32_t stage = 0;
    if (!state_->read_at(it->offset, &stage, sizeof stage) || stage > uint32_t(Stage::compute))
        return std::unexpected(ShaderError::bad_record);
    return Stage(stage);
}

std::vector<ShaderKey> ShaderPack::keys() const {
    std::vector<ShaderKey> out;
    if (state_) {
        out.reserve(state_->index.size());
        for (const IndexEntry& e : state_->index) out.push_back(e.key);
    }
    return out;
}

ShaderPack::Audit ShaderPack::audit(size_t reported_errors) const {
    Audit audit;
    if (!state_) return audit;
    for (const IndexEntry& entry : state_->index) {
        audit.record_bytes += entry.bytes;
        audit.largest_record = std::max(audit.largest_record, entry.bytes);
        Loaded record;
        if (const auto status = state_->read_record(entry, record); status != State::Record::ok) {
            ++audit.invalid;
            if (status == State::Record::unreadable) ++audit.unreadable;
            if (audit.bad_offsets.size() < reported_errors) audit.bad_offsets.push_back(entry.offset);
            continue;
        }
        ++audit.valid;
        ++audit.stages[static_cast<size_t>(record.info.stage)];
        audit.spirv_bytes += record.info.spirv.size_bytes();
    }
    return audit;
}

std::expected<const ShaderInfo*, ShaderError> ShaderPack::find(const ShaderKey& key) const {
    if (!state_) return std::unexpected(ShaderError::not_in_pack);
    const auto& index = state_->index;
    const auto it = std::ranges::lower_bound(index, key, {}, &IndexEntry::key);
    if (it == index.end() || it->key != key) return std::unexpected(ShaderError::not_in_pack);
    const size_t at = size_t(it - index.begin());
    const auto result = [](const std::unique_ptr<Loaded>& record) -> std::expected<const ShaderInfo*, ShaderError> {
        if (!record) return std::unexpected(ShaderError::bad_record);
        return &record->info;
    };
    {
        const std::lock_guard lock(state_->loaded_mutex);
        if (auto found = state_->loaded.find(at); found != state_->loaded.end()) return result(found->second);
    }
    auto loaded = std::make_unique<Loaded>();
    const auto status = state_->read_record(*it, *loaded);
    if (status == State::Record::unreadable) return std::unexpected(ShaderError::bad_record);
    if (status == State::Record::malformed) loaded.reset();
    const std::lock_guard lock(state_->loaded_mutex);
    const auto found = state_->loaded.try_emplace(at, std::move(loaded)).first;
    return result(found->second);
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
    out.reserve(2 * key.size());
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
