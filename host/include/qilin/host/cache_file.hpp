#pragma once
#include <filesystem>
#include <span>
#include <string_view>

namespace qilin::host::cache_file {
// Unique temporary, checked write/flush/sync/close, then atomic replacement.
bool write(const std::filesystem::path& path, std::string_view bytes);
bool write_parts(const std::filesystem::path& path, std::span<const std::string_view> parts);
// Replace a whole journal plus the new batch; caller serializes updates.
bool append(const std::filesystem::path& path, std::string_view bytes);
}
