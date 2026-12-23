#pragma once

#include "FileKey.hpp"

#include <Geode/Geode.hpp>
#include <filesystem>
#include <string>
#include <system_error>

namespace atr {

inline std::filesystem::path gameDirectory() { return geode::dirs::getGameDir().native(); }
inline std::filesystem::path resourcesDirectory() { return geode::dirs::getResourcesDir().native(); }

inline std::string toUtf8(std::filesystem::path const& path) {
    return geode::utils::string::wideToUtf8(path.native());
}

/**
 * The file which the game would open for a resource name. With exactName the
 * name already selects a quality; otherwise the active -hd/-uhd version is
 * looked up, as for plists.
 */
inline std::filesystem::path resolveResource(std::string const& name, bool exactName) {
    auto path = decodePath(name);
    if (!path.is_absolute()) {
        path = decodePath(std::string(cocos2d::CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), exactName)));
        if (!path.is_absolute()) path = gameDirectory() / path;
    }
    // The game can have been started through a link or a short name such as
    // PROGRA~2, but changed files are reported below the real directory.
    static auto const resources = fileKey(resourcesDirectory());
    if (!isInside(fileKey(path), resources)) {
        std::error_code error;
        if (auto real = std::filesystem::weakly_canonical(path, error); !error) return real;
    }
    return path;
}

}
