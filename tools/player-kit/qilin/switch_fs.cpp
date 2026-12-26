// Switch container readers (switch_fs.hpp).
#include "switch_fs.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "aes.hpp"
#include "sha256.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/file.hpp"
#include "qilin/rt/text.hpp"

#include <cctype>
#include <string_view>

namespace toad::nsp {

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kMedia = 0x200;
constexpr size_t kChunk = size_t(8) << 20;

uint16_t le16(std::span<const uint8_t> b, size_t at) {
    if (at + 2 > b.size()) throw Error("a table ends early");
    return static_cast<uint16_t>(b[at] | (b[at + 1] << 8));
}
uint32_t le32(std::span<const uint8_t> b, size_t at) {
    if (at + 4 > b.size()) throw Error("a table ends early");
    return uint32_t(b[at]) | (uint32_t(b[at + 1]) << 8) | (uint32_t(b[at + 2]) << 16) | (uint32_t(b[at + 3]) << 24);
}
uint64_t le64(std::span<const uint8_t> b, size_t at) { return uint64_t(le32(b, at)) | (uint64_t(le32(b, at + 4)) << 32); }

// The size of something read whole into memory: at most 256 MiB (a table, a
// ticket, a header), so a damaged length can't ask for the whole drive.
size_t bounded(uint64_t size, const char* what) {
    if (size > (uint64_t(256) << 20)) throw Error(std::string(what) + " is too large: the file is damaged");
    return static_cast<size_t>(size);
}

}  // namespace

std::string hex(std::span<const uint8_t> bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const uint8_t b : bytes) {
        out += kDigits[b >> 4];
        out += kDigits[b & 15];
    }
    return out;
}

bool plain_entry_name(std::string_view name) {
    if (name.empty() || name == "." || name == ".." || name.back() == '.' || name.back() == ' ') return false;
    for (const char ch : name)
        if (static_cast<unsigned char>(ch) < 32 || std::string_view("/\\:<>\"|?*").find(ch) != std::string_view::npos)
            return false;
    for (std::string_view rest = name; !rest.empty();) {  // (no text: no file of that name can be made on Windows)
        const size_t n = qilin::rt::utf8_character(rest);
        if (!n) return false;
        rest.remove_prefix(n);
    }
    std::string stem(name.substr(0, name.find('.')));
    for (char& ch : stem) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul") return false;
    if (stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt")) && stem[3] >= '0' && stem[3] <= '9') return false;
    return true;
}

std::string title_id_text(uint64_t id) {
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<size_t>(i)] = kDigits[id & 15];
        id >>= 4;
    }
    return out;
}

namespace {
[[noreturn]] void file_error(const char* what, const std::string& name, bool writing) {
    const int code = errno;
#if defined(_WIN32)
    const unsigned long windows = _doserrno;
#else
    const unsigned long windows = 0;
#endif
    throw Error(what + name + file_trouble(code, windows, writing) + ".");
}
void forget_errors() {  // (a library's call that succeeds leaves the last one's)
    errno = 0;
#if defined(_WIN32)
    _doserrno = 0;
#endif
}
}  // namespace

// ---- Storage ----

FileStorage::FileStorage(const fs::path& path) : name_(path.filename().empty() ? qilin::utf8_path(path) : qilin::utf8_path(path.filename())) {
    forget_errors();
    file_ = qilin::rt::open_file(path, "rb");
    if (!file_) file_error("Can't open ", name_, false);
    const int64_t end = qilin::rt::seek_file(file_, 0, SEEK_END) ? qilin::rt::tell_file(file_) : -1;
    if (end < 0) {
        std::fclose(file_);  // (a constructor that throws has no destructor run)
        throw Error("Can't read " + name_ + ".");
    }
    size_ = static_cast<uint64_t>(end);
}

FileStorage::~FileStorage() {
    if (file_) std::fclose(file_);
}

void FileStorage::read(uint64_t offset, std::span<uint8_t> out) const {
    if (out.empty()) return;
    if (offset > size_ || out.size() > size_ - offset) throw Error(name_ + " ends early: it may be an incomplete copy.");
    const std::lock_guard lock(mutex_);
    forget_errors();
    if (!qilin::rt::seek_file(file_, static_cast<int64_t>(offset), SEEK_SET) || std::fread(out.data(), 1, out.size(), file_) != out.size())
        file_error("Can't read ", name_, false);
}

std::vector<fs::path> dump_pieces(const fs::path& path) {
    std::vector<fs::path> out;
    std::error_code ec;
    const auto have = [&](const fs::path& p) { return fs::is_regular_file(p, ec); };
    if (fs::is_directory(path, ec)) {
        for (int i = 0; i < 100; ++i) {
            const fs::path piece = path / (std::string(1, char('0' + i / 10)) + char('0' + i % 10));
            if (!have(piece)) break;
            out.push_back(piece);
        }
        return out;
    }
    std::string ext = qilin::utf8_path(path.extension());
    if (ext.size() != 4 || ext.back() != '0') return out;
    for (int i = 0; i < 10; ++i) {
        ext.back() = char('0' + i);
        fs::path piece = path;
        piece.replace_extension(ext);
        if (!have(piece)) break;
        out.push_back(piece);
    }
    return out;
}

JoinedStorage::JoinedStorage(const std::vector<fs::path>& pieces) {
    for (const fs::path& p : pieces) {
        auto piece = std::make_shared<const FileStorage>(p);
        const uint64_t at = size_;
        size_ += piece->size();
        pieces_.emplace_back(at, std::move(piece));
    }
}

void JoinedStorage::read(uint64_t offset, std::span<uint8_t> out) const {
    if (offset > size_ || out.size() > size_ - offset) throw Error("a dump in pieces ends early: a piece may be missing or an incomplete copy.");
    for (const auto& [at, piece] : pieces_) {
        if (out.empty()) return;
        if (offset >= at + piece->size()) continue;
        const uint64_t from = offset - at;
        const size_t n = size_t(std::min<uint64_t>(out.size(), piece->size() - from));
        piece->read(from, out.first(n));
        offset += n;
        out = out.subspan(n);
    }
}

namespace {
std::shared_ptr<const Storage> open_dump(const fs::path& path) {
    if (const auto pieces = dump_pieces(path); !pieces.empty()) return std::make_shared<JoinedStorage>(pieces);
    return std::make_shared<FileStorage>(path);
}
}  // namespace

void MemoryStorage::read(uint64_t offset, std::span<uint8_t> out) const {
    if (offset > bytes_.size() || out.size() > bytes_.size() - offset) throw Error("a read past the end of the data");
    if (!out.empty()) std::memcpy(out.data(), bytes_.data() + offset, out.size());
}

SubStorage::SubStorage(StoragePtr parent, uint64_t offset, uint64_t size) : parent_(std::move(parent)), offset_(offset), size_(size) {
    if (offset_ > parent_->size() || size_ > parent_->size() - offset_) throw Error("a region lies outside its container: the file is damaged");
}

void SubStorage::read(uint64_t offset, std::span<uint8_t> out) const {
    if (offset > size_ || out.size() > size_ - offset) throw Error("a read past the end of a region: the file is damaged");
    parent_->read(offset_ + offset, out);
}

// ---- PFS0 ----

namespace {

std::vector<PfsEntry> parse_partition(const Storage& s, uint64_t base, std::string_view magic, size_t entry_size) {
    const auto head = s.read(base, 0x10);
    if (std::memcmp(head.data(), magic.data(), 4) != 0)
        throw Error(magic == "PFS0" ? "not a PFS0 container (an NSP or ExeFS)" : "a cartridge image without its partitions (HFS0): it is incomplete or damaged");
    const uint32_t count = le32(head, 4);
    const uint32_t strings_size = le32(head, 8);
    if (count > 100000) throw Error("a PFS0 with too many files: the file is damaged");
    const uint64_t table_size = uint64_t(count) * entry_size + strings_size;
    const auto table = s.read(base + 0x10, bounded(table_size, "a PFS0 table"));
    const std::span<const uint8_t> strings(table.data() + size_t(count) * entry_size, strings_size);
    const uint64_t data_start = base + 0x10 + table_size;
    std::vector<PfsEntry> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t e = size_t(i) * entry_size;
        PfsEntry entry;
        entry.offset = data_start + le64(table, e);
        entry.size = le64(table, e + 8);
        const uint32_t name_at = le32(table, e + 16);
        if (name_at >= strings.size()) throw Error("a PFS0 name lies outside its table: the file is damaged");
        const auto* begin = reinterpret_cast<const char*>(strings.data() + name_at);
        const size_t len = strnlen(begin, strings.size() - name_at);
        entry.name.assign(begin, len);
        if (entry.offset < data_start || entry.offset > s.size() || entry.size > s.size() - entry.offset)
            throw Error("PFS0 file " + entry.name + " lies outside the container: the file is incomplete or damaged");
        out.push_back(std::move(entry));
    }
    return out;
}

// Where the card's header is ("HEAD" at 0x100), or nullopt: at the start, or behind the key area.
std::optional<uint64_t> card_header(const Storage& s) {
    for (const uint64_t at : {uint64_t(0), uint64_t(0x1000)}) {
        if (s.size() < at + 0x200) break;
        if (const auto magic = s.read(at + 0x100, 4); std::memcmp(magic.data(), "HEAD", 4) == 0) return at;
    }
    return std::nullopt;
}

}  // namespace

std::vector<PfsEntry> parse_pfs0(const Storage& s, uint64_t base) { return parse_partition(s, base, "PFS0", 0x18); }
std::vector<PfsEntry> parse_hfs0(const Storage& s, uint64_t base) { return parse_partition(s, base, "HFS0", 0x40); }

bool is_card(const Storage& s) { return card_header(s).has_value(); }

std::vector<PfsEntry> card_entries(const Storage& xci) {
    const auto at = card_header(xci);
    if (!at) throw Error("not a cartridge image (XCI)");
    const auto root = xci.read(*at + 0x130, 8);
    const uint64_t partitions = le64(root, 0);
    if (partitions > xci.size() || *at + partitions > xci.size()) throw Error("a cartridge image that ends early: it is incomplete or damaged");
    for (const PfsEntry& p : parse_hfs0(xci, *at + partitions))
        if (p.name == "secure") return parse_hfs0(xci, p.offset);
    throw Error("a cartridge image without its secure partition: it is incomplete or damaged");
}

// ---- Tickets ----

Ticket parse_ticket(std::span<const uint8_t> b) {
    const uint32_t type = le32(b, 0);
    size_t body = 0;
    switch (type) {
    case 0x10000: case 0x10003: body = 4 + 0x200 + 0x3C; break;  // RSA-4096
    case 0x10001: case 0x10004: body = 4 + 0x100 + 0x3C; break;  // RSA-2048
    case 0x10002: case 0x10005: body = 4 + 0x3C + 0x40; break;   // ECDSA
    default: throw Error("a ticket of an unknown signature type");
    }
    if (body + 0x170 > b.size()) throw Error("a ticket ends early");
    Ticket t;
    std::memcpy(t.title_key.data(), b.data() + body + 0x40, 16);
    t.common = b[body + 0x141] == 0;
    std::memcpy(t.rights.data(), b.data() + body + 0x160, 16);
    return t;
}

// ---- NCA ----

const char* content_type_name(ContentType t) {
    switch (t) {
    case ContentType::Program: return "Program";
    case ContentType::Meta: return "Meta";
    case ContentType::Control: return "Control";
    case ContentType::Manual: return "Manual";
    case ContentType::Data: return "Data";
    case ContentType::PublicData: return "PublicData";
    }
    return "Unknown";
}

Nca::Nca(StoragePtr file, const KeySet& keys, std::span<const Ticket> tickets)
    : file_(std::move(file)), keys_(&keys), tickets_(tickets.begin(), tickets.end()) {
    if (file_->size() < header_.size()) throw Error("an NCA smaller than its header: the file is damaged");
    file_->read(0, header_);
    crypto::xts_decrypt(keys.key32("header_key"), header_, 0);
    if (std::memcmp(header_.data() + 0x200, "NCA3", 4) != 0) {
        if (std::memcmp(header_.data() + 0x200, "NCA2", 4) == 0 || std::memcmp(header_.data() + 0x200, "NCA0", 4) == 0)
            throw Error("an NCA of an old format (NCA2 or NCA0), which this game's dumps don't use");
        throw Error("an NCA whose header doesn't decrypt: the header_key in your prod.keys isn't right, or the file is damaged");
    }
    content_type_ = static_cast<ContentType>(header_[0x205]);
    keygen_ = std::max(header_[0x206], header_[0x220]);
    kaek_index_ = header_[0x207];
    title_id_ = le64(header_, 0x210);
    std::memcpy(rights_.data(), header_.data() + 0x230, 16);
    for (int i = 0; i < 4; ++i) {
        const size_t e = 0x240 + size_t(i) * 0x10;
        const uint32_t st = le32(header_, e);
        const uint32_t en = le32(header_, e + 4);
        if (st == 0 && en == 0) continue;
        NcaSection sec;
        sec.index = i;
        sec.start = st * kMedia;
        sec.end = en * kMedia;
        if (sec.end < sec.start || sec.end > file_->size())
            throw Error("an NCA section lies outside the file: it is incomplete or damaged");
        std::memcpy(sec.header.data(), header_.data() + 0x400 + size_t(i) * 0x200, 0x200);
        sec.fs_type = sec.header[2];
        sec.hash_type = sec.header[3];
        sec.enc_type = sec.header[4];
        for (size_t k = 0; k < 8; ++k) sec.upper_iv[k] = sec.header[0x140 + 7 - k];
        sections_.push_back(sec);
    }
}

bool Nca::has_rights_id() const {
    return std::any_of(rights_.begin(), rights_.end(), [](uint8_t b) { return b != 0; });
}

const NcaSection* Nca::first_section(uint8_t fs_type) const {
    for (const auto& s : sections_)
        if (s.fs_type == fs_type) return &s;
    return nullptr;
}

const Key16& Nca::content_key() const {
    if (key_) return *key_;
    const unsigned master = keygen_ > 0 ? keygen_ - 1u : 0u;
    char index[4];
    std::snprintf(index, sizeof index, "%02x", master);
    Key16 key{};
    if (has_rights_id()) {
        std::optional<Key16> encrypted = keys_->title_key(rights_);
        if (!encrypted) {
            for (const Ticket& t : tickets_)
                if (t.rights == rights_ && t.common) encrypted = t.title_key;
        }
        if (!encrypted)
            throw Error("No title key for this content (rights ID " + hex(rights_) +
                        "): the NSP has no ticket for it and your title.keys doesn't name it.");
        key = *encrypted;
        crypto::Aes128(keys_->key16(std::string("titlekek_") + index)).decrypt_ecb(key);
    } else {
        static constexpr const char* kKaek[] = {"key_area_key_application_", "key_area_key_ocean_", "key_area_key_system_"};
        if (kaek_index_ > 2) throw Error("an NCA with an unknown key area key index");
        std::array<uint8_t, 0x40> area{};
        std::memcpy(area.data(), header_.data() + 0x300, area.size());
        crypto::Aes128(keys_->key16(std::string(kKaek[kaek_index_]) + index)).decrypt_ecb(area);
        std::memcpy(key.data(), area.data() + 0x20, 16);
    }
    key_ = key;
    return *key_;
}

StoragePtr Nca::section(const NcaSection& sec) const {
    switch (sec.enc_type) {
    case 1: return std::make_shared<SubStorage>(file_, sec.start, sec.size());
    case 3: return std::make_shared<CtrStorage>(file_, sec.start, sec.size(), content_key(), sec.upper_iv);
    case 4: throw Error("an update's patch section read without the base game");
    default: throw Error("an NCA section with encryption type " + std::to_string(sec.enc_type) + ", which this tool can't read");
    }
}

StoragePtr Nca::pfs0_data(const NcaSection& sec) const {
    if (sec.fs_type != 1) throw Error("not a PFS0 section");
    const uint64_t off = le64(sec.header, 0x8 + 0x38);
    const uint64_t size = le64(sec.header, 0x8 + 0x40);
    return std::make_shared<SubStorage>(section(sec), off, size);
}

StoragePtr Nca::romfs_data(const NcaSection& sec, const Nca* base) const {
    if (sec.fs_type != 0) throw Error("not a RomFS section");
    if (std::memcmp(sec.header.data() + 0x8, "IVFC", 4) != 0) throw Error("a RomFS section without its IVFC header");
    const size_t level = 0x8 + 0x10 + 5 * 0x18;
    const uint64_t off = le64(sec.header, level);
    const uint64_t size = le64(sec.header, level + 8);
    if (sec.enc_type == 4) {
        StoragePtr base_section;
        if (base) {
            const NcaSection* bsec = base->first_section(0);
            if (!bsec) throw Error("the base game's program has no RomFS to patch");
            base_section = base->section(*bsec);
        }
        return std::make_shared<SubStorage>(std::make_shared<BktrStorage>(*this, sec, base_section), off, size);
    }
    return std::make_shared<SubStorage>(section(sec), off, size);
}

CtrStorage::CtrStorage(StoragePtr nca_file, uint64_t section_start, uint64_t section_size, const Key16& key, std::array<uint8_t, 8> upper)
    : file_(std::move(nca_file)), start_(section_start), size_(section_size), aes_(key), upper_(upper) {}

void CtrStorage::read(uint64_t offset, std::span<uint8_t> out) const {
    if (offset > size_ || out.size() > size_ - offset) throw Error("a read past the end of an NCA section: the file is damaged");
    if (out.empty()) return;
    const uint64_t abs = start_ + offset;
    size_t done = 0;
    // A request that starts on a block (every file of a RomFS does) is read and decrypted where it goes; the last,
    // partial block too, since a counter's bytes don't depend on how many of them are used.
    if (abs % 16 == 0) {
        file_->read(abs, out);
        crypto::ctr_crypt(aes_, crypto::ctr_counter(upper_, abs), out);
        return;
    }
    // Another: whole blocks around it, decrypted, then the part asked for.
    std::vector<uint8_t> buf;
    while (done < out.size()) {
        const size_t want = std::min(out.size() - done, kChunk);
        const uint64_t block_at = (abs + done) & ~uint64_t(15);
        const size_t pre = static_cast<size_t>(abs + done - block_at);
        const size_t n = (pre + want + 15) & ~size_t(15);
        const size_t avail = static_cast<size_t>(std::min<uint64_t>(n, file_->size() - block_at));
        buf.assign(n, 0);
        file_->read(block_at, std::span<uint8_t>(buf.data(), avail));
        crypto::ctr_crypt(aes_, crypto::ctr_counter(upper_, block_at), buf);
        std::memcpy(out.data() + done, buf.data() + pre, want);
        done += want;
    }
}

// ---- BKTR ----

namespace {

// A bucket tree (BKTR table): a 0x4000-byte header with the bucket count
// and the virtual size, then each bucket's entries.
template <typename Entry, typename Unpack>
std::vector<Entry> read_bucket_tree(std::span<const uint8_t> blob, size_t entry_size, Unpack unpack, uint64_t* total) {
    constexpr size_t kBucket = 0x4000;
    const uint32_t buckets = le32(blob, 4);
    if (total) *total = le64(blob, 8);
    if (blob.size() / kBucket == 0 || buckets > blob.size() / kBucket - 1) throw Error("a patch table with more buckets than it holds: the update is damaged");
    std::vector<Entry> out;
    for (uint32_t b = 0; b < buckets; ++b) {
        const size_t at = kBucket * (size_t(b) + 1);
        const uint32_t count = le32(blob, at + 4);
        if (count > (kBucket - 0x10) / entry_size) throw Error("a patch table bucket overflows: the update is damaged");
        for (uint32_t i = 0; i < count; ++i) out.push_back(unpack(blob, at + 0x10 + size_t(i) * entry_size));
    }
    return out;
}

}  // namespace

BktrStorage::BktrStorage(const Nca& patch, const NcaSection& sec, StoragePtr base_section)
    : file_(patch.file()), start_(sec.start), key_(patch.content_key()), upper_(sec.upper_iv), base_(std::move(base_section)) {
    const auto& h = sec.header;
    if (std::memcmp(h.data() + 0x110, "BKTR", 4) != 0 || std::memcmp(h.data() + 0x130, "BKTR", 4) != 0)
        throw Error("an update RomFS without its patch tables (BKTR)");
    const uint64_t r_off = le64(h, 0x100), r_size = le64(h, 0x108);
    const uint64_t s_off = le64(h, 0x120), s_size = le64(h, 0x128);
    const CtrStorage plain(file_, sec.start, sec.size(), key_, upper_);
    const auto r_blob = plain.read(r_off, bounded(r_size, "the update's relocation table"));
    const auto s_blob = plain.read(s_off, bounded(s_size, "the update's subsection table"));
    relocations_ = read_bucket_tree<Relocation>(
        r_blob, 0x14, [](std::span<const uint8_t> b, size_t at) { return Relocation{le64(b, at), le64(b, at + 8), le32(b, at + 16) != 0}; },
        &virtual_size_);
    subsections_ = read_bucket_tree<Subsection>(
        s_blob, 0x10, [](std::span<const uint8_t> b, size_t at) { return Subsection{le64(b, at), le32(b, at + 12)}; }, nullptr);
    if (relocations_.empty()) throw Error("an update RomFS with an empty relocation table");
    patch_data_end_ = r_off;  // the tables follow the patch's own data
    if (virtual_size_ == 0) virtual_size_ = UINT64_MAX;
}

void BktrStorage::read_patch(uint64_t offset, std::span<uint8_t> out) const {
    size_t done = 0;
    while (done < out.size()) {
        const uint64_t at = offset + done;
        auto it = std::upper_bound(subsections_.begin(), subsections_.end(), at,
                                   [](uint64_t v, const Subsection& s) { return v < s.offset; });
        if (it == subsections_.begin()) throw Error("an update read before its first subsection: the update is damaged");
        const Subsection& sub = *(it - 1);
        const uint64_t next = it != subsections_.end() ? it->offset : patch_data_end_;
        if (next <= at) throw Error("an update read past its patch data: the update is damaged");
        const size_t n = static_cast<size_t>(std::min<uint64_t>(out.size() - done, next - at));
        std::array<uint8_t, 8> upper = upper_;
        for (int i = 0; i < 4; ++i) upper[static_cast<size_t>(4 + i)] = static_cast<uint8_t>(sub.generation >> (24 - 8 * i));
        const CtrStorage part(file_, start_, file_->size() - start_, key_, upper);
        part.read(at, out.subspan(done, n));
        done += n;
    }
}

void BktrStorage::read(uint64_t offset, std::span<uint8_t> out) const {
    size_t done = 0;
    while (done < out.size()) {
        const uint64_t at = offset + done;
        auto it = std::upper_bound(relocations_.begin(), relocations_.end(), at,
                                   [](uint64_t v, const Relocation& r) { return v < r.virtual_offset; });
        if (it == relocations_.begin()) throw Error("an update read before its first relocation: the update is damaged");
        const Relocation& r = *(it - 1);
        const uint64_t next = it != relocations_.end() ? it->virtual_offset : virtual_size_;
        const size_t n = static_cast<size_t>(std::min<uint64_t>(out.size() - done, next - at));
        if (n == 0) throw Error("a read past the end of the update's RomFS");
        const uint64_t src = r.physical_offset + (at - r.virtual_offset);
        if (r.from_patch) {
            read_patch(src, out.subspan(done, n));
        } else {
            if (!base_) throw Error("This RomFS is an update's patch over the base game: the base game is needed too.");
            base_->read(src, out.subspan(done, n));
        }
        done += n;
    }
}

// ---- RomFS ----

std::vector<RomFsFile> romfs_files(const Storage& romfs) {
    const auto head = romfs.read(0, 0x50);
    // The header's own size first: a RomFS that didn't decrypt (a wrong title key or key area key) is said as such,
    // not as tables "too large" from random offsets.
    if (le64(head, 0) != 0x50)
        throw Error("the RomFS header doesn't read (it doesn't decrypt: a wrong title key or key area key in your keys, or a damaged dump)");
    const uint64_t dir_meta_off = le64(head, 0x18), dir_meta_size = le64(head, 0x20);
    const uint64_t file_meta_off = le64(head, 0x38), file_meta_size = le64(head, 0x40);
    const uint64_t data_off = le64(head, 0x48);
    const auto dirs = romfs.read(dir_meta_off, bounded(dir_meta_size, "the RomFS folder table"));
    const auto files = romfs.read(file_meta_off, bounded(file_meta_size, "the RomFS file table"));
    constexpr uint32_t kNone = 0xFFFFFFFF;
    std::vector<RomFsFile> out;
    std::vector<std::pair<uint32_t, std::string>> stack{{0, ""}};
    // Each entry is met once in a whole tree: a damaged list that comes back to one filled the memory with paths, or
    // copied ever longer ones for hours, before a count of the rounds stopped it.
    std::vector<bool> seen_dirs(dirs.size()), seen_files(files.size());
    const auto first_time = [](std::vector<bool>& seen, uint32_t at) {
        if (at >= seen.size()) throw Error("a RomFS entry lies outside its table: the file is damaged");
        if (seen[at]) throw Error("a RomFS list that loops: the file is damaged");
        seen[at] = true;
    };
    if (!dirs.empty()) seen_dirs[0] = true;
    auto name_at = [](const std::vector<uint8_t>& table, size_t at, uint32_t len) {
        if (at + len > table.size()) throw Error("a RomFS name lies outside its table: the file is damaged");
        std::string name(reinterpret_cast<const char*>(table.data() + at), len);
        if (!plain_entry_name(name))
            throw Error("a RomFS name that isn't a plain name: the file is damaged");
        return name;
    };
    while (!stack.empty()) {
        auto [d, path] = std::move(stack.back());
        stack.pop_back();
        uint32_t f = le32(dirs, size_t(d) + 12);
        while (f != kNone) {
            first_time(seen_files, f);
            RomFsFile file;
            file.offset = data_off + le64(files, size_t(f) + 8);
            file.size = le64(files, size_t(f) + 16);
            file.path = path + "/" + name_at(files, size_t(f) + 0x20, le32(files, size_t(f) + 0x1C));
            if (file.offset > romfs.size() || file.size > romfs.size() - file.offset)
                throw Error("RomFS file " + file.path + " lies outside the RomFS: the dump is incomplete or damaged");
            out.push_back(std::move(file));
            f = le32(files, size_t(f) + 4);
        }
        uint32_t c = le32(dirs, size_t(d) + 8);
        while (c != kNone) {
            first_time(seen_dirs, c);
            stack.emplace_back(c, path + "/" + name_at(dirs, size_t(c) + 0x18, le32(dirs, size_t(c) + 0x14)));
            c = le32(dirs, size_t(c) + 4);
        }
    }
    return out;
}

// ---- CNMT ----

ContentMeta parse_cnmt(std::span<const uint8_t> b) {
    ContentMeta m;
    m.title_id = le64(b, 0);
    m.version = le32(b, 8);
    m.type = b.size() > 0xC ? b[0xC] : 0;
    const uint16_t ext_size = le16(b, 0xE);
    const uint16_t count = le16(b, 0x10);
    if ((m.type == 0x81 || m.type == 0x82 || m.type == 0x80) && ext_size >= 8) m.application_id = le64(b, 0x20);
    if (m.type == 0x80) m.application_id = m.title_id;
    const size_t first = 0x20 + size_t(ext_size);
    for (uint16_t i = 0; i < count; ++i) {
        const size_t at = first + size_t(i) * 0x38;
        if (at + 0x38 > b.size()) throw Error("a content meta that ends early");
        ContentMeta::Content c;
        std::memcpy(c.hash.data(), b.data() + at, 32);
        std::memcpy(c.id.data(), b.data() + at + 0x20, 16);
        c.size = le32(b, at + 0x30) | (uint64_t(le16(b, at + 0x34)) << 32);
        c.type = b[at + 0x36];
        m.contents.push_back(c);
    }
    return m;
}

// ---- NSP ----

Nsp::Nsp(const fs::path& path, const KeySet& keys) : path_(path), file_(open_dump(path)) {
    entries_ = is_card(*file_) ? card_entries(*file_) : parse_pfs0(*file_);
    for (const auto& e : entries_) {
        if (e.name.ends_with(".tik")) {
            try {
                tickets_.push_back(parse_ticket(file_->read(e.offset, bounded(e.size, "a ticket"))));
            } catch (const Error&) {
                // A ticket we can't read: title.keys may still have the key.
            }
        }
    }
    for (const auto& e : entries_) {
        if (e.name.ends_with(".nca"))
            ncas_.emplace_back(e.name, std::make_unique<Nca>(std::make_shared<SubStorage>(file_, e.offset, e.size), keys, tickets_));
    }
    if (ncas_.empty()) throw Error(qilin::utf8_path(path.filename()) + " holds no NCA: it isn't a game, its update or add-on content.");
}

const Nca* Nsp::find(ContentType type) const {
    for (const auto& [name, nca] : ncas_)
        if (nca->content_type() == type) return nca.get();
    return nullptr;
}

const Nca* Title::find(ContentType type) const {
    for (const Nca* nca : ncas)
        if (nca->content_type() == type) return nca;
    return nullptr;
}

std::optional<bool> Title::intact(const Nca& nca) const {
    std::vector<const ContentMeta::Content*> could;
    for (const auto& c : meta.contents)
        if (c.size == nca.size() && std::any_of(c.hash.begin(), c.hash.end(), [](uint8_t b) { return b != 0; })) could.push_back(&c);
    if (could.empty()) return std::nullopt;
    nx::gpu::Sha256 sum;
    std::vector<uint8_t> buf;
    for (uint64_t at = 0; at < nca.size(); at += buf.size()) {
        buf.resize(static_cast<size_t>(std::min<uint64_t>(kChunk, nca.size() - at)));
        nca.file()->read(at, buf);
        sum.update(buf);
    }
    const auto is = sum.finish();
    return std::any_of(could.begin(), could.end(), [&](const ContentMeta::Content* c) { return c->hash == is; });
}

const std::vector<Title>& Nsp::titles() const {
    if (!titles_.empty()) return titles_;
    const std::string file = qilin::utf8_path(path_.filename());
    std::string first_problem;
    size_t metas = 0;
    std::vector<Title> found;
    for (const auto& [name, nca] : ncas_) {
        if (nca->content_type() != ContentType::Meta) continue;
        ++metas;
        try {
            const NcaSection* sec = nca->first_section(1);
            if (!sec) throw Error("the content meta NCA has no PFS0 section");
            const StoragePtr pfs = nca->pfs0_data(*sec);
            const auto entries = parse_pfs0(*pfs);
            const auto cnmt = std::find_if(entries.begin(), entries.end(), [](const PfsEntry& e) { return e.name.ends_with(".cnmt"); });
            if (cnmt == entries.end()) throw Error("the content meta NCA holds no .cnmt");
            found.push_back({parse_cnmt(pfs->read(cnmt->offset, bounded(cnmt->size, "the content meta"))), {}});
        } catch (const Error& e) {
            if (first_problem.empty()) first_problem = e.what();
        }
    }
    if (found.empty()) throw Error(first_problem.empty() ? file + " has no content meta (.cnmt.nca)." : first_problem);
    for (Title& t : found)
        for (const auto& [name, nca] : ncas_) {
            // A content's file is named by its ID. With one title in the container every file is its own, whatever its name.
            const std::string id = name.substr(0, name.find('.'));
            if (metas == 1 || std::any_of(t.meta.contents.begin(), t.meta.contents.end(), [&](const ContentMeta::Content& c) {
                    const std::string want = hex(c.id);
                    return std::equal(id.begin(), id.end(), want.begin(), want.end(),
                                      [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
                }))
                t.ncas.push_back(nca.get());
        }
    titles_ = std::move(found);
    return titles_;
}

const Title* Nsp::title(uint64_t id, std::optional<uint32_t> version) const {
    for (const Title& t : titles())
        if (t.meta.title_id == id && (!version || t.meta.version == *version)) return &t;
    return nullptr;
}

std::string file_trouble(int code, unsigned long windows, bool writing) {
    // A file that OneDrive keeps online only (ERROR_CLOUD_FILE_*, ERROR_CANT_ACCESS_FILE's kin): its name and size are
    // there, its contents aren't.
    if ((windows >= 358 && windows <= 404) || windows == 426 || windows == 434 || windows == 475 || windows == 476)
        return ": its contents are in the cloud (OneDrive), not on this PC, and couldn't be fetched. In Explorer, right-click it, "
               "choose \"Always keep on this device\" and wait for it, or copy it to another folder";
    if (windows == 225 || windows == 226)
        return ": the antivirus program blocked it. Its history says why, and can allow it";
    if (windows == 32 || windows == 33 || code == EBUSY)
        return ": another program holds it (it may still be downloading or being copied). Wait for that, or close the program";
    if (windows == 206 || code == ENAMETOOLONG)
        return ": its path is too long. Move the folder to a place with a shorter path";
    if (windows == 112 || windows == 39 || code == ENOSPC)
        return ": the drive is full. Make room there and try again";
#if defined(EDQUOT)
    if (code == EDQUOT) return ": your share of the drive is used up. Make room there and try again";
#endif
    if (code == EFBIG) return ": the drive takes no file of this size (FAT32 does up to 4 GB). Use another drive";
    if (code == EROFS) return ": the drive can only be read. Unpack the download on a drive that can be written to";
    if (code == EACCES || code == EPERM) {
#if defined(__APPLE__)
        return ": macOS didn't allow it. In System Settings, Privacy & Security, Files and Folders, allow the app this folder, or move "
               "the files to another one";
#else
        return writing ? ": the system didn't allow it. Unpack the download in a folder of your own, and look whether an antivirus "
                         "program guards this one"
                       : ": the system didn't allow it. Copy the file to a folder of your own";
#endif
    }
    if (code == EIO || windows == 23 || windows == 483 || windows == 1117)
        return ": the drive reports an error. Copy the file again, from another drive if you can";
    if (code == EMFILE || code == ENFILE) return ": too many files are open. Close other programs and try again";
#if defined(ENODEV) && defined(ENXIO)
    if (code == ENODEV || code == ENXIO || windows == 21 || windows == 55 || windows == 1167)
        return ": the drive is gone. Connect it again";
#endif
    if (code == ENOENT) return writing ? ": the folder is gone" : ": it is gone";
    return {};
}

void copy_to_file(const Storage& src, uint64_t offset, uint64_t size, const fs::path& out, const std::function<void(uint64_t)>& progress) {
    std::error_code ec;
    if (out.has_parent_path()) fs::create_directories(out.parent_path(), ec);
    forget_errors();
    std::FILE* f = qilin::rt::open_file(out, "wb");
    if (!f) file_error("Can't write ", qilin::utf8_path(out), true);
    std::vector<uint8_t> buf;
    uint64_t done = 0;
    try {
        while (done < size) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(kChunk, size - done));
            buf.resize(n);
            src.read(offset + done, buf);
            forget_errors();
            if (std::fwrite(buf.data(), 1, n, f) != n) file_error("Can't write ", qilin::utf8_path(out), true);
            done += n;
            if (progress) progress(done);
        }
    } catch (...) {
        std::fclose(f);
        throw;
    }
    forget_errors();
    if (std::fclose(f) != 0) file_error("Can't write ", qilin::utf8_path(out), true);
}

}  // namespace toad::nsp
