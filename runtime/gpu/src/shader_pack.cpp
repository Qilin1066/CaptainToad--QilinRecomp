// The shader pack (tools/gpu/shader_xlate/Pack.cs writes it): "TOADSPV1", u32 version, u32 count, u64 index offset;
// records; the index, sorted by key: { u8 key[16], u64 offset, u32 bytes, u32 0 }. A record is u32 words: a
// header of kHeaderWords, the bindings, then the SPIR-V (shader.hpp has the fields).
#include <algorithm>
#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <exception>
#include <fstream>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#else
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#endif
#endif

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

// Whether the file's drive can go away while the game runs: pages of it that the system hasn't in memory would then end the
// program where they are looked at, in the middle of anything. From those the pack is read.
bool may_go_away(const std::filesystem::path& path) {
#if defined(_WIN32)
    std::wstring root(path.native().size() + MAX_PATH, L'\0');
    if (!GetVolumePathNameW(path.c_str(), root.data(), DWORD(root.size())) || GetDriveTypeW(root.c_str()) != DRIVE_FIXED) return true;
    // (A disk on USB calls itself fixed.)
    wchar_t volume[64];
    if (!GetVolumeNameForVolumeMountPointW(root.c_str(), volume, DWORD(std::size(volume)))) return false;
    if (const size_t n = std::wcslen(volume); n && volume[n - 1] == L'\\') volume[n - 1] = 0;
    const HANDLE disk = CreateFileW(volume, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (disk == INVALID_HANDLE_VALUE) return false;
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceProperty, query.QueryType = PropertyStandardQuery;
    alignas(STORAGE_DEVICE_DESCRIPTOR) uint8_t said[1024]{};
    DWORD got = 0;
    const bool known = DeviceIoControl(disk, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof query, said, sizeof said, &got, nullptr) &&
                       got >= offsetof(STORAGE_DEVICE_DESCRIPTOR, RawPropertiesLength);
    CloseHandle(disk);
    if (!known) return false;
    const auto bus = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(said)->BusType;
    return bus == BusTypeUsb || bus == BusType1394 || bus == BusTypeSd || bus == BusTypeiScsi;
#elif defined(__APPLE__)
    struct statfs at {};
    if (statfs(path.c_str(), &at) != 0) return false;
    return !(at.f_flags & MNT_LOCAL) || std::string_view(at.f_mntonname).starts_with("/Volumes/");
#elif defined(__ANDROID__)
    // (The shared storage is a FUSE of the system's own; with a card taken out Android ends the app itself.)
    return static_cast<void>(path), false;
#else
    struct statfs at {};
    if (statfs(path.c_str(), &at) != 0) return false;
    for (const uint32_t network : {0x6969u, 0x517Bu, 0xFF534D42u, 0xFE534D42u, 0x01021997u, 0x65735546u})  // NFS, SMB (3), 9P, FUSE
        if (uint32_t(at.f_type) == network) return true;
    struct stat file {};
    if (stat(path.c_str(), &file) != 0) return false;
    char device[64];
    std::snprintf(device, sizeof device, "/sys/dev/block/%u:%u", unsigned(major(file.st_dev)), unsigned(minor(file.st_dev)));
    std::error_code none;
    return std::filesystem::canonical(device, none).native().contains("/usb");
#endif
}

// The file read at places, by any number of threads at once.
class OpenFile {
public:
    static std::shared_ptr<const OpenFile> open(const std::filesystem::path& path) {
        auto made = std::make_shared<OpenFile>();
#if defined(_WIN32)
        // (Held alone by a scanner or a backup for a moment: waited for. Without the pack the game can't be drawn.)
        for (int tries = 0;; ++tries) {
            made->file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (made->file_ != INVALID_HANDLE_VALUE || tries == 200 ||
                (GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_LOCK_VIOLATION)) break;
            Sleep(10);
        }
        LARGE_INTEGER size{};
        if (made->file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(made->file_, &size)) return nullptr;
        made->size_ = uint64_t(size.QuadPart);
#else
        made->file_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat now {};
        if (made->file_ < 0 || fstat(made->file_, &now) != 0) return nullptr;
        made->size_ = uint64_t(now.st_size);
#endif
        return made;
    }
    OpenFile() = default;
    OpenFile(const OpenFile&) = delete;
    OpenFile& operator=(const OpenFile&) = delete;
    ~OpenFile() {
#if defined(_WIN32)
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
#else
        if (file_ >= 0) ::close(file_);
#endif
    }
    uint64_t size() const { return size_; }
    // All of it, or false.
    bool read(uint64_t at, void* to, size_t size) const {
        for (auto* out = static_cast<uint8_t*>(to); size;) {
            const size_t most = std::min<size_t>(size, size_t{1} << 30);
#if defined(_WIN32)
            OVERLAPPED where{};
            where.Offset = DWORD(at), where.OffsetHigh = DWORD(at >> 32);
            DWORD got = 0;
            if (!ReadFile(file_, out, DWORD(most), &got, &where) || !got) return false;
#else
            const ssize_t got = pread(file_, out, most, off_t(at));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
#endif
            out += got, at += uint64_t(got), size -= size_t(got);
        }
        return true;
    }

private:
    friend class FileView;
#if defined(_WIN32)
    HANDLE file_ = INVALID_HANDLE_VALUE;
#else
    int file_ = -1;
#endif
    uint64_t size_ = 0;
};

// The file as the system's own cached pages: a pack of the whole game is some 180 MB, which the game would otherwise
// hold in memory of its own from the start's first look at every record on. Pages like these the system drops and
// reads again as it needs the room (a phone's, most of all).
class FileView {
public:
    FileView() = default;
    FileView(const FileView&) = delete;
    FileView& operator=(const FileView&) = delete;
    ~FileView() {
        if (!data_) return;
#if defined(_WIN32)
        UnmapViewOfFile(data_);
#else
        munmap(const_cast<uint8_t*>(data_), size_);
#endif
    }
    // False: can't be had here (a file system without it, no address space): the file is read instead.
    bool open(const OpenFile& file, const std::filesystem::path& path) {
        const uint64_t size = file.size();
        if (!size || size > SIZE_MAX || may_go_away(path)) return false;
        // The header and index came from this handle. Opening the path again
        // can pick up a replacement pack with the same length and different records.
#if defined(_WIN32)
        if (const HANDLE mapping = CreateFileMappingW(file.file_, nullptr, PAGE_READONLY, 0, 0, nullptr)) {
            data_ = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size_t(size)));
            CloseHandle(mapping);  // (the view keeps it)
        }
#else
        struct stat now {};
        if (fstat(file.file_, &now) != 0 || uint64_t(now.st_size) != size) return false;
        void* const at = mmap(nullptr, size_t(size), PROT_READ, MAP_PRIVATE, file.file_, 0);
        if (at != MAP_FAILED) data_ = static_cast<const uint8_t*>(at);
#endif
        if (data_) size_ = size_t(size);
        return data_ != nullptr;
    }
    std::span<const uint8_t> bytes() const { return {data_, size_}; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

struct Loaded {
    std::vector<uint32_t> words;  // the record, where it isn't read in place
    std::vector<UniformBuffer> uniforms;
    std::vector<StorageBuffer> storage;
    std::vector<TextureBinding> textures, images;
    std::shared_ptr<const ShaderCodeSource> late;
    ShaderInfo info;
};

// An image the code works on with atomics is written, whatever the translator's flag says: kImageStore for it. Looked for
// once, where the code is at hand (keep() notes what was found). Where the code can't be followed, for every image.
void mark_atomic_images(std::span<const uint32_t> spirv, std::vector<TextureBinding>& images) {
    const auto stored = [](const TextureBinding& t) { return (t.flags & kImageStore) != 0; };
    if (std::ranges::all_of(images, stored)) return;
    constexpr uint32_t kImageTexelPointer = 60, kAccessChain = 65, kInBoundsAccessChain = 66, kDecorate = 71, kCopyObject = 83,
                       kBinding = 33, kDescriptorSet = 34;
    struct Place {
        uint32_t set = UINT32_MAX, binding = UINT32_MAX;
    };
    std::unordered_map<uint32_t, Place> places;   // variable -> where it is bound
    std::unordered_map<uint32_t, uint32_t> base;  // pointer -> what it points into
    std::vector<uint32_t> touched;
    bool followed = true;
    for (size_t at = 5; at < spirv.size();) {
        const uint32_t count = spirv[at] >> 16, op = spirv[at] & 0xFFFF;
        if (!count || count > spirv.size() - at) {
            followed = false;
            break;
        }
        const uint32_t* const i = spirv.data() + at;
        if (op == kDecorate && count == 4) {
            if (i[2] == kBinding) places[i[1]].binding = i[3];
            else if (i[2] == kDescriptorSet) places[i[1]].set = i[3];
        } else if ((op == kAccessChain || op == kInBoundsAccessChain || op == kCopyObject) && count >= 4) {
            base[i[2]] = i[3];
        } else if (op == kImageTexelPointer && count >= 4) {
            touched.push_back(i[3]);
        }
        at += count;
    }
    for (uint32_t id : touched) {
        for (int steps = 0; steps < 16; ++steps) {
            const auto from = base.find(id);
            if (from == base.end()) break;
            id = from->second;
        }
        const auto place = places.find(id);
        const auto image = place == places.end() ? images.end() : std::ranges::find_if(images, [&](const TextureBinding& t) {
            return t.set == place->second.set && t.binding == place->second.binding;
        });
        if (image == images.end()) followed = false;
        else image->flags |= kImageStore;
    }
    if (!followed)
        for (TextureBinding& t : images) t.flags |= kImageStore;
}

// A record's words into a ShaderInfo whose spans point into `out`, and its SPIR-V into the words. `total`: the words the
// record has; `words` may end where its SPIR-V begins.
bool parse_record(std::span<const uint32_t> words, size_t total, Loaded& out) {
    if (words.size() < kHeaderWords) return false;
    const uint32_t* w = words.data();
    const uint64_t n_cb = w[16], n_sb = w[17], n_tex = w[18], n_img = w[19], n_spv = w[20];
    const uint64_t need = kHeaderWords + 4 * n_cb + 6 * n_sb + 8 * (n_tex + n_img) + n_spv;
    if (w[0] > uint32_t(Stage::compute) || need != total || n_spv < 5 || (words.size() != need && words.size() != need - n_spv) ||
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
    const bool with_code = words.size() == need;
    if (with_code && p[0] != kSpirvMagic) return false;
    const size_t spirv_at = size_t(p - w);
    if (with_code) mark_atomic_images(words.subspan(spirv_at), out.images);
    i.uniform_buffers = out.uniforms;
    i.storage_buffers = out.storage;
    i.textures = out.textures;
    i.images = out.images;
    if (with_code) i.spirv = words.subspan(spirv_at);
    return true;
}

}  // namespace

// What keep() writes: kKeptMagic, the pack's identity (32 bytes), u32 records, u32 words; for each record, in the index's
// order, { u64 hash low, high, u32 words before its SPIR-V (0: a malformed record), u32 0 }; those words, the images' flags
// as mark_atomic_images left them (not in version 1); SHA-256 of it all.
constexpr char kKeptMagic[8] = {'T', 'O', 'A', 'D', 'K', 'P', 'T', '2'};
constexpr size_t kKeptHead = 8 + 32 + 8, kKeptEntry = 24;
struct KeptEntry {
    uint64_t lo = 0, hi = 0;
    uint32_t words = 0;
    size_t at = 0;  // in the words
};

struct ShaderPack::State {
    std::filesystem::path path, kept_path;
    HashStage hash = nullptr;
    std::array<uint8_t, 32> identity{};
    std::vector<KeptEntry> kept;       // by index position; empty: nothing kept of this pack
    std::vector<uint32_t> kept_words;
    std::vector<IndexEntry> index;
    std::vector<uint8_t> bytes;  // the whole pack (from_bytes)
    FileView view;               // or its file's pages (open)
    std::span<const uint8_t> whole;  // either's; empty: read from `file`
    mutable std::mutex file_mutex;  // (which file it is; not held while it is read)
    mutable std::shared_ptr<const OpenFile> file;
    mutable std::mutex loaded_mutex;
    mutable std::condition_variable loaded_ready;
    struct CachedRecord {
        std::unique_ptr<Loaded> value;  // null after loading if malformed
        bool loading = true;
        bool waited = false;
    };
    mutable std::unordered_map<size_t, CachedRecord> loaded;  // by index position

    enum class Record { ok, malformed, unreadable };

    const ShaderInfo* finish_record(size_t at, std::unique_ptr<Loaded> data, Record status) const {
        bool waited;
        const ShaderInfo* info = nullptr;
        {
            const std::lock_guard lock(loaded_mutex);
            const auto it = loaded.find(at);
            auto& cached = it->second;
            waited = cached.waited;
            if (status == Record::unreadable) {
                loaded.erase(it);  // a later reader can try again
            } else {
                if (status == Record::ok) {
                    cached.value = std::move(data);
                    info = &cached.value->info;
                }
                cached.loading = false;
            }
        }
        if (waited) loaded_ready.notify_all();
        return info;
    }

    bool read_at(uint64_t position, void* destination, size_t size) const {
        if (!whole.empty()) {
            std::memcpy(destination, whole.data() + position, size);
            return true;
        }
        const auto in_use = [this] {
            const std::lock_guard lock(file_mutex);
            return file;
        };
        const auto from = in_use();
        if (from && from->read(position, destination, size)) return true;
        // (A drive that was pulled out and put back: the file has to be opened anew.)
        const auto again = path.empty() ? nullptr : OpenFile::open(path);
        if (!again || !from || again->size() != from->size() || !again->read(position, destination, size)) return false;
        const std::lock_guard lock(file_mutex);
        file = again;
        return true;
    }

    Record read_record(const IndexEntry& entry, Loaded& out, HashStage hash_it = nullptr) const {
        const size_t count = entry.bytes / sizeof(uint32_t);
        const uint8_t* const in_place = whole.empty() ? nullptr : whole.data() + entry.offset;
        std::span<const uint32_t> words;
        if (in_place && reinterpret_cast<uintptr_t>(in_place) % alignof(uint32_t) == 0) {
            words = {reinterpret_cast<const uint32_t*>(in_place), count};
        } else {
            out.words.resize(count);
            if (!read_at(entry.offset, out.words.data(), entry.bytes)) return Record::unreadable;
            words = out.words;
        }
        if (!parse_record(words, count, out)) return Record::malformed;
        if (hash_it) hash_it(out.info);
        // (The game's, from a file that isn't mapped: its code isn't held, or a first start would hold the whole pack's.)
        if (!kept_path.empty() && !out.words.empty()) let_code_go(entry.offset, out);
        return Record::ok;
    }

    // A record's SPIR-V alone, when it is wanted.
    struct Late final : ShaderCodeSource {
        const State* from;
        uint64_t offset;
        size_t count;
        Late(const State* f, uint64_t o, size_t n) : from(f), offset(o), count(n) {}
        ShaderCode read() const override {
            ShaderCode code;
            const uint8_t* const in_place = from->whole.empty() ? nullptr : from->whole.data() + offset;
            if (in_place && reinterpret_cast<uintptr_t>(in_place) % alignof(uint32_t) == 0) {
                code.words = {reinterpret_cast<const uint32_t*>(in_place), count};
            } else {
                code.own.resize(count);
                if (from->read_at(offset, code.own.data(), count * sizeof(uint32_t))) code.words = code.own;
            }
            return code;
        }
    };

    void let_code_go(uint64_t offset, Loaded& out) const {
        const size_t code = out.info.spirv.size(), before = out.words.size() - code;
        out.words.resize(before), out.words.shrink_to_fit();
        out.late = std::make_shared<Late>(this, offset + before * sizeof(uint32_t), code);
        out.info.spirv = {};
        out.info.late = out.late.get();
    }

    Record kept_record(size_t at, Loaded& out) const {
        const KeptEntry& k = kept[at];
        const size_t total = index[at].bytes / sizeof(uint32_t);
        if (!k.words || k.words >= total || !parse_record(std::span(kept_words).subspan(k.at, k.words), total, out)) return Record::malformed;
        out.late = std::make_shared<Late>(this, index[at].offset + k.words * sizeof(uint32_t), total - k.words);
        out.info.late = out.late.get();
        out.info.kept_hash.set(k.lo, k.hi);
        return Record::ok;
    }

    // Which pack this is: where it lies, its size and date, and its index (each record's key, place and length).
    void identify(uint64_t size) {
        std::error_code none;
        const auto where = std::filesystem::absolute(path, none).u8string();
        const int64_t date = std::filesystem::last_write_time(path, none).time_since_epoch().count();
        Sha256 all;
        const auto add = [&all](const auto& v) { all.update({reinterpret_cast<const uint8_t*>(&v), sizeof v}); };
        add(kVersion), add(kStageHashVersion), add(size), add(date);
        all.update({reinterpret_cast<const uint8_t*>(where.data()), where.size()});
        for (const IndexEntry& e : index) all.update(e.key), add(e.offset), add(e.bytes);
        identity = all.finish();
    }

    bool load_kept() {
        std::ifstream in(kept_path, std::ios::binary | std::ios::ate);
        if (!in) return false;
        const std::streamoff size = in.tellg();
        if (size < std::streamoff(kKeptHead + 32) || size > (64 << 20)) return false;
        std::vector<uint8_t> b(static_cast<size_t>(size));
        if (!in.seekg(0) || !in.read(reinterpret_cast<char*>(b.data()), size)) return false;
        const std::span all = std::span<const uint8_t>(b).first(b.size() - 32);
        const uint32_t records = load<uint32_t>(b.data() + 40), words = load<uint32_t>(b.data() + 44);
        if (std::memcmp(b.data(), kKeptMagic, 8) != 0 || std::memcmp(b.data() + 8, identity.data(), 32) != 0 || records != index.size() ||
            all.size() != kKeptHead + uint64_t{records} * kKeptEntry + uint64_t{words} * 4 ||
            std::memcmp(sha256(all).data(), b.data() + all.size(), 32) != 0)
            return false;
        std::vector<KeptEntry> entries(records);
        size_t at = 0;
        const uint8_t* e = b.data() + kKeptHead;
        for (KeptEntry& k : entries) {
            k = {load<uint64_t>(e), load<uint64_t>(e + 8), load<uint32_t>(e + 16), at};
            at += k.words, e += kKeptEntry;
        }
        if (at != words) return false;
        kept_words.resize(words);
        if (words) std::memcpy(kept_words.data(), e, size_t{words} * 4);
        kept = std::move(entries);
        return true;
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

std::expected<ShaderPack, std::string> ShaderPack::open(const std::filesystem::path& path, const std::filesystem::path& kept,
                                                         HashStage hash) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return std::unexpected("not a regular shader pack file: " + path_label(path));
    auto state = std::make_unique<State>();
    state->file = OpenFile::open(path);
    if (!state->file) return std::unexpected("cannot open " + path_label(path));
    const uint64_t size = state->file->size();
    uint8_t header[kHeaderBytes] = {};
    auto read_at = [&](uint64_t at, uint8_t* out, size_t n) { return state->file->read(at, out, n); };
    if (size < kHeaderBytes || !read_at(0, header, kHeaderBytes)) return std::unexpected("shader pack too short");
    auto index = read_index(header, size, read_at);
    if (!index) return std::unexpected(index.error() + ": " + path_label(path));
    state->index = std::move(*index);
    state->path = path, state->kept_path = kept, state->hash = hash;
    if (!kept.empty()) {
        state->identify(size);
        state->load_kept();
    }
    if (state->view.open(*state->file, path)) {
        state->whole = state->view.bytes();
        state->file.reset();
    }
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
    state->whole = state->bytes;
    return ShaderPack(std::move(state));
}

size_t ShaderPack::size() const { return state_ ? state_->index.size() : 0; }

std::expected<Stage, ShaderError> ShaderPack::record_stage(const ShaderKey& key) const {
    if (!state_) return std::unexpected(ShaderError::not_in_pack);
    const auto& index = state_->index;
    const auto it = std::ranges::lower_bound(index, key, {}, &IndexEntry::key);
    if (it == index.end() || it->key != key) return std::unexpected(ShaderError::not_in_pack);
    if (!state_->kept.empty()) {
        const auto& record = state_->kept[size_t(it - index.begin())];
        if (record.words && record.words < it->bytes / sizeof(uint32_t)) {
            const uint32_t stage = state_->kept_words[record.at];
            if (stage <= uint32_t(Stage::compute)) return Stage(stage);
        }
    }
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

bool ShaderPack::from_kept() const { return state_ && !state_->kept.empty(); }

bool ShaderPack::keep() const try {
    if (!state_ || state_->kept_path.empty() || !state_->kept.empty() || state_->index.empty()) return false;
    std::vector<const Loaded*> records;
    {
        const std::lock_guard lock(state_->loaded_mutex);
        if (state_->loaded.size() != state_->index.size()) return false;
        records.reserve(state_->index.size());
        for (size_t k = 0; k < state_->index.size(); ++k) {
            const auto found = state_->loaded.find(k);
            if (found == state_->loaded.end() || found->second.loading) return false;
            records.push_back(found->second.value.get());
        }
    }
    // Completed records stay alive until the pack is destroyed, so writing the sidecar needn't hold the lookup lock.
    std::vector<uint8_t> out(kKeptHead + records.size() * kKeptEntry);
    size_t words = 0;
    for (size_t k = 0; k < records.size(); ++k) {
        uint64_t hash[2] = {};
        uint32_t before = 0;
        if (const auto* record = records[k]) {
            const ShaderInfo& i = record->info;
            if (!i.kept_hash.get(hash[0], hash[1])) return false;
            const std::vector<uint32_t>& held = record->words;
            const uint32_t* words_at = held.data();
            if (i.late) before = uint32_t(held.size());
            else before = uint32_t(state_->index[k].bytes / sizeof(uint32_t) - i.spirv.size()), words_at = i.spirv.data() - before;
            const auto* const from = reinterpret_cast<const uint8_t*>(words_at);
            out.insert(out.end(), from, from + before * sizeof(uint32_t));
            // (The images are the last of those words, eight each, the flags last.)
            for (size_t n = i.images.size(), at = out.size(); n--; at -= 8 * sizeof(uint32_t))
                std::memcpy(out.data() + at - sizeof(uint32_t), &i.images[n].flags, sizeof(uint32_t));
        }
        uint8_t* const e = out.data() + kKeptHead + k * kKeptEntry;
        std::memcpy(e, hash, sizeof hash), std::memcpy(e + 16, &before, 4);
        words += before;
    }
    const uint32_t counts[2] = {uint32_t(state_->index.size()), uint32_t(words)};
    std::memcpy(out.data(), kKeptMagic, 8);
    std::memcpy(out.data() + 8, state_->identity.data(), 32);
    std::memcpy(out.data() + 40, counts, sizeof counts);
    const auto sum = sha256(out);
    out.insert(out.end(), sum.begin(), sum.end());
    // Beside it first, then over it: a start cut short leaves the old file or the new one.
    std::error_code error;
    std::filesystem::create_directories(state_->kept_path.parent_path(), error);
    auto fresh = state_->kept_path;
    fresh += ".new";
    bool written = false;
    if (std::ofstream file(fresh, std::ios::binary | std::ios::trunc); file) {
        file.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
        file.close();
        written = bool(file);
    }
    if (written) std::filesystem::rename(fresh, state_->kept_path, error);
    if (written && !error) return true;
    std::filesystem::remove(fresh, error);
    return false;
} catch (const std::exception&) {  // (no memory, a name the system can't convert: the next start reads the pack again)
    return false;
}

uint64_t ShaderPack::read_ahead(std::span<const ShaderKey> keys, const std::atomic<bool>& stop) const {
    if (!state_ || state_->path.empty() || keys.empty() || stop.load(std::memory_order_relaxed)) return 0;
    const auto& index = state_->index;
    std::vector<std::pair<uint64_t, uint64_t>> parts;
    parts.reserve(keys.size());
    if (keys.size() >= index.size() && std::ranges::is_sorted(keys)) {
        // The first load asks for the whole sorted index. Walk both lists once.
        auto key = keys.begin();
        for (const IndexEntry& entry : index) {
            while (key != keys.end() && *key < entry.key) ++key;
            if (key == keys.end()) break;
            if (*key == entry.key) parts.emplace_back(entry.offset, entry.offset + entry.bytes);
        }
    } else {
        for (const ShaderKey& key : keys)
            if (const auto it = std::ranges::lower_bound(index, key, {}, &IndexEntry::key); it != index.end() && it->key == key)
                parts.emplace_back(it->offset, it->offset + it->bytes);
    }
    if (parts.empty() || stop.load(std::memory_order_relaxed)) return 0;
    std::ranges::sort(parts);
    // Four requests under way at once, in the file's order: a solid-state drive answers them together, a hard disk picks
    // them up in one go. (On a USB drive, 30 MB in 1100 places: half the time of one after the other.)
    constexpr uint64_t kNear = 16 << 10, kPiece = 1 << 20;  // a small gap read over is quicker than one gone over
    std::vector<std::pair<uint64_t, size_t>> pieces;
    for (size_t k = 0; k < parts.size();) {
        uint64_t at = parts[k].first, end = parts[k].second;
        for (++k; k < parts.size() && parts[k].first <= end + kNear; ++k) end = std::max(end, parts[k].second);
        for (; at < end; at += kPiece) pieces.emplace_back(at, size_t(std::min(kPiece, end - at)));
    }
    if (pieces.empty() || stop.load(std::memory_order_relaxed)) return 0;
    const auto in = OpenFile::open(state_->path);
    if (!in) return 0;
    std::atomic<size_t> next{0};
    std::atomic<uint64_t> done{0};
    const auto read = [&]() noexcept {
        if (stop.load(std::memory_order_relaxed)) return;
        const std::unique_ptr<uint8_t[]> room(new (std::nothrow) uint8_t[kPiece]);
        for (size_t k; room && !stop && (k = next.fetch_add(1)) < pieces.size();) {
            if (!in->read(pieces[k].first, room.get(), pieces[k].second)) return;
            done += pieces[k].second;
        }
    };
    std::vector<std::thread> more;
    try {
        more.reserve(3);
        while (more.size() < 3 && more.size() + 1 < pieces.size()) more.emplace_back(read);
    } catch (const std::exception&) {  // (fewer at once, then)
    }
    read();
    for (std::thread& t : more) t.join();
    return done;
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
    {
        std::unique_lock lock(state_->loaded_mutex);
        for (;;) {
            const auto [slot, first] = state_->loaded.try_emplace(at);
            if (first) break;
            auto& cached = slot->second;
            if (!cached.loading) {
                if (cached.value) return &cached.value->info;
                return std::unexpected(ShaderError::bad_record);
            }
            cached.waited = true;
            state_->loaded_ready.wait(lock);
        }
    }
    std::unique_ptr<Loaded> loaded;
    State::Record status;
    try {
        loaded = std::make_unique<Loaded>();
        status = state_->kept.empty() ? state_->read_record(*it, *loaded, state_->hash) : state_->kept_record(at, *loaded);
    } catch (...) {
        state_->finish_record(at, nullptr, State::Record::unreadable);
        throw;
    }
    if (const auto* info = state_->finish_record(at, std::move(loaded), status)) return info;
    return std::unexpected(ShaderError::bad_record);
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

std::expected<const ShaderInfo*, ShaderError> translate_shader(const ShaderPack& pack, std::span<const uint8_t> control,
                                                               std::span<const uint8_t> code,
                                                               std::optional<ShaderKey>* key) {
    if (key) key->reset();
    if (control.size() < kControlSectionMin) return std::unexpected(ShaderError::bad_control);
    const uint32_t size = code_block_size(control.data());
    if (!size || size > (64u << 20) || size > code.size()) return std::unexpected(ShaderError::bad_control);
    const ShaderKey lookup = shader_key(code.first(size));
    if (key) *key = lookup;
    auto shader = pack.find(lookup);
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
