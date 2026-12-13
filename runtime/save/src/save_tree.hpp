#pragma once

#include "nx/save/commit.hpp"

namespace nx::save::detail {

enum class Copied { ok, failed, stopped };

Copied copy_tree(const std::filesystem::path& from, const std::filesystem::path& to,
                 bool durable, std::string& error, const StopAt& stop = {});
bool move_folder(const std::filesystem::path& from, const std::filesystem::path& to, std::string& error);
bool remove_folder(const std::filesystem::path& folder, std::string& error);

// Compare complete trees, including empty directories. A read failure returns false.
bool equal_trees(const std::filesystem::path& a, const std::filesystem::path& b);

// The caller has already recovered the save and flushed the prepared tree.
bool publish_prepared(const std::filesystem::path& data, const std::filesystem::path& prepared,
                      std::string& error, const StopAt& stop = {});

}  // namespace nx::save::detail
