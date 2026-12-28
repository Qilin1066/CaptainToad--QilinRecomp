#pragma once
// What the game opened, in which order: from its start to the title, and for each course from its first file on. Learned
// as it plays and kept in the data folder, so that the next time the same files are read from the disk before the game
// asks for them (read_ahead.cpp). Names only; nothing here touches a file.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "qilin/rt/text.hpp"

namespace nx {

// A file of the RomFS (`add_on` 0) or of an add-on content (its index), by its path inside, as one word:
// "rom:StageData/X.szs", "aoc1:StageData/X.szs".
inline std::string load_name(uint32_t add_on, std::string_view inside) {
    return (add_on ? "aoc" + std::to_string(add_on) : std::string("rom")) + ":" + std::string(inside);
}

class LoadOrder {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr const char* kStart = "start";
    static constexpr auto kQuiet = std::chrono::seconds(4);  // nothing opened for so long: that load is over
    static constexpr size_t kMostFiles = 600, kMostGroups = 400;

    LoadOrder() { begin(kStart); }

    static bool begins_a_course(std::string_view name) {
        const size_t colon = name.find(':');
        return colon != name.npos && name.substr(colon + 1).starts_with("StageData/");
    }

    // The game opened `name`. True: a course begins with it; ahead(name) is what followed the last time.
    bool opened(const std::string& name, Clock::time_point now) {
        settle(now);
        last_ = now;
        const bool course = begins_a_course(name);
        // (A course's own files come in a row; one more later on is a part of it, which has followers of its own.)
        const bool fresh = course && (key_.empty() || only_courses_ == false);
        if (fresh) {
            note(name);  // (the load before ends with it, and leads on to it)
            close();
            begin(name);
        }
        if (key_.empty()) return false;
        only_courses_ = only_courses_ && course;
        note(name);
        return fresh;
    }
    // After a while without a file the load counts as over; true when something was learned that isn't kept yet.
    bool settle(Clock::time_point now) {
        if (!key_.empty() && !files_.empty() && now - last_ >= kQuiet) close();
        return changed_;
    }
    bool going_on() const { return !key_.empty() && !files_.empty(); }

    // The files that followed `key` the last time, and those that followed the course files among them.
    std::vector<std::string> ahead(const std::string& key) const {
        std::vector<std::string> out;
        std::unordered_set<std::string_view> seen, groups;
        std::string_view group = key;
        while (groups.insert(group).second) {
            const auto at = groups_.find(group);
            if (at == groups_.end()) break;
            std::string_view next;
            for (const std::string& name : at->second) {
                if (seen.insert(name).second) {
                    out.push_back(name);
                    if (out.size() == kMostFiles) return out;
                }
                if (name != group && begins_a_course(name)) next = name;
            }
            if (next.empty()) break;
            group = next;
        }
        return out;
    }
    bool knows(std::string_view key) const { return groups_.contains(key); }
    const std::string& now() const { return key_; }  // the load going on, by its first file; empty: none

    // The course played last, for the next start; empty: not known.
    const std::string& last_course() const { return last_course_; }
    void played(const std::string& name) {
        if (last_course_ != name) last_course_ = name, changed_ = true;
    }

    // The file's text (and that all of it is kept now).
    std::string text() {
        changed_ = false;
        std::string out = "# What the game loads, in its order: read ahead from the disk the next time. Safe to delete.\n";
        if (!last_course_.empty()) out += "last " + last_course_ + "\n";
        for (const auto& [key, files] : groups_) {
            out += "[" + key + "]\n";
            for (const std::string& name : files) out += name + "\n";
        }
        return out;
    }
    // Lines that aren't its own are left out.
    void read(std::string_view text) {
        std::vector<std::string>* group = nullptr;
        while (!text.empty()) {
            const size_t end = text.find('\n');
            std::string_view line = text.substr(0, end);
            text = end == text.npos ? std::string_view{} : text.substr(end + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
            if (!group && line.starts_with("last ") && plain(line.substr(5)) && begins_a_course(line.substr(5))) {
                last_course_ = line.substr(5);
            } else if (line.size() > 2 && line.front() == '[' && line.back() == ']') {
                line = line.substr(1, line.size() - 2);
                group = groups_.size() < kMostGroups && (line == kStart || (plain(line) && begins_a_course(line)))
                            ? &groups_[std::string(line)] : nullptr;
            } else if (group && group->size() < kMostFiles && plain(line)) {
                group->emplace_back(line);
            }
        }
    }

private:
    // "rom:" or "aoc<n>:" and a path that stays inside.
    static bool plain(std::string_view name) {
        const size_t colon = name.find(':');
        if (colon == name.npos || colon + 1 == name.size() || name.size() > 512) return false;
        const std::string_view mount = name.substr(0, colon), path = name.substr(colon + 1);
        if (mount != "rom" && !(mount.starts_with("aoc") && mount.size() > 3 && mount.size() < 8 &&
                                mount.find_first_not_of("0123456789", 3) == mount.npos))
            return false;
        // (Letters that are none, of a damaged file, made no path: the reading ahead stopped there, and at every later start.)
        for (std::string_view rest = path; !rest.empty();) {
            const size_t n = qilin::rt::utf8_character(rest);
            if (!n) return false;
            rest.remove_prefix(n);
        }
        return path.front() != '/' && path.find_first_of("\\:") == path.npos && path.find("..") == path.npos &&
               std::ranges::none_of(path, [](char c) { return static_cast<unsigned char>(c) < 0x20; });
    }
    void begin(std::string key) {
        key_ = std::move(key);
        files_.clear(), seen_.clear();
        only_courses_ = key_ != kStart;
    }
    void note(const std::string& name) {
        if (!key_.empty() && files_.size() < kMostFiles && seen_.insert(name).second) files_.push_back(name);
    }
    void close() {
        if (key_.empty()) return;
        const auto at = groups_.find(key_);
        if (at != groups_.end()) {
            // What was loaded before and not this time stays, behind, unless this was (nearly) a whole load.
            size_t gone = 0;
            for (const std::string& name : at->second) gone += !seen_.contains(name);
            if (files_.size() < at->second.size() * 3 / 4 || gone <= at->second.size() / 10)
                for (const std::string& name : at->second)
                    if (files_.size() < kMostFiles && seen_.insert(name).second) files_.push_back(name);
        }
        // (The same files in a slightly other order, as the game's threads have it, aren't worth a write.)
        const bool same = at != groups_.end() && at->second.size() == files_.size() &&
                          std::ranges::all_of(at->second, [&](const std::string& name) { return seen_.contains(name); });
        if (!same && (at != groups_.end() || groups_.size() < kMostGroups)) {
            groups_[key_] = files_;
            changed_ = true;
        }
        key_.clear();
        files_.clear(), seen_.clear();
    }

    std::map<std::string, std::vector<std::string>, std::less<>> groups_;
    std::string last_course_;
    std::string key_;  // the load going on; empty: none
    std::vector<std::string> files_;
    std::unordered_set<std::string> seen_;
    bool only_courses_ = false, changed_ = false;
    Clock::time_point last_{};
};

// The words in a course's data (its objects' names among them): runs of letters, digits and '_' of three and more.
// The returned views borrow the course data.
inline std::vector<std::string_view> words_in(std::string_view data) {
    std::vector<std::string_view> out;
    std::unordered_set<std::string_view> seen;
    const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
    for (size_t at = 0; at < data.size();) {
        if (!letter(data[at])) {
            ++at;
            continue;
        }
        const size_t from = at;
        while (at < data.size() && letter(data[at])) ++at;
        if (const std::string_view word = data.substr(from, at - from); word.size() >= 3 && word.size() <= 80 && seen.insert(word).second)
            out.emplace_back(word);
    }
    return out;
}

}  // namespace nx
