#pragma once
#include <filesystem>
#include <span>
#include <string_view>

namespace qilin::host::cache_file {
// Unique temporary, checked write/flush/sync/close, then atomic replacement.
bool write(const std::filesystem::path& path, std::string_view bytes);
// Without `flush` the bytes aren't forced to the disk before the file takes the old one's place: a crash of the program
// loses nothing, a power cut may leave a damaged file. Only for one whose reader checks it and that can be made anew
// (a pipeline cache of 27 MB took 0.7 s to force out, at every quitting that saved one).
bool write_parts(const std::filesystem::path& path, std::span<const std::string_view> parts, bool flush = true);
// Replace a whole journal plus the new batch; caller serializes updates.
bool append(const std::filesystem::path& path, std::string_view bytes);
}
