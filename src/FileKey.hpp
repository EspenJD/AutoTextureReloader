#pragma once

#include <Windows.h>
#include <filesystem>
#include <string>
#include <string_view>

namespace atr {

/**
 * Identity of a file for use as a map key: absolute, normalized and lower
 * case, matching how Windows compares names. Open files through their original
 * path, never through a key.
 */
using FileKey = std::wstring;

inline FileKey fileKey(std::filesystem::path const& path) {
    auto text = path.lexically_normal().make_preferred().native();
    if (text.empty()) return text;
    // towlower() ignores non-ASCII letters in the default C locale.
    FileKey key(text.size(), L'\0');
    auto const size = static_cast<int>(text.size());
    auto const written = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
        text.data(), size, key.data(), size, nullptr, nullptr, 0);
    return written == size ? key : text;
}

/**
 * Decode a path which came from the game. Cocos builds paths in the ANSI code
 * page of Windows, while mods often pass UTF-8.
 */
inline std::filesystem::path decodePath(std::string_view text) {
    auto const decode = [text](UINT codePage, DWORD flags) {
        auto const size = static_cast<int>(text.size());
        std::wstring wide(text.size(), L'\0');
        wide.resize(MultiByteToWideChar(codePage, flags, text.data(), size, wide.data(), size));
        return wide;
    };
    auto const utf8 = decode(CP_UTF8, MB_ERR_INVALID_CHARS);
    return utf8.empty() ? decode(CP_ACP, 0) : utf8;
}

/**
 * Encode a path for the game, which opens files with ANSI functions. Returns
 * an empty string if that is impossible: Windows would replace the letters it
 * does not have by similar ones, which can be the name of another file.
 */
inline std::string encodePath(std::filesystem::path const& path) {
    auto const& wide = path.native();
    auto const size = static_cast<int>(wide.size());
    std::string text(wide.size() * 4, '\0');
    auto const length = WideCharToMultiByte(CP_ACP, 0, wide.data(), size, text.data(), static_cast<int>(text.size()), nullptr, nullptr);
    text.resize(length);
    std::wstring back(text.size(), L'\0');
    back.resize(MultiByteToWideChar(CP_ACP, 0, text.data(), length, back.data(), length));
    return back == wide ? text : std::string();
}

inline bool isPlistKey(std::wstring_view key) {
    return key.ends_with(L".plist");
}

inline bool isImageKey(std::wstring_view key) {
    return key.ends_with(L".png") || key.ends_with(L".jpg") || key.ends_with(L".jpeg");
}

/** True when key names something below the directory root. */
inline bool isInside(std::wstring_view key, std::wstring_view root) {
    return key.size() > root.size() + 1 && key.starts_with(root)
        && (root.ends_with(L'\\') || key[root.size()] == L'\\');
}

}
