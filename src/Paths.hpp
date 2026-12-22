#pragma once

#include "FileKey.hpp"

#include <Geode/Geode.hpp>
#include <filesystem>
#include <string>

namespace atr {

inline std::filesystem::path gameDirectory() { return geode::dirs::getGameDir().native(); }
inline std::filesystem::path resourcesDirectory() { return geode::dirs::getResourcesDir().native(); }

inline std::string toUtf8(std::filesystem::path const& path) {
    return geode::utils::string::wideToUtf8(path.native());
}
inline std::filesystem::path fromUtf8(std::string const& text) {
    return geode::utils::string::utf8ToWide(text);
}

/**
 * The file which the game would open for a resource name. With exactName the
 * name already selects a quality; otherwise the active -hd/-uhd version is
 * looked up, as for plists.
 */
inline std::filesystem::path resolveResource(std::string const& name, bool exactName) {
    auto path = fromUtf8(name);
    if (path.is_absolute()) return path;
    path = fromUtf8(cocos2d::CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), exactName));
    return path.is_absolute() ? path : gameDirectory() / path;
}

}
