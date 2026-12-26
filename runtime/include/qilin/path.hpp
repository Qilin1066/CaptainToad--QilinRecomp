#pragma once
// UTF-8/native filesystem conversion, with no platform API headers.
#include <filesystem>
#include <string>
#include <string_view>

#include "qilin/rt/text.hpp"

namespace qilin {
inline std::filesystem::path native_path(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}
// Never throws for a name that is no text (half a UTF-16 pair, which Windows takes in a name and every library's
// u8string() throws on): a U+FFFD stands for what can't be written. One such file in a folder isn't the end of the program.
inline std::string utf8_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    std::string text;
    const std::wstring& from = path.native();
    text.reserve(from.size());
    for (size_t i = 0; i < from.size(); ++i) {
        char32_t c = from[i];
        if (c >= 0xD800 && c < 0xE000) {
            const char32_t low = c < 0xDC00 && i + 1 < from.size() ? char32_t(from[i + 1]) : 0;
            if (low >= 0xDC00 && low < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00), ++i;
            else c = 0xFFFD;
        }
        rt::append_utf8(text, c);
    }
    return text;
#else
    const auto text = path.u8string();
    return {text.begin(), text.end()};
#endif
}

// `path` without Windows' \\?\ in front (deep_path below), for a message.
inline std::filesystem::path plain_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const std::wstring& text = path.native();
    if (text.starts_with(L"\\\\?\\UNC\\")) return std::filesystem::path(L"\\\\" + text.substr(8));
    if (text.starts_with(L"\\\\?\\") && text.size() > 5 && text[5] == L':') return std::filesystem::path(text.substr(4));
#endif
    return path;
}

// `path` without "." and "..", but one with \\?\ in front as it is, its separators aside. (libc++, which the Windows
// downloads are built with, makes C:a of \\?\C:\a, which is another folder; Microsoft's library doesn't.)
inline std::filesystem::path normal_path(std::filesystem::path path) {
#if defined(_WIN32)
    if (path.native().starts_with(L"\\\\?\\")) return path.make_preferred();
#endif
    return path.lexically_normal();
}

// Paths should be absolute and normalized. Filesystem identity accounts for native aliases when they exist.
inline bool path_within(const std::filesystem::path& parent, std::filesystem::path child) {
    for (;;) {
        std::error_code ec;
        if (child == parent || std::filesystem::equivalent(parent, child, ec)) return true;
        const auto up = child.parent_path();
        if (up.empty() || up == child) return false;
        child = up;
    }
}

// Windows opens no path of 260 characters or more unless it is written as \\?\C:\... (or the PC's own setting allows
// long ones, which is off as Windows comes). `folder` written so where what lies below it, up to `room` characters
// further, may pass that; unchanged where it can't, and on every other system. Go on from it with `/ name` for one name
// at a time: a '/' in the text is no separator there.
inline std::filesystem::path deep_path(const std::filesystem::path& folder, size_t room = 130) {
#if defined(_WIN32)
    if (folder.empty() || folder.native().starts_with(L"\\\\?\\")) return folder;
    std::error_code ec;
    const std::filesystem::path whole = std::filesystem::absolute(folder, ec);
    if (ec || whole.native().size() + room < 260) return folder;
    const std::wstring text = normal_path(whole).make_preferred().wstring();
    if (text.starts_with(L"\\\\?\\")) return std::filesystem::path(text);  // (a name below a current folder written so)
    if (text.starts_with(L"\\\\")) return std::filesystem::path(L"\\\\?\\UNC\\" + text.substr(2));  // \\server\share
    return std::filesystem::path(L"\\\\?\\" + text);
#else
    static_cast<void>(room);
    return folder;
#endif
}

} // namespace qilin
