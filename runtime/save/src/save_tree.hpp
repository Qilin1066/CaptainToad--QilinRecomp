#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

#include "nx/save/commit.hpp"

namespace nx::save::detail {

enum class Copied { ok, failed, stopped };

Copied copy_tree(const std::filesystem::path& from, const std::filesystem::path& to,
                 bool durable, std::string& error, const StopAt& stop = {});
bool move_folder(const std::filesystem::path& from, const std::filesystem::path& to, std::string& error);
bool remove_folder(const std::filesystem::path& folder, std::string& error);

// Renames a save's folder in the data folder to the next backup's name (import.cpp): no room on the disk is needed.
bool set_aside(const std::filesystem::path& data, const std::filesystem::path& folder, std::string& error,
               std::filesystem::path* backup = nullptr);
// The next backup's folder, not made yet, of a name no other has; empty: none can be, with `error`.
std::filesystem::path next_backup(const std::filesystem::path& data, std::string& error, std::string_view label = {});

// Compare complete trees, including empty directories. A read failure returns false.
bool equal_trees(const std::filesystem::path& a, const std::filesystem::path& b);

// The caller has already recovered the save and flushed the prepared tree.
bool publish_prepared(const std::filesystem::path& data, const std::filesystem::path& prepared,
                      std::string& error, const StopAt& stop = {});

// The room left on a made-up disk, in bytes (tests; -1: the real one's): the copies of a save write that much and no more.
extern std::atomic<int64_t> room_for_test;

}  // namespace nx::save::detail
