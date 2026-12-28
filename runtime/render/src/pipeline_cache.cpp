// The pipelines' files (pipeline_store.hpp): content hashes, the cache file and the journal of states, the saver
// thread, the options and the counts.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <string_view>

#include "pipeline_store.hpp"
#include "qilin/host/cache_file.hpp"
#include "qilin/host/paths.hpp"
#include "qilin/host/vulkan.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/options.hpp"

namespace nx::render::detail {

namespace {

constexpr uint64_t kM1 = 0x87c37b91114253d5ull, kM2 = 0x4cf5ad432745937full, kM3 = 0xff51afd7ed558ccdull,
                   kM4 = 0xc4ceb9fe1a85ec53ull;

uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
uint64_t fmix(uint64_t k) {
    k ^= k >> 33;
    k *= kM3;
    k ^= k >> 33;
    k *= kM4;
    k ^= k >> 33;
    return k;
}

// Bumped when what a hash covers or the files' layout changes: older files are then started again. The cache's also when
// the renderer makes its pipelines or their layouts another way: none of the driver's old ones is found again then, and
// they stayed in the file for good, read and kept in memory at every start (19 of 41 MB after the descriptors' change).
constexpr uint32_t kHashVersion = nx::gpu::kStageHashVersion;
constexpr uint32_t kCacheVersion = 2, kJournalVersion = 3;
constexpr char kCacheMagic[8] = {'T', 'O', 'A', 'D', 'P', 'L', 'C', 0};
constexpr char kJournalMagic[8] = {'T', 'O', 'A', 'D', 'P', 'L', 'K', 0};
constexpr auto kSaveInterval = std::chrono::seconds(20);

struct CacheHeader {
    char magic[8];
    uint32_t version, header_size;
    uint32_t vendor, device, driver_version, reserved;
    uint8_t device_uuid[16], driver_uuid[16], cache_uuid[16];
    uint64_t data_size, checksum;
};
static_assert(sizeof(CacheHeader) == 96);

struct JournalHeader {
    char magic[8];
    uint32_t version, record_size, key_size, hash_version;
    uint32_t caps, reserved;  // the DynamicCaps the keys were made under
};
static_assert(sizeof(JournalHeader) == 32);
static_assert(sizeof(KeyRecord) == 8 + 6 * sizeof(Hash128) + sizeof(PipelineKey), "KeyRecord has padding");
constexpr size_t kRecordBytes = sizeof(KeyRecord) + 8;  // and its checksum

template <class T>
void put(std::string& s, const T& v) {
    s.append(reinterpret_cast<const char*>(&v), sizeof v);
}

std::string hex(std::span<const uint8_t> b) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s;
    for (uint8_t c : b) s += kDigits[c >> 4], s += kDigits[c & 15];
    return s;
}

double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

bool env_off(const char* name) {  // (0, off, false or no)
    const char* v = std::getenv(name);
    const auto on = v ? qilin::rt::parse_switch(v) : std::nullopt;
    return on && !*on;
}

std::mutex g_options_mutex;
PipelineOptions g_options;
std::atomic<const nx::gpu::ShaderPack*> g_pack{nullptr};

}  // namespace

// ---- content hashes ---------------------------------------------------------------------------------------------

void Hasher::bytes(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    n_ += n;
    auto mix = [&](uint64_t w) {
        a_ = rotl(a_ ^ (w * kM1), 31) * kM2;
        b_ = (rotl(b_ + w * kM3, 29) ^ (a_ >> 23)) * kM4;
    };
    for (; n >= 8; b += 8, n -= 8) {
        uint64_t w;
        std::memcpy(&w, b, 8);
        mix(w);
    }
    if (n) {
        uint64_t w = 0;
        std::memcpy(&w, b, n);
        mix(w ^ uint64_t(n) << 56);
    }
}

Hash128 Hasher::done() const {
    const uint64_t lo = fmix(a_ ^ n_);
    return {lo, fmix(b_ ^ rotl(n_, 32) ^ (lo * kM1))};
}

uint64_t hash64(const void* p, size_t n) {
    Hasher h;
    h.bytes(p, n);
    return h.done().lo;
}

Hash128 stage_hash(const nx::gpu::ShaderInfo& i) {
    Hash128 kept;
    if (i.kept_hash.get(kept.lo, kept.hi)) return kept;
    const nx::gpu::ShaderCode code = i.code();
    kept = stage_hash(i, code.words);
    if (!code.words.empty()) i.kept_hash.set(kept.lo, kept.hi);  // (not to be read just now: asked for again, and never noted)
    return kept;
}

Hash128 stage_hash(const nx::gpu::ShaderInfo& i, std::span<const uint32_t> code) {
    Hasher h;
    h.value(kHashVersion);
    h.value(uint32_t(i.stage));
    h.value(i.flags);
    h.value(i.local_size);
    h.value(i.shared_memory);
    h.value(i.input_mask);
    h.value(i.output_mask);
    h.value(i.input_types);
    h.value(i.output_types);
    h.span(i.uniform_buffers);
    h.span(i.storage_buffers);
    h.span(i.textures);
    h.span(i.images);
    h.span(code);
    return h.done();
}

Hash128 program_hash(const KeyRecord& r) {
    Hasher h;
    h.value(r.stage_mask);
    for (uint32_t s = 0; s < 6; ++s)
        if (r.stage_mask >> s & 1) h.value(r.stages[s]);
    return h.done();
}

// ---- the files --------------------------------------------------------------------------------------------------

const char* to_string(CacheRead r) {
    switch (r) {
        case CacheRead::ok: return "loaded";
        case CacheRead::missing: return "none yet";
        case CacheRead::other_device: return "another device's or driver's";
        case CacheRead::old_version: return "an older version's";
        default: return "damaged";
    }
}

namespace {

CacheHeader cache_header(const DeviceIds& ids, std::span<const uint8_t> data) {
    CacheHeader h{};
    std::memcpy(h.magic, kCacheMagic, 8);
    h.version = kCacheVersion;
    h.header_size = sizeof h;
    h.vendor = ids.vendor, h.device = ids.device, h.driver_version = ids.driver_version;
    std::memcpy(h.device_uuid, ids.device_uuid.data(), 16);
    std::memcpy(h.driver_uuid, ids.driver_uuid.data(), 16);
    std::memcpy(h.cache_uuid, ids.cache_uuid.data(), 16);
    h.data_size = data.size();
    h.checksum = hash64(data.data(), data.size());
    return h;
}

DeviceIds header_device(const CacheHeader& header) {
    DeviceIds ids;
    ids.vendor = header.vendor;
    ids.device = header.device;
    ids.driver_version = header.driver_version;
    std::memcpy(ids.device_uuid.data(), header.device_uuid, ids.device_uuid.size());
    std::memcpy(ids.driver_uuid.data(), header.driver_uuid, ids.driver_uuid.size());
    std::memcpy(ids.cache_uuid.data(), header.cache_uuid, ids.cache_uuid.size());
    return ids;
}

CacheRead cache_payload(std::span<const uint8_t> file, const DeviceIds* ids, std::span<const uint8_t>& data) {
    data = {};
    if (file.empty()) return CacheRead::missing;
    CacheHeader h{};
    if (file.size() < sizeof h) return CacheRead::damaged;
    std::memcpy(&h, file.data(), sizeof h);
    if (std::memcmp(h.magic, kCacheMagic, 8) != 0) return CacheRead::damaged;
    if (h.version != kCacheVersion || h.header_size != sizeof h) return CacheRead::old_version;
    if (ids && !(header_device(h) == *ids)) return CacheRead::other_device;
    if (h.data_size != file.size() - sizeof h) return CacheRead::damaged;
    const std::span<const uint8_t> body = file.subspan(sizeof h);
    if (hash64(body.data(), body.size()) != h.checksum) return CacheRead::damaged;
    data = body;
    return CacheRead::ok;
}

void append_record(std::string& bytes, const KeyRecord& r) {
    const uint64_t checksum = hash64(&r, sizeof r);
    const size_t at = bytes.size();
    bytes.resize(at + sizeof r + sizeof checksum);
    std::memcpy(bytes.data() + at, &r, sizeof r);
    std::memcpy(bytes.data() + at + sizeof r, &checksum, sizeof checksum);
}

}  // namespace

std::string encode_cache(const DeviceIds& ids, std::span<const uint8_t> data) {
    const auto header = cache_header(ids, data);
    std::string bytes;
    bytes.reserve(sizeof header + data.size());
    put(bytes, header);
    if (!data.empty()) bytes.append(reinterpret_cast<const char*>(data.data()), data.size());
    return bytes;
}

CacheRead decode_cache(std::span<const uint8_t> file, const DeviceIds& ids, std::vector<uint8_t>& data) {
    std::span<const uint8_t> body;
    const CacheRead result = cache_payload(file, &ids, body);
    if (result == CacheRead::ok && !body.empty()) data.assign(body.begin(), body.end());
    else data.clear();
    return result;
}

std::string encode_journal_header(uint32_t caps) {
    JournalHeader h{};
    h.caps = caps;
    std::memcpy(h.magic, kJournalMagic, 8);
    h.version = kJournalVersion;
    h.record_size = uint32_t(kRecordBytes);
    h.key_size = uint32_t(sizeof(PipelineKey));
    h.hash_version = kHashVersion;
    std::string s;
    put(s, h);
    return s;
}

std::string encode_record(const KeyRecord& r) {
    std::string s;
    s.reserve(kRecordBytes);
    append_record(s, r);
    return s;
}

static JournalRead read_journal(std::span<const uint8_t> file, uint32_t caps, std::vector<KeyRecord>* out) {
    if (out) out->clear();
    JournalRead r;
    JournalHeader h{};
    if (file.size() < sizeof h) return r;
    std::memcpy(&h, file.data(), sizeof h);
    if (std::memcmp(h.magic, kJournalMagic, 8) != 0 || h.version != kJournalVersion ||
        h.record_size != kRecordBytes || h.key_size != sizeof(PipelineKey) || h.hash_version != kHashVersion ||
        h.caps != caps)
        return r;
    r.header_ok = true;
    size_t at = sizeof h;
    r.good = at;
    for (; at < file.size(); at += kRecordBytes) {
        if (file.size() - at < kRecordBytes) {
            ++r.dropped;  // cut short
            break;
        }
        KeyRecord rec;
        uint64_t sum = 0;
        std::memcpy(&rec, file.data() + at, sizeof rec);
        std::memcpy(&sum, file.data() + at + sizeof rec, 8);
        if (sum != hash64(&rec, sizeof rec) || rec.compute > 1 || (rec.stage_mask >> 6)) {
            const size_t remaining = file.size() - at;
            r.dropped += remaining / kRecordBytes + (remaining % kRecordBytes != 0);
            break;
        }
        if (out) out->push_back(rec);
        r.good = at + kRecordBytes;
    }
    return r;
}

JournalRead decode_journal(std::span<const uint8_t> file, uint32_t caps, std::vector<KeyRecord>& out) {
    return read_journal(file, caps, &out);
}

bool read_file(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    out.clear();
    std::error_code ec;
    if (!qilin::rt::valid_file_path(path) || !std::filesystem::is_regular_file(path, ec)) return false;
    // (A file a scanner holds for a moment is waited for: taken for missing, the whole cache was made and stored anew.)
    const std::unique_ptr<FILE, int (*)(FILE*)> in(qilin::rt::open_held_file(path, "rb"), std::fclose);
    if (!in || !qilin::rt::seek_file(in.get(), 0, SEEK_END)) return false;
    const int64_t n = qilin::rt::tell_file(in.get());
    if (n < 0 || static_cast<uint64_t>(n) > out.max_size() || !qilin::rt::seek_file(in.get(), 0, SEEK_SET)) return false;
    try {
        out.resize(static_cast<size_t>(n));
    } catch (const std::bad_alloc&) {
        return false;
    }
    if (n && std::fread(out.data(), 1, out.size(), in.get()) != out.size()) return out.clear(), false;
    return true;
}

// ---- the store's files ------------------------------------------------------------------------------------------

void PipelineStore::open_files() {
    auto id = vk<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
    auto p2 = vk<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    p2.pNext = &id;
    vkGetPhysicalDeviceProperties2(gpu_.physical, &p2);
    ids_.vendor = p2.properties.vendorID, ids_.device = p2.properties.deviceID;
    ids_.driver_version = p2.properties.driverVersion;
    std::memcpy(ids_.device_uuid.data(), id.deviceUUID, 16);
    std::memcpy(ids_.driver_uuid.data(), id.driverUUID, 16);
    std::memcpy(ids_.cache_uuid.data(), p2.properties.pipelineCacheUUID, 16);

    std::vector<uint8_t> cache_file;
    std::span<const uint8_t> data;
    if (options_.disk_cache) {
        std::filesystem::path folder = qilin::native_path(options_.folder);
        // The data folder once the program has named itself (a test that hasn't keeps nothing on disk).
        if (folder.empty() && (std::getenv("TOAD_SAVE_DIR") || std::getenv("QILIN_SAVE_DIR") || std::strcmp(qilin::host::app_title(), "QilinRecomp")))
            folder = qilin::host::user_folder() / "pipelines";
        std::error_code ec;
        const std::string name_for_error = qilin::utf8_path(folder);
        if (qilin::rt::valid_file_path(folder)) {
            folder = std::filesystem::absolute(folder, ec);
            if (!ec) std::filesystem::create_directories(folder, ec);
        } else {
            folder.clear();
        }
        if (folder.empty() || ec) {
            if (!name_for_error.empty())
                qilin::host::note("render: no pipeline cache: can't prepare %s", name_for_error.c_str());
            options_.disk_cache = false;
        } else {
            const std::string name = hex(ids_.device_uuid);
            cache_path_ = folder / (name + ".cache");
            journal_path_ = folder / (name + ".keys");
            drawn_path_ = folder / "drawn.manifest";  // (every device's)
            keep_drawn_ = true;
        }
    }
    if (options_.disk_cache) {
        const auto t0 = std::chrono::steady_clock::now();
        read_file(cache_path_, cache_file);
        CacheRead r = cache_payload(cache_file, &ids_, data);
        if (r == CacheRead::ok && !gpu_.pipeline_cache_fits(data.data(), data.size())) r = CacheRead::other_device;
        if (r != CacheRead::ok) data = {};
        cache_rejected_ = r != CacheRead::ok && r != CacheRead::missing;
        if (cache_rejected_) cache_dirty_ = true;  // written again at the first save
        cache_loaded_bytes_ = data.size();
        if (r == CacheRead::ok) {
            CacheHeader header;
            std::memcpy(&header, cache_file.data(), sizeof header);
            cache_on_disk_ = header.checksum;
        }

        std::vector<KeyRecord> records;
        std::vector<uint8_t> file;
        read_file(journal_path_, file);
        const JournalRead j = decode_journal(file, caps_.bits(), records);
        record_dropped_ = j.dropped;
        size_t kept = sizeof(JournalHeader);
        for (size_t i = 0; i < records.size(); ++i) {
            const KeyRecord& rec = records[i];
            const Hash128 h = program_hash(rec);
            if (!(rec.compute ? known_compute_.insert(h).second : known_.insert(rec.key).second)) continue;
            recorded_[h].push_back(rec);
            const size_t incoming = sizeof(JournalHeader) + i * kRecordBytes;
            if (kept != incoming) std::memmove(file.data() + kept, file.data() + incoming, kRecordBytes);
            kept += kRecordBytes;
            ++record_loaded_;
        }
        const auto duplicates = records.size() - record_loaded_;
        journal_rewrite_ = !j.header_ok || j.dropped || duplicates;
        if (j.header_ok) journal_base_.assign(reinterpret_cast<const char*>(file.data()), kept);
        else journal_base_ = encode_journal_header(caps_.bits());
        cache_load_ms_ = ms_since(t0);
        qilin::host::note("render: pipeline cache %s (%llu bytes), %llu recorded states%s%s, %.1f ms", to_string(r),
                     static_cast<unsigned long long>(data.size()), static_cast<unsigned long long>(record_loaded_),
                     record_dropped_ ? " (damaged records dropped)" : "",
                     duplicates ? " (duplicate records dropped)" : "", cache_load_ms_);
    }

    auto ci = vk<VkPipelineCacheCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO);
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    VkResult created = vkCreatePipelineCache(gpu_.device, &ci, nullptr, &cache_);
    if (created != VK_SUCCESS && created != VK_ERROR_DEVICE_LOST && ci.initialDataSize) {
        ci.initialDataSize = 0, ci.pInitialData = nullptr;  // data the driver refuses after all: start empty
        cache_loaded_bytes_ = 0;
        cache_rejected_ = true;
        cache_dirty_ = true;
        created = vkCreatePipelineCache(gpu_.device, &ci, nullptr, &cache_);
    }
    qilin::host::check(created, "vkCreatePipelineCache");
    if (options_.disk_cache) {
        try {
            saver_ = std::thread([this] { saver(); });
        } catch (const std::exception& e) {
            qilin::host::note("render: pipeline cache background saves disabled: %s", e.what());
        }
    }
}

void PipelineStore::record(const ProgramTemplate& t, const PipelineKey* key) {
    if (!options_.disk_cache || t.in_place) return;
    KeyRecord r;
    r.compute = key ? 0 : 1;
    r.stage_mask = t.stage_mask;
    r.stages = t.stage_hashes;
    if (key) r.key = *key;
    std::lock_guard lock(mutex_);
    if (key) {
        if (!known_.insert(*key).second) return;
    } else if (!known_compute_.insert(t.content).second) {
        return;
    }
    try {
        append_record(journal_new_, r);
    } catch (...) {
        if (key) known_.erase(*key);
        else known_compute_.erase(t.content);
        throw;
    }
    recorded_count_.fetch_add(1, std::memory_order_relaxed);
}

void PipelineStore::tick() {
    if (const nx::gpu::ShaderPack* pack = shader_pack(); pack && !pack_started_) use_pack(pack);
    // (Not as soon as it has built everything: what it notes for the next start is still to be written, half a second on a
    // busy disk, which the picture stood still for.)
    if (prebuild_.joinable() && prebuild_ended_.load(std::memory_order_acquire)) prebuild_.join();
    hold_quiet_.store(loading(), std::memory_order_relaxed);
    if (!quiet_started_ && library_ && options_.quietly && created_any_ && !prebuilding_.load(std::memory_order_acquire) && !loading()) {
        quiet_started_ = true;
        try {
            quiet_ = std::thread([this, made = seen_programs_] {
                try {
                    build_quietly(made);
                } catch (const std::exception& e) {  // (no memory: what is left is built at its first draw)
                    qilin::host::note("render: the undrawn programs' building stopped: %s", e.what());
                }
            });
        } catch (const std::exception&) {}  // (no thread to be had: the same)
    }
    if (!options_.disk_cache) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last_save_ask_ < kSaveInterval) return;
    std::lock_guard lock(mutex_);
    if (journal_new_.empty() && !journal_rewrite_ && (drawn_new_.empty() || !manifest_known_) && !cache_dirty_.load(std::memory_order_relaxed)) return;
    if (save_failures_.given_up()) return;
    last_save_ask_ = now;
    save_asked_ = true;
    save_wake_.notify_one();
}

void PipelineStore::saver() {
    lower_this_thread();  // (tens of megabytes copied, summed and written while the game plays)
    for (;;) {
        {
            std::unique_lock lock(mutex_);
            save_wake_.wait(lock, [&] { return save_asked_ || save_stop_; });
            if (save_stop_) return;
            save_asked_ = false;
        }
        try {
            write_files(false);
        } catch (const std::exception& e) {  // (no memory for the copy: the next save tries again)
            qilin::host::note("render: the pipelines' files weren't written: %s", e.what());
        }
    }
}

bool PipelineStore::save_now() { return write_files(true); }

bool PipelineStore::write_files(bool final_save) {
    if (!options_.disk_cache || !cache_) return true;
    std::lock_guard save(save_mutex_);
    if (forget_.load()) {
        if (!final_save) return true;
        std::error_code ec;
        const bool cache_gone = std::filesystem::remove(cache_path_, ec) || !ec;
        const bool keys_gone = std::filesystem::remove(journal_path_, ec) || !ec;
        std::filesystem::remove(drawn_path_, ec);
        qilin::host::note("render: the pipeline cache was %s, as asked in the settings",
                     cache_gone && keys_gone ? "deleted" : "to be deleted and could not be");
        return cache_gone && keys_gone;
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::string fresh;
    bool rewrite = false;
    {
        std::lock_guard lock(mutex_);
        fresh.swap(journal_new_);
        rewrite = journal_rewrite_;
    }
    bool keys_ok = true;
    if (rewrite || !fresh.empty()) {
        const size_t previous_size = journal_base_.size();
        try {
            journal_base_ += fresh;
            keys_ok = qilin::host::cache_file::write(journal_path_, journal_base_);
        } catch (const std::exception&) {  // (no memory: the records stay for the next save, not lost with this one)
            keys_ok = false;
        }
        if (!keys_ok) journal_base_.resize(previous_size);
        std::lock_guard lock(mutex_);
        if (keys_ok) journal_rewrite_ = false;
        else journal_new_.insert(0, fresh);  // tried again at the next save
    }

    bool drawn_ok = true;
    if (take_drawn() || drawn_dirty_) {
        std::string text;
        {
            std::lock_guard lock(mutex_);
            text = encode_drawn(drawn_);
        }
        drawn_ok = qilin::host::cache_file::write(drawn_path_, text);
        drawn_dirty_ = !drawn_ok;
    }

    bool cache_ok = true;
    uint64_t bytes = 0;
    if (cache_dirty_.exchange(false) && !device_lost_.load(std::memory_order_relaxed)) {
        // A pipeline made from here on marks the cache dirty again.
        std::vector<uint8_t> data;
        cache_ok = false;
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            size_t size = 0;
            const VkResult sized = report_creation(vkGetPipelineCacheData(gpu_.device, cache_, &size, nullptr),
                                                   "vkGetPipelineCacheData");
            if (sized != VK_SUCCESS || !size || size > data.max_size()) break;
            try {
                data.resize(size);
            } catch (const std::bad_alloc&) {
                break;
            }
            if (device_lost_.load(std::memory_order_relaxed)) break;
            const VkResult result = report_creation(vkGetPipelineCacheData(gpu_.device, cache_, &size, data.data()),
                                                    "vkGetPipelineCacheData");
            if (result == VK_INCOMPLETE) continue;
            if (result == VK_SUCCESS && size && size <= data.size()) {
                data.resize(size);
                cache_ok = true;
            }
            break;
        }
        if (cache_ok) {
            const auto header = cache_header(ids_, data);
            const std::string_view parts[] = {
                {reinterpret_cast<const char*>(&header), sizeof header},
                {reinterpret_cast<const char*>(data.data()), data.size()},
            };
            // (Not forced to the disk: the header's checksum finds a damaged one, and it is only built again.)
            // What the file holds already (every pipeline came from it, as at any start but the first) isn't written again.
            std::error_code ec;
            if (header.checksum != cache_on_disk_ ||
                std::filesystem::file_size(cache_path_, ec) != sizeof header + data.size() || ec) {
                cache_on_disk_ = 0;
                cache_ok = qilin::host::cache_file::write_parts(cache_path_, parts, false);
                if (cache_ok) cache_on_disk_ = header.checksum, bytes = sizeof header + data.size();
            }
        }
        if (!cache_ok && !device_lost_.load(std::memory_order_relaxed)) cache_dirty_ = true;
    }
    const bool ok = keys_ok && drawn_ok && cache_ok;
    if (bytes) cache_saved_bytes_ = bytes;
    saves_.fetch_add(1, std::memory_order_relaxed);
    save_ns_ = uint64_t(ms_since(t0) * 1e6);
    bool gave_up = false;
    {
        std::lock_guard lock(mutex_);
        gave_up = save_failures_.record(keys_ok && drawn_ok && (cache_ok || device_lost_.load(std::memory_order_relaxed)));
    }
    if (gave_up)
        qilin::host::note("render: the pipeline cache can't be saved in %s: not tried again this session",
                     qilin::utf8_path(cache_path_.parent_path()).c_str());
    else if (final_save && bytes)
        qilin::host::note("render: pipeline cache saved (%llu bytes, %.1f ms)",
                     static_cast<unsigned long long>(bytes), ms_since(t0));
    return ok;
}

PipelineStats PipelineStore::stats() const {
    PipelineStats s;
    s.graphics = graphics_built_.n, s.graphics_ms = graphics_built_.ms();
    s.compute = compute_built_.n, s.compute_ms = compute_built_.ms();
    s.failed = failed_;
    s.slowest_ms = double(slowest_ns_.load()) / 1e6;
    s.libraries = libraries_built_.n, s.libraries_ms = libraries_built_.ms();
    s.links = links_.n, s.links_ms = links_.ms();
    s.optimized = optimized_.n, s.optimized_ms = optimized_.ms();
    s.waited = waited_.n, s.waited_ms = waited_.ms();
    s.skipped = skipped_, s.substituted = substituted_;
    s.inline_links = inline_links_.n, s.inline_links_ms = inline_links_.ms();
    s.frames = frames_, s.waited_frames = waited_frames_, s.incomplete_frames = incomplete_frames_;
    s.worst_frame_ms = worst_frame_ms_, s.worst_stall_ms = worst_stall_ms_;
    s.looked_ahead = expected_;
    s.gameplay_waits = gameplay_waited_.n, s.gameplay_waits_ms = gameplay_waited_.ms();
    s.gameplay_waited_frames = gameplay_waited_frames_, s.worst_gameplay_stall_ms = worst_gameplay_stall_ms_;
    s.worst_gameplay_frame_ms = worst_gameplay_frame_ms_, s.worst_gameplay_frame = worst_gameplay_frame_;
    s.programs_created = programs_created_, s.programs_new = programs_new_, s.built_at_load = built_at_load_;
    s.prebuild_jobs = prebuild_total_, s.prebuild_done = prebuild_done_;
    s.prebuild_ms = double(prebuild_ns_.load()) / 1e6;
    s.prebuild_threads = prebuild_threads_used_;
    if (!prebuilding_.load(std::memory_order_acquire))
        s.manifest_states = manifest_states_, s.manifest_resolved = manifest_resolved_, s.unseen_built = unseen_built_;
    s.undrawn_built = parts_ahead_.load(std::memory_order_relaxed);
    s.prewarmed = prewarmed_;
    s.recorded = recorded_count_;
    s.record_loaded = record_loaded_, s.record_dropped = record_dropped_;
    s.cache_loaded_bytes = cache_loaded_bytes_, s.cache_load_ms = cache_load_ms_;
    s.cache_saved_bytes = cache_saved_bytes_, s.saves = saves_, s.cache_save_ms = double(save_ns_.load()) / 1e6;
    s.cache_rejected = cache_rejected_;
    s.modules_prewarmed = modules_prewarmed_.n, s.modules_ms = modules_prewarmed_.ms();
    s.pack_indexed = pack_indexed_.n, s.pack_index_ms = pack_indexed_.ms();
    s.dynamic_recorded = dynamic_recorded_, s.dynamic_skipped = dynamic_skipped_;
    s.library = library_;
    s.dynamic_caps = caps_.bits();
    s.threads = queue_ ? queue_->threads() : 0;
    return s;
}

// ---- options ----------------------------------------------------------------------------------------------------

PipelineOptions effective_pipeline_options() {
    PipelineOptions o = pipeline_options();
    if (const char* v = std::getenv("TOAD_PIPELINES"); v && *v) {
        const std::string_view m(v);
        o.missing = m == "skip" ? MissingPipeline::skip : m == "wait" ? MissingPipeline::wait : MissingPipeline::closest;
    }
    if (env_off("TOAD_PIPELINE_CACHE")) o.disk_cache = false;
    if (env_off("TOAD_PIPELINE_LIBRARY")) o.pipeline_library = false;
    if (env_off("TOAD_PIPELINE_DYNAMIC")) o.dynamic_state = false;
    if (env_off("TOAD_PIPELINE_PREWARM")) o.prewarm = false;
    if (const auto path = qilin::rt::environment_path("TOAD_PIPELINE_MANIFEST"); !path.empty()) {
        if (path == "0") o.manifest = false;
        else o.manifest_file = qilin::utf8_path(path);
    }
    if (const auto path = qilin::rt::environment_path("TOAD_PIPELINE_MANIFEST_OUT"); !path.empty())
        o.manifest_out = qilin::utf8_path(path);
    o.unseen = qilin::rt::env_switch("TOAD_PIPELINE_UNSEEN", o.unseen);
    o.undrawn = qilin::rt::env_switch("TOAD_PIPELINE_UNDRAWN", o.undrawn);
    o.quietly = qilin::rt::env_switch("TOAD_PIPELINE_QUIETLY", o.quietly);
    o.load_frames = qilin::rt::env_integer<uint32_t>("TOAD_PIPELINE_LOAD_FRAMES").value_or(o.load_frames);
    if (env_off("TOAD_PIPELINE_PROGRESS")) o.progress_bar = false;
    o.prewarm_modules = qilin::rt::env_switch("TOAD_PIPELINE_MODULES", o.prewarm_modules);
    o.threads = qilin::rt::env_integer<uint32_t>("TOAD_PIPELINE_THREADS").value_or(o.threads);
    o.prebuild_threads = qilin::rt::env_integer<uint32_t>("TOAD_PIPELINE_PREBUILD_THREADS").value_or(o.prebuild_threads);
    return o;
}

const nx::gpu::ShaderPack* shader_pack() { return g_pack.load(std::memory_order_acquire); }

}  // namespace nx::render::detail

namespace nx::render {

void hash_stage(const nx::gpu::ShaderInfo& info) { (void)detail::stage_hash(info); }

PipelineFileInfo inspect_pipeline_file(const std::filesystem::path& path) {
    using Kind = PipelineFileInfo::Kind;
    using Status = PipelineFileInfo::Status;
    PipelineFileInfo out;
    std::vector<uint8_t> bytes;
    if (!detail::read_file(path, bytes)) return out;
    out.stored_bytes = bytes.size();
    out.status = Status::damaged;
    if (bytes.size() < 8) return out;
    if (std::memcmp(bytes.data(), detail::kCacheMagic, 8) == 0) {
        out.kind = Kind::driver_cache;
        detail::CacheHeader header{};
        if (bytes.size() < sizeof header) return out;
        std::memcpy(&header, bytes.data(), sizeof header);
        out.version = header.version;
        out.vendor = header.vendor;
        out.device = header.device;
        out.driver_version = header.driver_version;
        std::span<const uint8_t> payload;
        const auto status = detail::cache_payload(bytes, nullptr, payload);
        if (status == detail::CacheRead::ok) {
            out.status = Status::valid;
            out.payload_bytes = payload.size();
            out.valid_bytes = bytes.size();
        } else if (status == detail::CacheRead::old_version) {
            out.status = Status::old_version;
        }
    } else if (std::memcmp(bytes.data(), detail::kJournalMagic, 8) == 0) {
        out.kind = Kind::journal;
        detail::JournalHeader header{};
        if (bytes.size() < sizeof header) return out;
        std::memcpy(&header, bytes.data(), sizeof header);
        out.version = header.version;
        out.dynamic_caps = header.caps;
        if (header.version != detail::kJournalVersion || header.hash_version != detail::kHashVersion) {
            out.status = Status::old_version;
            return out;
        }
        const auto journal = detail::read_journal(bytes, header.caps, nullptr);
        if (journal.header_ok) {
            out.valid_bytes = journal.good;
            out.payload_bytes = bytes.size() - sizeof header;
            out.valid_records = (journal.good - sizeof header) / detail::kRecordBytes;
            out.rejected_records = journal.dropped;
            if (!journal.dropped) out.status = Status::valid;
        }
    }
    return out;
}

void set_pipeline_options(const PipelineOptions& options) {
    std::lock_guard lock(detail::g_options_mutex);
    detail::g_options = options;
}

PipelineOptions pipeline_options() {
    std::lock_guard lock(detail::g_options_mutex);
    return detail::g_options;
}

void use_shader_pack(const nx::gpu::ShaderPack* pack) { detail::g_pack.store(pack, std::memory_order_release); }

}  // namespace nx::render
