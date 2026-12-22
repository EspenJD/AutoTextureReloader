#pragma once

#include <Geode/Geode.hpp>
#include <filesystem>
#include <string>
#include <vector>

namespace atr {
enum class ReloadStatus { Updated, Retry, Unsupported };

struct ReloadResult {
    ReloadStatus status;
    std::string message;
};

struct PreparedTexture {
    unsigned width = 0;
    unsigned height = 0;
    std::vector<unsigned char> pixels;
};

// Decode a stable file snapshot without touching Cocos or OpenGL. This is safe
// to call from the worker thread. WIC produces straight RGBA8; the color
// channels are converted to targetPremultiplied with the same integer rounding
// used by the upload path. maxTextureSize must be the renderer's limit.
ReloadResult decodeTexture(std::filesystem::path const& file, bool targetPremultiplied,
    unsigned maxTextureSize, PreparedTexture& output);

// Decode first so an atlas and its PNG can be validated together before either
// changes in the renderer. This wrapper only reads texture metadata and the GL
// limit on the main thread, then delegates pixels to decodeTexture().
ReloadResult prepareTexture(cocos2d::CCTexture2D* texture, std::filesystem::path const& file, PreparedTexture& output);
ReloadResult uploadTexture(cocos2d::CCTexture2D* texture, PreparedTexture const& image);

// Keeps the texture object, GPU name, alpha convention, and sampler parameters.
// Callers must refresh existing sprite UVs after a dimension change.
ReloadResult reloadTexture(cocos2d::CCTexture2D* texture, std::filesystem::path const& file);
}
