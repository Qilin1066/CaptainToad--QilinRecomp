#pragma once
// Reading the player's own Nintendo Switch dumps: PFS0 (NSP, ExeFS), NCA
// (header XTS, key area, title keys from title.keys or the NSP's ticket,
// AES-CTR sections), an update's BKTR patch RomFS over the base game's, the
// RomFS file tree, and the content meta (CNMT) that names a title and its
// version. Written from the public format documentation (switchbrew's NCA,
// PFS0, RomFS, Ticket and CNMT pages).
//
// Errors are nsp::Error, whose text is a plain sentence without key bytes.
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "aes.hpp"
#include "switch_keys.hpp"

namespace toad::nsp {

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// ---- Storage: random-access bytes ----
class Storage {
public:
    virtual ~Storage() = default;
    [[nodiscard]] virtual uint64_t size() const = 0;
    // Reads exactly out.size() bytes at `offset` or throws Error.
    virtual void read(uint64_t offset, std::span<uint8_t> out) const = 0;
    [[nodiscard]] std::vector<uint8_t> read(uint64_t offset, size_t size) const {
        if (offset > this->size() || size > this->size() - offset)  // (before the memory for it: a damaged length)
            throw Error("a table lies past the end of the data: the file is incomplete or damaged");
        std::vector<uint8_t> v(size);
        read(offset, v);
        return v;
    }
};
using StoragePtr = std::shared_ptr<const Storage>;

class FileStorage final : public Storage {
public:
    explicit FileStorage(const std::filesystem::path& path);
    ~FileStorage() override;
    FileStorage(const FileStorage&) = delete;
    FileStorage& operator=(const FileStorage&) = delete;
    [[nodiscard]] uint64_t size() const override { return size_; }
    void read(uint64_t offset, std::span<uint8_t> out) const override;
    using Storage::read;

private:
    std::FILE* file_ = nullptr;
    mutable std::mutex mutex_;  // the file's position: several threads read (write_romfs)
    uint64_t size_ = 0;
    std::string name_;
};

// A dump that a tool cut into pieces (a FAT32 card takes no file of 4 GB): Game.xci/ holding 00, 01 ..., or Game.xc0,
// Game.xc1 ... beside each other. The pieces of the one that `path` names, in order; empty for a file of its own.
std::vector<std::filesystem::path> dump_pieces(const std::filesystem::path& path);

class JoinedStorage final : public Storage {
public:
    explicit JoinedStorage(const std::vector<std::filesystem::path>& pieces);
    [[nodiscard]] uint64_t size() const override { return size_; }
    void read(uint64_t offset, std::span<uint8_t> out) const override;
    using Storage::read;

private:
    std::vector<std::pair<uint64_t, std::shared_ptr<const FileStorage>>> pieces_;  // where each begins
    uint64_t size_ = 0;
};

class MemoryStorage final : public Storage {
public:
    explicit MemoryStorage(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
    [[nodiscard]] uint64_t size() const override { return bytes_.size(); }
    void read(uint64_t offset, std::span<uint8_t> out) const override;
    using Storage::read;

private:
    std::vector<uint8_t> bytes_;
};

class SubStorage final : public Storage {
public:
    SubStorage(StoragePtr parent, uint64_t offset, uint64_t size);
    [[nodiscard]] uint64_t size() const override { return size_; }
    void read(uint64_t offset, std::span<uint8_t> out) const override;
    using Storage::read;

private:
    StoragePtr parent_;
    uint64_t offset_;
    uint64_t size_;
};

// ---- PFS0 ----
struct PfsEntry {
    std::string name;
    uint64_t offset = 0;  // within the storage the PFS0 was read from
    uint64_t size = 0;
};
std::vector<PfsEntry> parse_pfs0(const Storage& s, uint64_t base = 0);
// A game card's partition (HFS0: a PFS0 whose entries also carry a hash), and the entries of a card image's (XCI's)
// secure partition, where the NCAs are. The image may begin with the card's 0x1000-byte key area, and be trimmed.
std::vector<PfsEntry> parse_hfs0(const Storage& s, uint64_t base);
std::vector<PfsEntry> card_entries(const Storage& xci);
bool is_card(const Storage& s);

// ---- Tickets ----
struct Ticket {
    RightsId rights{};
    Key16 title_key{};  // still encrypted with the titlekek
    bool common = true;  // a personalised ticket's key needs the console's RSA key: not used
};
Ticket parse_ticket(std::span<const uint8_t> bytes);

// ---- NCA ----
enum class ContentType : uint8_t { Program = 0, Meta = 1, Control = 2, Manual = 3, Data = 4, PublicData = 5 };
const char* content_type_name(ContentType t);

struct NcaSection {
    int index = 0;
    uint64_t start = 0;  // absolute in the NCA
    uint64_t end = 0;
    uint8_t fs_type = 0;    // 0 RomFS, 1 PFS0
    uint8_t hash_type = 0;  // 2 hierarchical SHA-256, 3 IVFC
    uint8_t enc_type = 0;   // 1 none, 2 XTS, 3 CTR, 4 BKTR
    std::array<uint8_t, 0x200> header{};
    std::array<uint8_t, 8> upper_iv{};
    [[nodiscard]] uint64_t size() const { return end - start; }
};

class Nca {
public:
    // Decrypts the header (header_key); the content key is worked out when a
    // section is read, so a header can be read with prod.keys alone.
    Nca(StoragePtr file, const KeySet& keys, std::span<const Ticket> tickets);

    [[nodiscard]] ContentType content_type() const { return content_type_; }
    [[nodiscard]] uint64_t title_id() const { return title_id_; }
    [[nodiscard]] uint8_t key_generation() const { return keygen_; }
    [[nodiscard]] const RightsId& rights_id() const { return rights_; }
    [[nodiscard]] bool has_rights_id() const;
    [[nodiscard]] const std::vector<NcaSection>& sections() const { return sections_; }
    [[nodiscard]] const NcaSection* first_section(uint8_t fs_type) const;
    [[nodiscard]] uint64_t size() const { return file_->size(); }

    // A section's plain bytes (none or CTR; throws for others), offsets
    // relative to the section.
    [[nodiscard]] StoragePtr section(const NcaSection& sec) const;
    // The PFS0 inside a PFS0 section (its hash table skipped), and a RomFS
    // section's level-6 data (IVFC). `base` is the base game's program NCA
    // when this section is an update's BKTR patch.
    [[nodiscard]] StoragePtr pfs0_data(const NcaSection& sec) const;
    [[nodiscard]] StoragePtr romfs_data(const NcaSection& sec, const Nca* base) const;

    // The AES-CTR key (the title key or the key area's), worked out once.
    [[nodiscard]] const Key16& content_key() const;
    [[nodiscard]] const StoragePtr& file() const { return file_; }

private:
    StoragePtr file_;
    const KeySet* keys_;
    std::vector<Ticket> tickets_;
    std::array<uint8_t, 0xC00> header_{};
    ContentType content_type_ = ContentType::Program;
    uint64_t title_id_ = 0;
    uint8_t keygen_ = 0;
    uint8_t kaek_index_ = 0;
    RightsId rights_{};
    std::vector<NcaSection> sections_;
    mutable std::optional<Key16> key_;
};

// A section's bytes decrypted with AES-CTR (the counter from the section's
// upper IV and the absolute NCA offset).
class CtrStorage final : public Storage {
public:
    CtrStorage(StoragePtr nca_file, uint64_t section_start, uint64_t section_size, const Key16& key, std::array<uint8_t, 8> upper);
    [[nodiscard]] uint64_t size() const override { return size_; }
    void read(uint64_t offset, std::span<uint8_t> out) const override;
    using Storage::read;

private:
    StoragePtr file_;
    uint64_t start_;
    uint64_t size_;
    crypto::Aes128 aes_;
    std::array<uint8_t, 8> upper_;
};

// An update's patch RomFS (BKTR): relocation entries say, for each run of
// the virtual RomFS, whether it comes from the base game's section or the
// patch's own data, whose AES-CTR counter's generation changes by the
// subsection entries.
class BktrStorage final : public Storage {
public:
    BktrStorage(const Nca& patch, const NcaSection& patch_section, StoragePtr base_section);
    [[nodiscard]] uint64_t size() const override { return virtual_size_; }
    void read(uint64_t offset, std::span<uint8_t> out) const override;
    using Storage::read;

private:
    struct Relocation {
        uint64_t virtual_offset;
        uint64_t physical_offset;
        bool from_patch;
    };
    struct Subsection {
        uint64_t offset;
        uint32_t generation;
    };
    void read_patch(uint64_t offset, std::span<uint8_t> out) const;
    StoragePtr file_;
    uint64_t start_;
    Key16 key_;
    std::array<uint8_t, 8> upper_;
    StoragePtr base_;
    std::vector<Relocation> relocations_;
    std::vector<Subsection> subsections_;
    uint64_t patch_data_end_ = 0;
    uint64_t virtual_size_ = 0;
};

// ---- RomFS ----
struct RomFsFile {
    std::string path;  // "/dir/name"
    uint64_t offset = 0;  // in the RomFS storage
    uint64_t size = 0;
};
std::vector<RomFsFile> romfs_files(const Storage& romfs);

// ---- CNMT ----
enum class MetaType : uint8_t { Application = 0x80, Patch = 0x81, AddOnContent = 0x82, Delta = 0x83 };
struct ContentMeta {
    uint64_t title_id = 0;
    uint32_t version = 0;
    uint8_t type = 0;
    uint64_t application_id = 0;  // a patch's or add-on's game
    struct Content {
        std::array<uint8_t, 32> hash{};  // SHA-256 of the content's file
        std::array<uint8_t, 16> id{};
        uint64_t size = 0;
        uint8_t type = 0;  // 0 Meta, 1 Program, 2 Data, 3 Control, 4 HtmlDocument, 5 LegalInformation
    };
    std::vector<Content> contents;
};
ContentMeta parse_cnmt(std::span<const uint8_t> bytes);

// ---- NSP, XCI ----
// One title of a container: what its content meta says, and its NCAs.
struct Title {
    ContentMeta meta;
    std::vector<const Nca*> ncas;
    [[nodiscard]] const Nca* find(ContentType type) const;  // the first; nullptr if none
    // Whether an NCA of it is, byte for byte, what the content meta says of its program or data (reads all of it);
    // nullopt where the meta says nothing of a file of that size.
    [[nodiscard]] std::optional<bool> intact(const Nca& nca) const;
};

// An NSP, or a game card's image (XCI). Either can hold several titles: a card with its update on it, a game packed
// with its update and add-on content.
class Nsp {
public:
    Nsp(const std::filesystem::path& path, const KeySet& keys);
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    [[nodiscard]] const std::vector<PfsEntry>& entries() const { return entries_; }
    // The content meta (the .cnmt.nca's): what title and version this is.
    [[nodiscard]] ContentMeta meta() const { return titles().front().meta; }
    // All of them, at least one (else Error: the first's that can't be read).
    [[nodiscard]] const std::vector<Title>& titles() const;
    // The one with this ID (and version), or nullptr.
    [[nodiscard]] const Title* title(uint64_t id, std::optional<uint32_t> version = std::nullopt) const;
    // The NCA of a content type (the first; nullptr if none).
    [[nodiscard]] const Nca* find(ContentType type) const;
    [[nodiscard]] const std::vector<std::pair<std::string, std::unique_ptr<Nca>>>& ncas() const { return ncas_; }

private:
    std::filesystem::path path_;
    StoragePtr file_;
    std::vector<PfsEntry> entries_;
    std::vector<Ticket> tickets_;
    std::vector<std::pair<std::string, std::unique_ptr<Nca>>> ncas_;
    mutable std::vector<Title> titles_;
};

std::string hex(std::span<const uint8_t> bytes);
std::string title_id_text(uint64_t id);  // 16 upper-case hex digits
// A PFS0 or RomFS entry name that is one plain file name on every system: not empty, `.` or `..`, no separator, NUL,
// control character, drive or stream colon, or a character Windows refuses (<>"|?*), not ending in a dot or space,
// and not a Windows device name (CON, NUL, COM1...). Anything else would write outside the extraction folder.
bool plain_entry_name(std::string_view name);

// Writes `size` bytes from `src` at `offset` to `out` in 8 MiB pieces;
// `progress` is told the bytes written so far.
// Why a file couldn't be opened, read or written, and what to do about it, as the end of a sentence ("" or ": ..."):
// `code` is errno, `windows` GetLastError's code where there is one.
std::string file_trouble(int code, unsigned long windows, bool writing);

void copy_to_file(const Storage& src, uint64_t offset, uint64_t size, const std::filesystem::path& out,
                  const std::function<void(uint64_t)>& progress = {});

}  // namespace toad::nsp
