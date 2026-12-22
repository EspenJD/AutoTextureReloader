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
