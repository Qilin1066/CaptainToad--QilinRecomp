// PNG and tar, the little of each a capture needs (capture.hpp).
#include "qilin/host/capture.hpp"
#include "qilin/rt/file.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <new>
#include <initializer_list>
#include <string_view>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

namespace qilin::host {

namespace {

constexpr uint64_t kMaxTarMemberSize = (uint64_t{1} << 33) - 1;  // eleven octal digits

bool capture_destination_vacant(const std::filesystem::path& path) {
    std::error_code ec;
    // A dangling symlink still occupies the destination.
    return std::filesystem::symlink_status(path, ec).type() == std::filesystem::file_type::not_found;
}

constexpr auto kCrcTable = [] {
    std::array<std::array<uint32_t, 256>, 8> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[0][i] = c;
    }
    for (size_t row = 1; row < table.size(); ++row)
        for (uint32_t i = 0; i < 256; ++i) {
            const uint32_t c = table[row - 1][i];
            table[row][i] = table[0][c & 0xFF] ^ (c >> 8);
        }
    return table;
}();

uint32_t crc32_update(uint32_t crc, const uint8_t* p, size_t n) {
    // Each table row adds that many zero bytes after one input byte, allowing
    // the eight table reads to overlap instead of waiting on the previous byte.
    for (; n >= 8; n -= 8, p += 8) {
        uint32_t first;
        std::memcpy(&first, p, sizeof first);
        if constexpr (std::endian::native == std::endian::big) first = std::byteswap(first);
        first ^= crc;
        crc = kCrcTable[7][first & 0xFF] ^ kCrcTable[6][(first >> 8) & 0xFF] ^
              kCrcTable[5][(first >> 16) & 0xFF] ^ kCrcTable[4][first >> 24] ^
              kCrcTable[3][p[4]] ^ kCrcTable[2][p[5]] ^ kCrcTable[1][p[6]] ^ kCrcTable[0][p[7]];
    }
    for (size_t i = 0; i < n; ++i) crc = kCrcTable[0][(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}
void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
}
void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    put32(png, uint32_t(data.size()));
    const size_t from = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put32(png, ~crc32_update(0xFFFFFFFFu, png.data() + from, png.size() - from));
}

std::FILE* open_staged_tar(const std::filesystem::path& file, std::filesystem::path& stage) {
    static std::atomic<uint64_t> next{0};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        stage = file.parent_path() /
                (".qilin-capture-" + std::to_string(tick) + "-" + std::to_string(next.fetch_add(1, std::memory_order_relaxed)) + ".part");
        auto* out = rt::open_file(stage, "wbx");
        if (out || errno != EEXIST) return out;
    }
    return nullptr;
}

#if defined(_WIN32)
bool publish_capture_windows(const std::filesystem::path& stage, const std::filesystem::path& destination, bool replace) {
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    for (int attempt = 0;; ++attempt) {
        if (MoveFileExW(stage.c_str(), destination.c_str(), flags)) return true;
        const DWORD error = GetLastError();
        if (attempt == 50 ||
            (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION))
            return false;
        const DWORD attributes = GetFileAttributesW(destination.c_str());
        const bool can_retry = attributes == INVALID_FILE_ATTRIBUTES
            ? GetLastError() == ERROR_FILE_NOT_FOUND
            : replace && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY));
        if (!can_retry) return false;
        Sleep(10);
    }
}
#endif

#if !defined(_WIN32)
bool sync_descriptor(int fd) {
    int result;
    do {
        result = fsync(fd);
    } while (result == -1 && errno == EINTR);
    return result == 0;
}
#endif

void remove_staging_file(const std::filesystem::path& path) {
#if defined(_WIN32)
    for (int attempt = 0;; ++attempt) {
        if (DeleteFileW(path.c_str())) return;
        const DWORD error = GetLastError();
        if (attempt == 50 || (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION))
            return;
        Sleep(10);
    }
#else
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
#endif
}

bool publish_new_capture(const std::filesystem::path& stage, const std::filesystem::path& destination) {
#if defined(_WIN32)
    return publish_capture_windows(stage, destination, false);
#else
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned dont_replace = 1;
    if (syscall(SYS_renameat2, AT_FDCWD, stage.c_str(), AT_FDCWD, destination.c_str(), dont_replace) == 0)
        return true;
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) return false;
#elif defined(__APPLE__) && defined(RENAME_EXCL)
    if (renamex_np(stage.c_str(), destination.c_str(), RENAME_EXCL) == 0) return true;
    if (errno != EINVAL && errno != EOPNOTSUPP && errno != ENOTSUP) return false;
#endif
    // Older systems can publish a new name with a hard link. The caller
    // removes the staging name after publication.
    return link(stage.c_str(), destination.c_str()) == 0;
#endif
}
#if !defined(_WIN32)
void sync_capture_parent(const std::filesystem::path& published) {
    // Persist the directory entry after handing off the staged file.
    // Some filesystems cannot sync directories. Publication still succeeded.
    const int dir = open(published.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) {
        (void)sync_descriptor(dir);
        ::close(dir);
    }
}
#endif

}  // namespace

std::string capture_archive_name() {
    static std::atomic<uint64_t> serial{0};
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    const bool converted = localtime_s(&local, &now) == 0;
    const auto process = GetCurrentProcessId();
#else
    const bool converted = localtime_r(&now, &local) != nullptr;
    const auto process = getpid();
#endif
    char date[32]{};
    const char* stamp = converted && std::strftime(date, sizeof date, "%Y%m%d-%H%M%S", &local) ? date : "unknown";
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::string("capture-") + stamp + "-" + std::to_string(process) + "-" +
           std::to_string(tick) + "-" + std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
}

namespace {

constexpr size_t kPngBlock = 65535;

size_t png_data_size(std::span<const uint8_t> rgba, uint32_t width, uint32_t height, bool keep_alpha) {
    if (!width || !height || (!keep_alpha && (width > 16384 || height > 16384)) ||
        rgba.size() % 4 || uint64_t{width} * height != rgba.size() / 4)
        return 0;
    constexpr uint64_t max_chunk = 0x7fff'ffff;
    const uint32_t channels = keep_alpha ? 4 : 3;
    if (uint64_t{width} * height > max_chunk / channels) return 0;
    const uint64_t raw = (uint64_t{width} * channels + 1) * height;
    const uint64_t compressed = raw + ((raw + kPngBlock - 1) / kPngBlock) * 5 + 6;
    return compressed <= max_chunk ? static_cast<size_t>(compressed) : 0;
}

template <typename Write>
bool emit_png(std::span<const uint8_t> rgba, uint32_t width, uint32_t height, size_t idat_size, bool keep_alpha, Write write) {
    std::vector<uint8_t> prefix = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> header;
    put32(header, width);
    put32(header, height);
    header.insert(header.end(), {8, uint8_t(keep_alpha ? 6 : 2), 0, 0, 0}); // 8-bit RGB or RGBA, deflate, no interlace
    chunk(prefix, "IHDR", header);
    put32(prefix, static_cast<uint32_t>(idat_size));
    if (!write(prefix)) return false;

    const uint8_t zlib_start[] = {'I', 'D', 'A', 'T', 0x78, 0x01};
    uint32_t crc = 0xFFFFFFFFu;
    const auto write_idat = [&](std::span<const uint8_t> data) {
        crc = crc32_update(crc, data.data(), data.size());
        return write(data);
    };
    if (!write_idat(zlib_start)) return false;

    const size_t stride = size_t{width} * (keep_alpha ? 4 : 3) + 1;
    constexpr size_t kAdlerBatch = 5552;
    size_t remaining = stride * height, block_left = 0;
    std::vector<uint8_t> row(stride);
    uint32_t a = 1, b = 0;
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* line = rgba.data() + size_t{y} * width * 4;
        uint8_t* out = row.data() + 1;  // first byte is filter 0
        if (keep_alpha) {
            std::memcpy(out, line, stride - 1);
        } else {
            for (uint32_t x = 0; x < width; ++x, out += 3, line += 4) {
                out[0] = line[0];
                out[1] = line[1];
                out[2] = line[2];
            }
        }
        for (size_t i = 0; i < stride;) {
            if (!block_left) {
                block_left = std::min(remaining, kPngBlock);
                remaining -= block_left;
                const uint8_t block[] = {uint8_t(remaining == 0), uint8_t(block_left), uint8_t(block_left >> 8),
                                         uint8_t(~block_left), uint8_t(~block_left >> 8)};
                if (!write_idat(block)) return false;
            }
            const size_t count = std::min({stride - i, block_left, kAdlerBatch});
            if (!write_idat(std::span(row).subspan(i, count))) return false;
            block_left -= count;
            const size_t end = i + count;
            for (; i < end; ++i) {
                a += row[i];
                b += a;
            }
            a %= 65521;
            b %= 65521;
        }
    }
    std::vector<uint8_t> end;
    put32(end, b << 16 | a);
    crc = crc32_update(crc, end.data(), end.size());
    put32(end, ~crc);
    chunk(end, "IEND", {});
    return write(end);
}

}  // namespace

uint32_t capture_crc32(std::span<const uint8_t> encoded) {
    return ~crc32_update(0xFFFFFFFFu, encoded.data(), encoded.size());
}

size_t rgb_png_size(std::span<const uint8_t> rgba, uint32_t width, uint32_t height) {
    const size_t size = png_data_size(rgba, width, height, false);
    return size ? size + 57 : 0;  // PNG signature and IHDR, IDAT and IEND overhead.
}

std::vector<uint8_t> png_rgb(std::span<const uint8_t> rgba, uint32_t width, uint32_t height) try {
    const size_t data_size = png_data_size(rgba, width, height, false);
    if (!data_size) return {};
    std::vector<uint8_t> png;
    png.reserve(data_size + 57);  // signature and the overhead of IHDR, IDAT and IEND
    emit_png(rgba, width, height, data_size, false, [&](std::span<const uint8_t> bytes) {
        png.insert(png.end(), bytes.begin(), bytes.end());
        return true;
    });
    return png;
} catch (const std::bad_alloc&) {
    return {};
}

static bool write_png(std::FILE* out, std::span<const uint8_t> rgba, uint32_t width, uint32_t height, bool keep_alpha,
                      PngChecksum* checksum = nullptr) try {
    const size_t data_size = png_data_size(rgba, width, height, keep_alpha);
    if (!out || !data_size) return false;
    std::array<uint8_t, 65536> pending;
    size_t used = 0;
    size_t written = 0;
    uint32_t crc = 0xFFFFFFFFu;
    const auto write = [&](const uint8_t* data, size_t size) {
        if (std::fwrite(data, 1, size, out) != size) return false;
        if (checksum) {
            written += size;
            crc = crc32_update(crc, data, size);
        }
        return true;
    };
    const auto flush = [&] {
        if (!write(pending.data(), used)) return false;
        used = 0;
        return true;
    };
    const bool ok = emit_png(rgba, width, height, data_size, keep_alpha, [&](std::span<const uint8_t> bytes) {
        if (bytes.size() > pending.size() - used && !flush()) return false;
        if (bytes.size() > pending.size()) return write(bytes.data(), bytes.size());
        std::memcpy(pending.data() + used, bytes.data(), bytes.size());
        used += bytes.size();
        return true;
    }) && flush();
    if (ok && checksum) *checksum = {written, ~crc};
    return ok;
} catch (const std::bad_alloc&) {
    return false;
}

bool write_rgb_png(std::FILE* out, std::span<const uint8_t> rgba, uint32_t width, uint32_t height,
                   PngChecksum* checksum) {
    return write_png(out, rgba, width, height, false, checksum);
}

bool write_rgba_png(std::FILE* out, std::span<const uint8_t> rgba, uint32_t width, uint32_t height) {
    return write_png(out, rgba, width, height, true);
}

static bool store_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit, bool replace) {
    namespace fs = std::filesystem;
    if (!rt::valid_file_path(file) || !emit) return false;
    std::error_code ec;
    auto destination = fs::absolute(file, ec);
    if (ec) return false;
    auto status = fs::symlink_status(destination, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) return false;
    if (!replace && fs::exists(status)) return false;
    if (fs::is_symlink(status)) {
        destination = fs::canonical(destination, ec);
        if (ec) return false;
        status = fs::status(destination, ec);
        if (ec || !fs::is_regular_file(status)) return false;
    } else if (fs::exists(status) && !fs::is_regular_file(status)) {
        return false;  // An encoder can do substantial work before an obstructed destination is detected.
    }
    std::filesystem::path stage;
    std::FILE* out = open_staged_tar(destination, stage);
    if (!out) return false;
    bool ok;
    try {
        ok = emit(out) && !std::ferror(out) && rt::sync_file(out);
    } catch (...) {
        std::fclose(out);
        remove_staging_file(stage);
        throw;
    }
    ok = std::fclose(out) == 0 && ok;
    if (ok) {
        if (!replace) {
            ok = publish_new_capture(stage, destination);
        } else {
#if defined(_WIN32)
            ok = publish_capture_windows(stage, destination, true);
#else
            std::filesystem::rename(stage, destination, ec);
            ok = !ec;
#endif
        }
    }
    remove_staging_file(stage);
#if !defined(_WIN32)
    if (ok) sync_capture_parent(destination);
#endif
    return ok;
}

bool replace_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit) {
    return store_capture(file, emit, true);
}

bool create_capture(const std::filesystem::path& file, const std::function<bool(std::FILE*)>& emit) {
    return store_capture(file, emit, false);
}

TarWriter::TarWriter(const std::filesystem::path& file) {
    if (!rt::valid_file_path(file)) return;
    std::error_code ec;
    file_ = std::filesystem::absolute(file, ec);
    if (ec || !capture_destination_vacant(file_)) return;
    out_ = open_staged_tar(file_, temporary_);
    ok_ = out_ != nullptr;
}

TarWriter::~TarWriter() {
    if (!out_) return;
    std::fclose(out_);
    remove_staging_file(temporary_);
}

bool TarWriter::header(const std::string& name, uint64_t size) {
    constexpr std::size_t name_bytes = 100, prefix_bytes = 155;
    if (name.empty() || name.size() > prefix_bytes + 1 + name_bytes || size > kMaxTarMemberSize) return false;
    for (const unsigned char c : name)
        if (c < 0x20 || c == 0x7f || c == '\\' || c == ':') return false;
    std::string_view components(name);
    for (;;) {
        const auto slash = components.find('/');
        const auto component = components.substr(0, slash);
        if (component.empty() || component == "." || component == "..") return false;
        if (slash == components.npos) break;
        if (members_.contains(std::string_view(name).substr(0, name.size() - components.size() + slash))) return false;
        components.remove_prefix(slash + 1);
    }
    if (members_.contains(name)) return false;
    const std::string prefix = name + '/';
    const auto descendant = members_.lower_bound(prefix);
    if (descendant != members_.end() && descendant->starts_with(prefix)) return false;
    char h[512] = {};
    std::string_view member(name);
    if (member.size() > name_bytes) {
        const auto split = member.rfind('/', prefix_bytes);
        if (split == member.npos || member.size() - split - 1 > name_bytes) return false;
        std::memcpy(h + 345, member.data(), split);
        member.remove_prefix(split + 1);
    }
    std::memcpy(h, member.data(), member.size());
    std::snprintf(h + 100, 8, "%07o", 0644u);
    std::snprintf(h + 108, 8, "%07o", 0u);
    std::snprintf(h + 116, 8, "%07o", 0u);
    std::snprintf(h + 124, 12, "%011llo", static_cast<unsigned long long>(size));
    const auto utc = std::time(nullptr);
    const auto stamp = utc > 0 ? std::min(static_cast<uint64_t>(utc), kMaxTarMemberSize) : 0;
    std::snprintf(h + 136, 12, "%011llo", static_cast<unsigned long long>(stamp));
    std::memset(h + 148, 0x20, 8);  // the checksum's own field counts as spaces
    h[156] = 0x30;                  // "0": a file
    std::memcpy(h + 257, "ustar", 6);
    h[263] = h[264] = 0x30;
    unsigned sum = 0;
    for (const char c : h) sum += static_cast<unsigned char>(c);
    std::snprintf(h + 148, 7, "%06o", sum);
    h[155] = 0x20;
    members_.insert(name);
    return std::fwrite(h, 1, sizeof h, out_) == sizeof h;
}

bool TarWriter::pad(uint64_t size) {
    static const char zeros[512] = {};
    const size_t bytes = static_cast<size_t>((512 - size % 512) % 512);
    return bytes == 0 || std::fwrite(zeros, 1, bytes, out_) == bytes;
}

void TarWriter::add(const std::string& name, const void* data, size_t size) {
    if (!out_) return;
    ok_ = ok_ && (!size || data) && header(name, size) && (!size || std::fwrite(data, 1, size, out_) == size) && pad(size);
}

bool TarWriter::add_file(const std::string& name, const std::filesystem::path& file) {
    if (!rt::valid_file_path(file)) return false;
    if (!out_ || !ok_) return false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(file, ec)) return false;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto length = in.tellg();
    if (length < 0) return false;
    const auto size = static_cast<uint64_t>(length);
    // An optional log that cannot fit in ustar must not invalidate the capture.
    if (size > kMaxTarMemberSize || !in.seekg(0)) return false;
    const auto member_start = rt::tell_file(out_);
    if (member_start < 0 || !header(name, size)) return ok_ = false;
    char block[65536];
    for (uint64_t remaining = size; remaining;) {
        const size_t bytes = static_cast<size_t>(std::min<uint64_t>(remaining, sizeof block));
        if (!in.read(block, static_cast<std::streamsize>(bytes))) {
            // The optional source changed or became unreadable after its
            // header was written. Discard the whole member, including any
            // blocks already copied. An output error still fails the archive.
            ok_ = std::fflush(out_) == 0 && !rt::truncate_file(out_, member_start) &&
                  rt::seek_file(out_, member_start, SEEK_SET);
            if (ok_) members_.erase(name);
            return false;
        }
        if (std::fwrite(block, 1, bytes, out_) != bytes) return ok_ = false;
        remaining -= bytes;
    }
    return ok_ = pad(size);
}

bool TarWriter::close() {
    if (!out_) return ok_;
    static const char zeros[1024] = {};
    ok_ = ok_ && std::fwrite(zeros, 1, sizeof zeros, out_) == sizeof zeros;
    ok_ = ok_ && rt::sync_file(out_);
    ok_ = std::fclose(out_) == 0 && ok_;
    out_ = nullptr;
    ok_ = ok_ && publish_new_capture(temporary_, file_);
    remove_staging_file(temporary_);
#if !defined(_WIN32)
    if (ok_) sync_capture_parent(file_);
#endif
    return ok_;
}

}  // namespace qilin::host
