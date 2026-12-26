#pragma once

#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>

#include <qilin/path.hpp>

namespace nx {

struct LayoutInventory {
    uintmax_t files = 0, folders = 0, bytes = 0, empty_files = 0, redirects = 0, other = 0;
    std::string problem;
};

inline LayoutInventory inventory_layout_root(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    LayoutInventory result;
    std::error_code ec;
    const auto canonical = fs::canonical(root, ec);
    if (ec) {
        result.problem = "cannot resolve the folder (" + ec.message() + ")";
        return result;
    }
    for (fs::recursive_directory_iterator it(qilin::deep_path(canonical), ec), end; !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec) break;
        if (fs::is_symlink(status)) {
            ++result.redirects;
            it.disable_recursion_pending();
        } else if (fs::is_directory(status)) {
            const auto resolved = fs::canonical(it->path(), ec);
            if (ec) break;
            if (resolved != qilin::plain_path(it->path())) {
                ++result.redirects;
                it.disable_recursion_pending();
            } else {
                ++result.folders;
            }
        } else if (fs::is_regular_file(status)) {
            const auto size = it->file_size(ec);
            if (ec) break;
            if (size > std::numeric_limits<uintmax_t>::max() - result.bytes) {
                result.problem = "total file size overflows the inventory";
                break;
            }
            ++result.files;
            result.empty_files += size == 0;
            result.bytes += size;
        } else {
            ++result.other;
        }
    }
    if (ec) result.problem = "cannot complete the inventory (" + ec.message() + ")";
    return result;
}

struct LayoutResource { uintmax_t bytes = 0; const char* problem = nullptr; };

inline LayoutResource check_layout_resource(const std::filesystem::path& root,
                                            const std::filesystem::path& requested) {
    namespace fs = std::filesystem;
    if (requested.empty() || requested.has_root_path())
        return {0, "expected a path relative to RomFS"};
    std::error_code ec;
    const auto base = fs::canonical(root, ec);
    if (ec) return {0, "cannot resolve the RomFS root"};
    auto path = qilin::deep_path(base);
    for (const auto& part : requested) {
        if (part.empty() || part == "." || part == "..")
            return {0, "expected a RomFS path without empty, . or .. components"};
#ifdef _WIN32
        if (part.native().find(L':') != fs::path::string_type::npos)
            return {0, "expected a regular RomFS path without a stream name"};
#endif
        path /= part;
        const auto status = fs::symlink_status(path, ec);
        if (ec || !fs::exists(status)) return {0, "missing or unreadable RomFS file"};
        if (fs::is_symlink(status)) return {0, "RomFS file is reached through a redirected path"};
    }
    const auto resolved = fs::canonical(path, ec);
    if (ec || !fs::is_regular_file(path, ec) || ec)
        return {0, "missing or unreadable RomFS file"};
    if (!qilin::path_within(base, resolved))
        return {0, "RomFS file is reached through a redirected path"};
    const auto bytes = fs::file_size(path, ec);
    return ec ? LayoutResource{0, "cannot read the RomFS file size"} : LayoutResource{bytes, nullptr};
}

}  // namespace nx
