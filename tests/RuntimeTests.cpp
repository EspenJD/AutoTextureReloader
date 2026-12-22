#ifdef ATR_RUNTIME_TESTS

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <Geode/Geode.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/cocos/platform/CCImage.h>
#include <Geode/cocos/sprite_nodes/CCSpriteBatchNode.h>
#include <Geode/cocos/sprite_nodes/CCSpriteFrameCache.h>
#include <Geode/binding/GJGarageLayer.hpp>
#include <Geode/modify/MenuLayer.hpp>

#include "../src/ReloadDiagnostics.hpp"
#include "../src/SpriteRefresh.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace geode::prelude;

namespace {

constexpr std::string_view kTestExecutableName = "AutoTextureReloaderTest";
constexpr std::string_view kTestRootName = "auto-texture-reloader-runtime";

struct Report {
    std::vector<std::string> lines;
    int failures = 0;

    void check(bool condition, std::string_view name) {
        auto line = std::string(condition ? "PASS " : "FAIL ") + std::string(name);
        lines.push_back(line);
        if (condition) {
            log::info("[auto-texture-tests] {}", line);
        }
        else {
            ++failures;
            log::error("[auto-texture-tests] {}", line);
        }
    }

    void note(std::string_view text) {
        lines.emplace_back("NOTE " + std::string(text));
        log::info("[auto-texture-tests] NOTE {}", text);
    }
};

struct Color {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    std::uint8_t a = 255;
};

struct SamplerParameters {
    bool valid = false;
    GLint minFilter = 0;
    GLint magFilter = 0;
    GLint wrapS = 0;
    GLint wrapT = 0;

    bool operator==(SamplerParameters const& other) const {
        return valid && other.valid && minFilter == other.minFilter &&
            magFilter == other.magFilter && wrapS == other.wrapS && wrapT == other.wrapT;
    }
};

Report g_report;
bool g_menuScheduled = false;
bool g_finished = false;

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string pathString(std::filesystem::path const& path) {
    auto result = utils::string::pathToString(path);
    // Cocos' content manager treats resource names as URL-style paths even on
    // Windows.  Keep all fixture names in that form so an absolute filesystem
    // path and its Resources-relative spelling resolve identically.
    std::replace(result.begin(), result.end(), '\\', '/');
    return result;
}

std::filesystem::path resultDirectory() {
    return std::filesystem::absolute(dirs::getGameDir()).parent_path() / "runtime-results";
}

bool isolatedSavePaths() {
    auto const expected = lower(std::string(kTestExecutableName));
    auto const saveName = lower(pathString(dirs::getSaveDir().filename()));
    auto const geodeSaveParent = lower(pathString(dirs::getGeodeSaveDir().parent_path().filename()));

    auto writablePath = std::filesystem::path();
    if (auto fileUtils = CCFileUtils::sharedFileUtils()) {
        writablePath = std::filesystem::path(pathString(fileUtils->getWritablePath().c_str()));
    }
    auto const writable = lower(pathString(writablePath));

    return saveName == expected && geodeSaveParent == expected &&
        writable.find(expected) != std::string::npos;
}

bool isolatedGamePaths() {
    auto const gameDirectory = std::filesystem::absolute(dirs::getGameDir());
    auto const resourcesDirectory = std::filesystem::absolute(dirs::getResourcesDir());
    auto const gameName = lower(pathString(gameDirectory.filename()));

    // The runner is deliberately copied to build/runtime. Requiring this shape
    // prevents a test launch from mutating the user's normal Resources folder.
    return gameName == "runtime" && resourcesDirectory.parent_path() == gameDirectory &&
        std::filesystem::is_directory(resourcesDirectory);
}

bool verifyIsolationBeforeMutations() {
    auto const saveIsolated = isolatedSavePaths();
    g_report.check(saveIsolated, "isolated Geometry Dash save path");
    if (auto fileUtils = CCFileUtils::sharedFileUtils()) {
        auto const writable = pathString(fileUtils->getWritablePath().c_str());
        g_report.check(lower(writable).find(lower(std::string(kTestExecutableName))) != std::string::npos,
            "isolated Cocos writable path");
    }
    else {
        g_report.check(false, "Cocos writable path available");
    }

    auto const geodeSave = dirs::getGeodeSaveDir();
    g_report.check(lower(pathString(geodeSave.parent_path().filename())) ==
        lower(std::string(kTestExecutableName)), "isolated Geode save path");

    auto const gameDirectory = std::filesystem::absolute(dirs::getGameDir());
    auto const resourcesDirectory = std::filesystem::absolute(dirs::getResourcesDir());
    g_report.check(lower(pathString(gameDirectory.filename())) == "runtime",
        "isolated game directory");
    g_report.check(resourcesDirectory.parent_path() == gameDirectory,
        "Resources directory belongs to isolated game");
    g_report.check(std::filesystem::is_directory(resourcesDirectory),
        "isolated Resources directory exists");
    return saveIsolated && isolatedGamePaths();
}

void writeResultsAndExit() {
    if (g_finished) return;
    g_finished = true;

    std::error_code error;
    auto const directory = resultDirectory();
    std::filesystem::create_directories(directory, error);
    auto const outputPath = directory / "runtime-tests.txt";
    std::ofstream output(outputPath, std::ios::binary | std::ios::trunc);
    if (!output) {
        log::error("[auto-texture-tests] cannot write {}", pathString(outputPath));
    }
    else {
        for (auto const& line : g_report.lines) output << line << '\n';
        output << (g_report.failures == 0 ? "RESULT PASS\n" : "RESULT FAIL\n");
        output.flush();
        output.close();
        log::info("[auto-texture-tests] results: {}", pathString(outputPath));
    }

    std::fflush(nullptr);
    if (auto director = CCDirector::sharedDirector()) director->end();
}

bool writePng(std::filesystem::path const& path, int width, int height, Color color) {
    if (width <= 0 || height <= 0) return false;

    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) *
        static_cast<std::size_t>(height) * 4, 0);
    for (std::size_t index = 0; index < pixels.size(); index += 4) {
        pixels[index] = color.r;
        pixels[index + 1] = color.g;
        pixels[index + 2] = color.b;
        pixels[index + 3] = color.a;
    }

    auto image = new CCImage();
    auto const initialized = image->initWithImageData(
        pixels.data(), static_cast<int>(pixels.size()), CCImage::kFmtRawData,
        width, height, 8
    );
    auto const saved = initialized && image->saveToFile(pathString(path).c_str(), false);
    image->release();
    return saved;
}

bool writePngPixels(std::filesystem::path const& path, int width, int height,
                    std::vector<Color> const& source) {
    if (width <= 0 || height <= 0 || source.size() !=
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height)) {
        return false;
    }

    std::vector<std::uint8_t> pixels(source.size() * 4, 0);
    for (std::size_t index = 0; index < source.size(); ++index) {
        pixels[index * 4] = source[index].r;
        pixels[index * 4 + 1] = source[index].g;
        pixels[index * 4 + 2] = source[index].b;
        pixels[index * 4 + 3] = source[index].a;
    }

    auto image = new CCImage();
    auto const initialized = image->initWithImageData(
        pixels.data(), static_cast<int>(pixels.size()), CCImage::kFmtRawData,
        width, height, 8
    );
    auto const saved = initialized && image->saveToFile(pathString(path).c_str(), false);
    image->release();
    return saved;
}

void fillRect(std::vector<Color>& pixels, int width, int height,
              int x, int y, int rectWidth, int rectHeight, Color color) {
    if (rectWidth <= 0 || rectHeight <= 0) return;
    for (int row = y; row < y + rectHeight; ++row) {
        for (int column = x; column < x + rectWidth; ++column) {
            if (row >= 0 && row < height && column >= 0 && column < width) {
                pixels[static_cast<std::size_t>(row) * width + column] = color;
            }
        }
    }
}

struct AtlasFrameSpec {
    std::string name;
    std::vector<std::string> aliases;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool rotated = false;
    int offsetX = 0;
    int offsetY = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
};

struct AtlasSpec {
    int width = 0;
    int height = 0;
    Color background{};
    std::vector<AtlasFrameSpec> frames;
};

std::string plistPoint(int x, int y) {
    return fmt::format("{{{}, {}}}", x, y);
}

std::string plistSize(int width, int height) {
    return fmt::format("{{{}, {}}}", width, height);
}

std::string plistRect(AtlasFrameSpec const& frame) {
    return "{{" + std::to_string(frame.x) + ", " + std::to_string(frame.y) + "}, {" +
        std::to_string(frame.width) + ", " + std::to_string(frame.height) + "}}";
}

std::string atlasPlist(AtlasSpec const& atlas, std::string_view textureFileName) {
    std::ostringstream output;
    output << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
              "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
              "<plist version=\"1.0\"><dict>\n"
              "<key>frames</key><dict>\n";

    for (auto const& frame : atlas.frames) {
        output << "<key>" << frame.name << "</key><dict>\n"
               << "<key>aliases</key><array>\n";
        for (auto const& alias : frame.aliases) {
            output << "<string>" << alias << "</string>\n";
        }
        output << "</array>\n"
               << "<key>spriteOffset</key><string>"
               << plistPoint(frame.offsetX, frame.offsetY) << "</string>\n"
               << "<key>spriteSize</key><string>"
               << plistSize(frame.width, frame.height) << "</string>\n"
               << "<key>spriteSourceSize</key><string>"
               << plistSize(frame.sourceWidth, frame.sourceHeight) << "</string>\n"
               << "<key>textureRect</key><string>"
               << plistRect(frame) << "</string>\n"
               << "<key>textureRotated</key>"
               << (frame.rotated ? "<true/>\n" : "<false/>\n")
               << "</dict>\n";
    }

    output << "</dict>\n"
              "<key>metadata</key><dict>\n"
              "<key>format</key><integer>3</integer>\n"
              "<key>textureFileName</key><string>" << textureFileName << "</string>\n"
              "<key>realTextureFileName</key><string>" << textureFileName << "</string>\n"
              "<key>size</key><string>" << plistSize(atlas.width, atlas.height) << "</string>\n"
              "</dict>\n</dict></plist>\n";
    return output.str();
}

bool writeText(std::filesystem::path const& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.flush();
    output.close();
    return output.good();
}

bool writeAtlasImage(std::filesystem::path const& pngPath, AtlasSpec const& atlas,
                     std::array<Color, 6> const& palette) {
    std::vector<Color> pixels(static_cast<std::size_t>(atlas.width) * atlas.height,
                              atlas.background);
    for (std::size_t index = 0; index < atlas.frames.size(); ++index) {
        auto const& frame = atlas.frames[index];
        fillRect(pixels, atlas.width, atlas.height, frame.x, frame.y,
                 frame.width, frame.height, palette[index % palette.size()]);
    }
    return writePngPixels(pngPath, atlas.width, atlas.height, pixels);
}

bool writeAtlas(std::filesystem::path const& pngPath,
                std::filesystem::path const& plistPath,
                AtlasSpec const& atlas,
                std::array<Color, 6> const& palette) {
    return writeAtlasImage(pngPath, atlas, palette) &&
        writeText(plistPath, atlasPlist(atlas, pngPath.filename().string()));
}

bool writeInvalid(std::filesystem::path const& path) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    constexpr std::array<char, 18> invalid = {
        'n', 'o', 't', '-', 'a', '-', 'p', 'n', 'g', '\n',
        0, 1, 2, 3, 4, 5, 6, 7,
    };
    output.write(invalid.data(), static_cast<std::streamsize>(invalid.size()));
    output.flush();
    return output.good();
}

bool writeAtomicPng(std::filesystem::path const& path, int width, int height, Color color) {
    auto temporary = path;
    // Keep .png as the final suffix so CCImage's encoder can author it.
    temporary += ".atr-temporary.png";
    std::error_code error;
    std::filesystem::remove(temporary, error);
    if (!writePng(temporary, width, height, color)) return false;

    // MoveFileEx replaces the already-cached file in one filesystem operation,
    // which exercises the same save pattern used by image editors.
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(temporary, error);
        return false;
    }
    return true;
}

SamplerParameters samplerParameters(CCTexture2D* texture) {
    SamplerParameters result;
    if (!texture || texture->getName() == 0) return result;

    GLint previousBinding = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousBinding);
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {}
    glBindTexture(GL_TEXTURE_2D, texture->getName());
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &result.minFilter);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &result.magFilter);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &result.wrapS);
    glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, &result.wrapT);
    auto const error = glGetError();
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousBinding));
    result.valid = error == GL_NO_ERROR;
    return result;
}

// glGetTexImage writes according to the current pack state, and it can also
// write into a bound pixel-pack buffer instead of the host allocation. Keep
// the readback completely self-contained and verify the dimensions reported
// by the driver before allocating the destination buffer.
struct ReadbackState {
    GLint activeTexture = GL_TEXTURE0;
    GLint textureBinding = 0;
    GLint packAlignment = 4;
    GLint packRowLength = 0;
    GLint packSkipRows = 0;
    GLint packSkipPixels = 0;
    GLint packBuffer = 0;

    ReadbackState() {
        glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &textureBinding);
        glGetIntegerv(GL_PACK_ALIGNMENT, &packAlignment);
        glGetIntegerv(GL_PACK_ROW_LENGTH, &packRowLength);
        glGetIntegerv(GL_PACK_SKIP_ROWS, &packSkipRows);
        glGetIntegerv(GL_PACK_SKIP_PIXELS, &packSkipPixels);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    }

    ~ReadbackState() {
        glPixelStorei(GL_PACK_ALIGNMENT, packAlignment);
        glPixelStorei(GL_PACK_ROW_LENGTH, packRowLength);
        glPixelStorei(GL_PACK_SKIP_ROWS, packSkipRows);
        glPixelStorei(GL_PACK_SKIP_PIXELS, packSkipPixels);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, packBuffer);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(textureBinding));
        glActiveTexture(activeTexture);
    }
};

bool actualTextureDimensions(CCTexture2D* texture, GLint& width, GLint& height) {
    if (!texture || texture->getName() == 0 || !glGetTexImage ||
        !glGetTexLevelParameteriv) return false;

    ReadbackState restore;
    glBindTexture(GL_TEXTURE_2D, texture->getName());
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {}
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    auto const error = glGetError();
    if (error != GL_NO_ERROR || width <= 0 || height <= 0) return false;
    return width == texture->getPixelsWide() && height == texture->getPixelsHigh();
}

Color expectedTextureColor(CCTexture2D* texture, Color source) {
    // CCImage's PNG decoder stores RGBA pixels premultiplied. The production
    // uploader preserves that convention when the original texture uses it.
    if (!texture || !texture->hasPremultipliedAlpha() || source.a == 255) return source;
    auto premultiply = [alpha = source.a](std::uint8_t component) {
        return static_cast<std::uint8_t>((unsigned(component) * (unsigned(alpha) + 1)) >> 8);
    };
    return Color{premultiply(source.r), premultiply(source.g), premultiply(source.b), source.a};
}

bool textureHasColor(CCTexture2D* texture, Color expected) {
    if (!texture || texture->getName() == 0 || !glGetTexImage) {
        return false;
    }

    GLint actualWidth = 0;
    GLint actualHeight = 0;
    if (!actualTextureDimensions(texture, actualWidth, actualHeight)) return false;
    auto const width = static_cast<std::size_t>(actualWidth);
    auto const height = static_cast<std::size_t>(actualHeight);
    if (width > 4096 || height > 4096) return false;
    std::vector<std::uint8_t> pixels(width * height * 4, 0);

    ReadbackState restore;
    glBindTexture(GL_TEXTURE_2D, texture->getName());
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {}
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    auto const error = glGetError();
    if (error != GL_NO_ERROR) return false;

    for (std::size_t index = 0; index < pixels.size(); index += 4) {
        auto close = [](std::uint8_t actual, std::uint8_t wanted) {
            auto difference = static_cast<int>(actual) - static_cast<int>(wanted);
            return difference >= -1 && difference <= 1;
        };
        if (!close(pixels[index], expected.r) || !close(pixels[index + 1], expected.g) ||
            !close(pixels[index + 2], expected.b) || pixels[index + 3] != expected.a) {
            return false;
        }
    }
    return true;
}

bool textureRegionHasColor(CCTexture2D* texture, int x, int y, int width, int height,
                           Color expected) {
    if (!texture || texture->getName() == 0 || width <= 0 || height <= 0 ||
        x < 0 || y < 0 || !glGetTexImage) {
        return false;
    }

    GLint actualWidth = 0;
    GLint actualHeight = 0;
    if (!actualTextureDimensions(texture, actualWidth, actualHeight) ||
        x + width > actualWidth || y + height > actualHeight) return false;
    auto const textureWidth = static_cast<std::size_t>(actualWidth);
    auto const textureHeight = static_cast<std::size_t>(actualHeight);
    if (textureWidth > 4096 || textureHeight > 4096) return false;
    std::vector<std::uint8_t> pixels(textureWidth * textureHeight * 4, 0);

    ReadbackState restore;
    glBindTexture(GL_TEXTURE_2D, texture->getName());
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {}
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    auto const error = glGetError();
    if (error != GL_NO_ERROR) return false;

    auto close = [](std::uint8_t actual, std::uint8_t wanted) {
        auto difference = static_cast<int>(actual) - static_cast<int>(wanted);
        return difference >= -1 && difference <= 1;
    };
    for (int row = y; row < y + height; ++row) {
        for (int column = x; column < x + width; ++column) {
            auto const index = (static_cast<std::size_t>(row) * textureWidth + column) * 4;
            if (!close(pixels[index], expected.r) || !close(pixels[index + 1], expected.g) ||
                !close(pixels[index + 2], expected.b) || pixels[index + 3] != expected.a) {
                return false;
            }
        }
    }
    return true;
}

bool close(float actual, float expected) {
    auto const difference = actual - expected;
    return difference >= -0.01f && difference <= 0.01f;
}

bool rectMatchesPixels(CCRect const& rect, int x, int y, int width, int height) {
    auto const pixels = CC_RECT_POINTS_TO_PIXELS(rect);
    return close(pixels.origin.x, static_cast<float>(x)) &&
        close(pixels.origin.y, static_cast<float>(y)) &&
        close(pixels.size.width, static_cast<float>(width)) &&
        close(pixels.size.height, static_cast<float>(height));
}

// CCSpriteFrame's *InPixels getters already return the stored pixel-space
// values.  Applying the points-to-pixels macros to those getters would scale
// them a second time on a high-DPI content scale, while CCSprite::getTextureRect
// above returns points and does require the conversion.
bool rectInPixelsMatches(CCRect const& rect, int x, int y, int width, int height) {
    return close(rect.origin.x, static_cast<float>(x)) &&
        close(rect.origin.y, static_cast<float>(y)) &&
        close(rect.size.width, static_cast<float>(width)) &&
        close(rect.size.height, static_cast<float>(height));
}

bool pointInPixelsMatches(CCPoint const& point, int x, int y) {
    return close(point.x, static_cast<float>(x)) && close(point.y, static_cast<float>(y));
}

bool sizeInPixelsMatches(CCSize const& size, int width, int height) {
    return close(size.width, static_cast<float>(width)) &&
        close(size.height, static_cast<float>(height));
}

constexpr std::string_view kAtlasFrameA = "atr-runtime-atlas-frame-a";
constexpr std::string_view kAtlasFrameB = "atr-runtime-atlas-frame-b";
constexpr std::string_view kAtlasFrameC = "atr-runtime-atlas-frame-c";
constexpr std::string_view kAtlasAliasA = "atr-runtime-atlas-alias-a";
constexpr std::string_view kAtlasAliasB = "atr-runtime-atlas-alias-b";
constexpr std::string_view kAtlasAliasC = "atr-runtime-atlas-alias-c";

AtlasSpec initialAtlas() {
    return AtlasSpec{
        8, 4, Color{16, 16, 16},
        {
            AtlasFrameSpec{std::string(kAtlasFrameA), {std::string(kAtlasAliasA)},
                0, 0, 4, 4, false, 0, 0, 4, 4},
            AtlasFrameSpec{std::string(kAtlasFrameB), {std::string(kAtlasAliasB)},
                4, 0, 4, 4, false, 0, 0, 4, 4},
        },
    };
}

AtlasSpec geometryAtlas() {
    return AtlasSpec{
        8, 4, Color{16, 16, 16},
        {
            AtlasFrameSpec{std::string(kAtlasFrameA), {std::string(kAtlasAliasA)},
                0, 0, 3, 4, true, 2, -1, 9, 10},
            AtlasFrameSpec{std::string(kAtlasFrameB), {std::string(kAtlasAliasB)},
                4, 0, 4, 4, false, 0, 0, 4, 4},
        },
    };
}

AtlasSpec membershipAndResizeAtlas() {
    return AtlasSpec{
        12, 6, Color{12, 12, 12},
        {
            AtlasFrameSpec{std::string(kAtlasFrameA), {},
                0, 0, 4, 6, false, -2, 1, 10, 11},
            AtlasFrameSpec{std::string(kAtlasFrameC), {std::string(kAtlasAliasA), std::string(kAtlasAliasC)},
                5, 0, 3, 6, true, 1, 2, 8, 9},
        },
    };
}

AtlasSpec repairedAtlas() {
    return AtlasSpec{
        12, 6, Color{12, 12, 12},
        {
            AtlasFrameSpec{std::string(kAtlasFrameA), {std::string(kAtlasAliasA)},
                0, 0, 4, 6, false, 4, -3, 12, 13},
            AtlasFrameSpec{std::string(kAtlasFrameC), {std::string(kAtlasAliasC)},
                5, 0, 3, 6, false, -1, 3, 7, 8},
        },
    };
}

constexpr std::array<Color, 6> kAtlasPalette = {
    Color{220, 48, 64}, Color{48, 112, 224}, Color{48, 208, 112},
    Color{224, 176, 48}, Color{176, 64, 224}, Color{48, 208, 208},
};

constexpr std::array<Color, 6> kAtlasEditedPalette = {
    Color{32, 224, 96}, Color{224, 64, 192}, Color{64, 176, 240},
    Color{240, 112, 48}, Color{96, 64, 224}, Color{32, 208, 208},
};

constexpr std::array<Color, 6> kAtlasMigrationPalette = {
    Color{208, 48, 32}, Color{32, 144, 240}, Color{48, 224, 128},
    Color{240, 208, 48}, Color{144, 64, 224}, Color{32, 224, 208},
};

class RuntimeRunner final : public CCLayer {
public:
    enum class Step {
        Begin,
        BaselineSettle,
        BaselineMeasure,
        WaitEditOne,
        WaitEditTwo,
        WaitInvalid,
        WaitRepair,
        WaitResize,
        WaitAtomic,
        WaitAtlasPixels,
        WaitAtlasPlist,
        WaitAtlasMembership,
        WaitAtlasInvalid,
        WaitAtlasRepair,
        WaitAtlasTextureMigration,
        WaitShipOffsetTen,
        WaitShipOffsetZero,
        WaitDisabledSetting,
        WaitDisabledEdit,
        Finish,
    };

    static RuntimeRunner* create() {
        auto result = new RuntimeRunner();
        if (result->init()) {
            result->autorelease();
            return result;
        }
        delete result;
        return nullptr;
    }

    bool init() override {
        if (!CCLayer::init()) return false;
        setID("snix.auto_texture_reloader/runtime-tests");
        schedule(schedule_selector(RuntimeRunner::run));
        return true;
    }

private:
    static constexpr float kWaitAfterEdit = 2.0f;

    void abortTest(std::string_view reason) {
        g_report.check(false, reason);
        m_step = Step::Finish;
        m_elapsed = 0.f;
    }

    bool sceneAndSpriteStatePreserved() const {
        auto const runningScene = CCDirector::sharedDirector()->getRunningScene();
        return m_scene && runningScene == m_scene && m_scene->getChildrenCount() == m_sceneChildCount &&
            m_sprite && m_sprite->getParent() == this &&
            m_batch && m_batch->getParent() == this &&
            m_batchSprite && m_batchSprite->getParent() == m_batch &&
            m_atlasSprite && m_atlasSprite->getParent() == this &&
            m_atlasBatch && m_atlasBatch->getParent() == this &&
            m_atlasBatchSprite && m_atlasBatchSprite->getParent() == m_atlasBatch &&
            (!m_aliasSprite || m_aliasSprite->getParent() == this) &&
            (!m_shipSprite || m_shipSprite->getParent() == this) &&
            (!m_garage || m_garage->getParent() == this);
    }

    void verifyQualityTexture(std::string_view stage) {
        auto const prefix = std::string(stage) + " quality texture";
        g_report.check(m_qualityTexture != nullptr, prefix + " exists");
        if (!m_qualityTexture) return;
        g_report.check(m_qualityTexture == m_initialQualityTexture,
            prefix + " pointer unchanged");
        g_report.check(m_qualityTexture->getName() == m_initialQualityName,
            prefix + " GL name unchanged");
        g_report.check(textureHasColor(m_qualityTexture, m_qualityColor),
            prefix + " pixels unchanged");
    }

    void verifySceneAndBindings(std::string_view stage) {
        auto const prefix = std::string(stage) + " scene and sprite state";
        g_report.check(sceneAndSpriteStatePreserved(), prefix + " preserved");
        if (!m_texture) return;
        g_report.check(m_sprite && m_sprite->getTexture() == m_texture,
            std::string(stage) + " direct sprite still uses texture");
        g_report.check(m_batch && m_batch->getTexture() == m_texture,
            std::string(stage) + " sprite batch still uses texture");
        g_report.check(m_batchSprite && m_batchSprite->getTexture() == m_texture,
            std::string(stage) + " batched sprite still uses texture");
    }

    void verifyTexture(Color expected, int width, int height, std::string_view stage) {
        auto const prefix = std::string(stage) + " primary texture";
        g_report.check(m_texture != nullptr, prefix + " exists");
        if (!m_texture) return;
        g_report.check(m_texture == m_initialTexture, prefix + " pointer unchanged");
        g_report.check(m_texture->getName() == m_initialName, prefix + " GL name unchanged");
        g_report.check(m_texture->getPixelsWide() == width && m_texture->getPixelsHigh() == height,
            fmt::format("{} dimensions are {}x{}", prefix, width, height));
        g_report.check(textureHasColor(m_texture, expectedTextureColor(m_texture, expected)),
            prefix + " pixels match expected data");
        g_report.check(samplerParameters(m_texture) == m_sampler,
            prefix + " sampler parameters preserved");
        verifySceneAndBindings(stage);
        g_report.check(m_sprite && rectMatchesPixels(m_sprite->getTextureRect(), 0, 0, width, height),
            prefix + " direct sprite rect updated");
        g_report.check(m_batchSprite && rectMatchesPixels(m_batchSprite->getTextureRect(), 0, 0, width, height),
            prefix + " batched sprite rect updated");
        verifyQualityTexture(stage);
    }

    void verifyAtlasFrame(CCSpriteFrame* frame, AtlasFrameSpec const& expected,
                          std::string_view stage, bool identityRequired = false) {
        auto const prefix = std::string(stage) + " frame " + expected.name;
        g_report.check(frame != nullptr, prefix + " exists");
        if (!frame) return;
        if (identityRequired) {
            auto expectedPointer = expected.name == kAtlasFrameA ? m_atlasFrameA : m_atlasFrameC;
            g_report.check(frame == expectedPointer, prefix + " retained identity unchanged");
        }
        g_report.check(frame->getTexture() == m_atlasTexture, prefix + " uses atlas texture");
        g_report.check(rectInPixelsMatches(frame->getRectInPixels(), expected.x, expected.y,
            expected.width, expected.height), prefix + " rectangle updated");
        g_report.check(frame->isRotated() == expected.rotated, prefix + " rotation updated");
        g_report.check(pointInPixelsMatches(frame->getOffsetInPixels(), expected.offsetX, expected.offsetY),
            prefix + " offset updated");
        g_report.check(sizeInPixelsMatches(frame->getOriginalSizeInPixels(),
            expected.sourceWidth, expected.sourceHeight), prefix + " original size updated");
    }

    static AtlasFrameSpec const* frameSpec(AtlasSpec const& atlas, std::string_view name) {
        for (auto const& frame : atlas.frames) {
            if (frame.name == name) return &frame;
        }
        return nullptr;
    }

    static AtlasFrameSpec const* aliasTargetSpec(AtlasSpec const& atlas, std::string_view alias) {
        for (auto const& frame : atlas.frames) {
            for (auto const& frameAlias : frame.aliases) {
                if (frameAlias == alias) return &frame;
            }
        }
        return nullptr;
    }

    CCSpriteFrame* retainedFrame(std::string_view name) const {
        if (name == kAtlasFrameA) return m_atlasFrameA;
        if (name == kAtlasFrameB) return m_atlasFrameB;
        if (name == kAtlasFrameC) return m_atlasFrameC;
        return nullptr;
    }

    CCSpriteFrame* canonicalFrame(CCSpriteFrameCache* cache, std::string_view name) const {
        if (!cache || !cache->m_pSpriteFrames) return nullptr;
        return dynamic_cast<CCSpriteFrame*>(cache->m_pSpriteFrames->objectForKey(name.data()));
    }

    CCSpriteFrame* lookupFrameNoFallback(CCSpriteFrameCache* cache,
                                         std::string_view name) const {
        if (!cache) return nullptr;
        if (auto direct = canonicalFrame(cache, name)) return direct;
        if (!cache->m_pSpriteFramesAliases) return nullptr;
        auto alias = dynamic_cast<CCString*>(
            cache->m_pSpriteFramesAliases->objectForKey(name.data()));
        return alias ? canonicalFrame(cache, alias->getCString()) : nullptr;
    }

    void verifyAliasSprite(AtlasSpec const& expected, std::string_view stage) {
        auto const prefix = std::string(stage) + " alias sprite";
        auto const* expectedFrame = aliasTargetSpec(expected, kAtlasAliasA);
        auto frameCache = CCSpriteFrameCache::get();
        auto const aliasFrame = lookupFrameNoFallback(frameCache, kAtlasAliasA);
        auto const expectedIdentity = expectedFrame
            ? retainedFrame(expectedFrame->name) : nullptr;
        g_report.check(aliasFrame == expectedIdentity,
            prefix + " resolves the current alias target");
        g_report.check(m_aliasSprite != nullptr, prefix + " exists");
        if (!m_aliasSprite || !expectedFrame || !expectedIdentity) return;
        g_report.check(m_aliasSprite->getTexture() == m_atlasTexture,
            prefix + " uses the current atlas texture");
        g_report.check(rectMatchesPixels(m_aliasSprite->getTextureRect(),
            expectedFrame->x, expectedFrame->y,
            expectedFrame->width, expectedFrame->height),
            prefix + " rectangle follows the alias target");
        g_report.check(m_aliasSprite->isTextureRectRotated() == expectedFrame->rotated,
            prefix + " rotation follows the alias target");
    }

    bool createAliasSpriteAfterReload() {
        auto frameCache = CCSpriteFrameCache::get();
        auto const aliasFrame = lookupFrameNoFallback(frameCache, kAtlasAliasA);
        g_report.check(aliasFrame == m_atlasFrameA,
            "post-reload alias A resolves canonical frame A");
        if (!aliasFrame || aliasFrame != m_atlasFrameA) return false;

        m_aliasSprite = CCSprite::createWithSpriteFrameName(kAtlasAliasA.data());
        g_report.check(m_aliasSprite != nullptr,
            "create existing alias sprite after atlas reload");
        if (!m_aliasSprite) return false;
        m_aliasSprite->setID("snix.auto_texture_reloader/runtime-atlas-alias-sprite");
        m_aliasSprite->setPosition(ccp(600.f, 320.f));
        addChild(m_aliasSprite, 1);
        g_report.check(m_aliasSprite->getTexture() == m_atlasTexture,
            "alias sprite uses the initial atlas texture");
        return m_aliasSprite->getTexture() == m_atlasTexture;
    }

    void verifyAtlasState(AtlasSpec const& expected, std::string_view stage,
                          bool expectFrameB, bool expectFrameC,
                          bool checkAliases = true) {
        auto const prefix = std::string(stage) + " atlas";
        g_report.check(m_atlasTexture != nullptr, prefix + " texture exists");
        if (!m_atlasTexture) return;
        g_report.check(m_atlasTexture == m_initialAtlasTexture, prefix + " texture pointer unchanged");
        g_report.check(m_atlasTexture->getName() == m_initialAtlasName,
            prefix + " GL name unchanged");
        g_report.check(m_atlasTexture->getPixelsWide() == expected.width &&
            m_atlasTexture->getPixelsHigh() == expected.height,
            fmt::format("{} dimensions are {}x{}", prefix, expected.width, expected.height));
        g_report.check(samplerParameters(m_atlasTexture) == m_atlasSampler,
            prefix + " sampler parameters preserved");
        g_report.check(m_atlasBatch && m_atlasBatch->getTexture() == m_atlasTexture,
            prefix + " batch keeps the atlas texture");

        auto frameCache = CCSpriteFrameCache::get();
        auto canonicalA = canonicalFrame(frameCache, kAtlasFrameA);
        auto expectedCanonicalA = frameSpec(expected, kAtlasFrameA);
        g_report.check(canonicalA == (expectedCanonicalA ? m_atlasFrameA : nullptr),
            prefix + " canonical frame A membership and identity updated");
        if (expectedCanonicalA) verifyAtlasFrame(canonicalA, *expectedCanonicalA, stage, true);

        auto frameA = lookupFrameNoFallback(frameCache, kAtlasFrameA);
        // Cocos resolves a canonical frame name before consulting aliases.
        // An alias may point at another frame with a different name, but it
        // must not shadow a canonical entry that still exists.  Only use the
        // alias target for this sprite when the canonical A entry was removed.
        auto displayedA = expectedCanonicalA;
        if (!displayedA) displayedA = aliasTargetSpec(expected, kAtlasAliasA);
        g_report.check(frameA == (displayedA ? retainedFrame(displayedA->name) : nullptr),
            prefix + " frame A lookup follows canonical or alias target");
        if (displayedA) verifyAtlasFrame(frameA, *displayedA, stage, true);

        auto frameB = canonicalFrame(frameCache, kAtlasFrameB);
        g_report.check((frameB != nullptr) == expectFrameB, prefix + " frame B membership updated");
        if (!expectFrameB) {
            auto size = m_atlasFrameB->getRectInPixels().size;
            g_report.check(size.width == 0.f && size.height == 0.f && m_atlasFrameB->getTexture(),
                prefix + " removed frame B remains safe and blank for retained animations");
        }
        auto frameC = canonicalFrame(frameCache, kAtlasFrameC);
        g_report.check((frameC != nullptr) == expectFrameC, prefix + " frame C membership updated");
        if (expectFrameC) {
            if (!m_atlasFrameC) {
                m_atlasFrameC = frameC;
                if (m_atlasFrameC) m_atlasFrameC->retain();
            }
            if (auto const* expectedC = frameSpec(expected, kAtlasFrameC)) {
                verifyAtlasFrame(frameC, *expectedC, stage, true);
            }
        }

        if (checkAliases) {
            auto const aliasA = lookupFrameNoFallback(frameCache, kAtlasAliasA);
            auto const aliasB = lookupFrameNoFallback(frameCache, kAtlasAliasB);
            auto const aliasC = lookupFrameNoFallback(frameCache, kAtlasAliasC);
            auto const* expectedAliasASpec = aliasTargetSpec(expected, kAtlasAliasA);
            auto const* expectedAliasBSpec = aliasTargetSpec(expected, kAtlasAliasB);
            auto const* expectedAliasCSpec = aliasTargetSpec(expected, kAtlasAliasC);
            g_report.check(aliasA == (expectedAliasASpec ? retainedFrame(expectedAliasASpec->name) : nullptr),
                prefix + " alias A target updated");
            g_report.check(aliasB == (expectedAliasBSpec ? retainedFrame(expectedAliasBSpec->name) : nullptr),
                prefix + " alias B membership updated");
            g_report.check(aliasC == (expectedAliasCSpec ? retainedFrame(expectedAliasCSpec->name) : nullptr),
                prefix + " alias C membership updated");
        }

        if (displayedA) {
            g_report.check(m_atlasSprite && rectMatchesPixels(m_atlasSprite->getTextureRect(),
                displayedA->x, displayedA->y, displayedA->width, displayedA->height),
                prefix + " direct sprite rectangle updated");
            g_report.check(m_atlasSprite && m_atlasSprite->isTextureRectRotated() == displayedA->rotated,
                prefix + " direct sprite rotation updated");
            g_report.check(m_atlasBatchSprite && rectMatchesPixels(m_atlasBatchSprite->getTextureRect(),
                displayedA->x, displayedA->y, displayedA->width, displayedA->height),
                prefix + " batched sprite rectangle updated");
            g_report.check(m_atlasBatchSprite &&
                m_atlasBatchSprite->isTextureRectRotated() == displayedA->rotated,
                prefix + " batched sprite rotation updated");
        }
    }

    void verifyAtlasTextureMigration() {
        constexpr std::string_view stage = "atlas texture filename migration";
        auto const prefix = std::string(stage);
        auto frameCache = CCSpriteFrameCache::get();
        auto canonicalA = canonicalFrame(frameCache, kAtlasFrameA);
        auto canonicalC = canonicalFrame(frameCache, kAtlasFrameC);
        auto migratedTexture = canonicalA ? canonicalA->getTexture() : nullptr;
        g_report.check(migratedTexture != nullptr,
            prefix + " canonical frame A has a migrated texture");
        g_report.check(migratedTexture != m_initialAtlasTexture,
            prefix + " uses the second PNG texture object");
        if (!migratedTexture) return;

        // The plist migration intentionally changes the source PNG identity,
        // so subsequent frame and batch checks must use the newly selected
        // texture rather than the original in-place texture.
        m_atlasTexture = migratedTexture;
        g_report.check(canonicalA == m_atlasFrameA,
            prefix + " preserves canonical frame A identity");
        g_report.check(canonicalC == m_atlasFrameC,
            prefix + " preserves canonical frame C identity");
        g_report.check(m_atlasBatch && m_atlasBatch->getTexture() == migratedTexture,
            prefix + " migrates the atlas batch texture");
        g_report.check(m_atlasSprite && m_atlasSprite->getTexture() == migratedTexture,
            prefix + " migrates the direct atlas sprite texture");
        g_report.check(m_atlasBatchSprite && m_atlasBatchSprite->getTexture() == migratedTexture,
            prefix + " migrates the batched atlas sprite texture");
        g_report.check(textureRegionHasColor(migratedTexture, 0, 0, 4, 6,
            kAtlasMigrationPalette[0]), prefix + " migrated frame A pixels are visible");
        g_report.check(textureRegionHasColor(migratedTexture, 5, 0, 3, 6,
            kAtlasMigrationPalette[1]), prefix + " migrated frame C pixels are visible");

        if (auto const* expectedA = frameSpec(m_repairedAtlas, kAtlasFrameA)) {
            verifyAtlasFrame(canonicalA, *expectedA, stage, true);
        }
        if (auto const* expectedC = frameSpec(m_repairedAtlas, kAtlasFrameC)) {
            verifyAtlasFrame(canonicalC, *expectedC, stage, true);
        }
        verifyAliasSprite(m_repairedAtlas, stage);
        g_report.check(sceneAndSpriteStatePreserved(),
            prefix + " keeps the existing scene and sprite graph");
    }

    void verifyWeakRefRetargetRegression() {
        constexpr std::string_view stage = "WeakRef retarget regression";
        auto const oldTexture = m_texture;
        auto const newTexture = m_qualityTexture;
        g_report.check(oldTexture != nullptr, "WeakRef regression old texture exists");
        g_report.check(newTexture != nullptr, "WeakRef regression new texture exists");
        if (!oldTexture || !newTexture) return;

        // These WeakRefs deliberately share the same Geode weak-ref pool
        // controllers as the registry fields. They must remain attached to
        // their original texture while one sprite entry is repeatedly
        // retargeted through the production capture paths.
        geode::WeakRef<CCTexture2D> oldTextureRef(oldTexture);
        geode::WeakRef<CCTexture2D> newTextureRef(newTexture);

        auto oldFrame = new CCSpriteFrame();
        auto newFrame = new CCSpriteFrame();
        auto const frameRect = CCRectMake(0.f, 0.f, 2.f, 2.f);
        auto const frameSize = CCSizeMake(2.f, 2.f);
        auto const oldFrameInitialized = oldFrame->initWithTexture(
            oldTexture, frameRect, false, CCPointZero, frameSize);
        auto const newFrameInitialized = newFrame->initWithTexture(
            newTexture, frameRect, false, CCPointZero, frameSize);
        g_report.check(oldFrameInitialized && newFrameInitialized,
            "WeakRef regression creates old and new frames");
        if (!oldFrameInitialized || !newFrameInitialized) {
            oldFrame->release();
            newFrame->release();
            return;
        }

        // Allocate directly instead of using createWithTexture so the probe
        // has no autorelease retain during the expiry check below.
        auto probe = new CCSprite();
        auto const probeInitialized = probe->initWithTexture(oldTexture);
        g_report.check(probeInitialized, "WeakRef regression creates probe sprite");
        if (!probeInitialized) {
            probe->release();
            oldFrame->release();
            newFrame->release();
            return;
        }
        geode::WeakRef<CCSprite> probeRef(probe);

        auto const oldCountBeforeCycles = oldTexture->retainCount();
        auto const newCountBeforeCycles = newTexture->retainCount();
        auto checkAssociations = [&](std::string_view suffix) {
            auto oldLocked = oldTextureRef.lock();
            auto newLocked = newTextureRef.lock();
            g_report.check(oldLocked.data() == oldTexture,
                std::string(stage) + " old texture association " + std::string(suffix));
            g_report.check(newLocked.data() == newTexture,
                std::string(stage) + " new texture association " + std::string(suffix));
            g_report.check(oldTextureRef.valid() && newTextureRef.valid(),
                std::string(stage) + " texture weak references remain valid " + std::string(suffix));
        };

        for (int pass = 0; pass < 8; ++pass) {
            probe->setDisplayFrame(oldFrame);
            atr::sprite_refresh::captureTexture(probe, oldTexture, true);
            probe->setDisplayFrame(newFrame);
            atr::sprite_refresh::captureTexture(probe, newTexture, true);
            checkAssociations(fmt::format("after switch {}", pass));
        }

        // Return the entry to its initial state before measuring the stable
        // retain counts and releasing the probe.
        probe->setDisplayFrame(oldFrame);
        atr::sprite_refresh::captureTexture(probe, oldTexture, true);
        checkAssociations("after restoring old texture");
        g_report.check(oldTexture->retainCount() == oldCountBeforeCycles,
            "WeakRef regression old texture retain count is stable");
        g_report.check(newTexture->retainCount() == newCountBeforeCycles,
            "WeakRef regression new texture retain count is stable");

        // Dropping the last strong reference to the directly allocated probe
        // must allow the weak pool to forget it. The registry's maintenance
        // pass then removes the corresponding entry without affecting either
        // independent texture association.
        probe->release();
        oldFrame->release();
        newFrame->release();
        g_report.check(!probeRef.valid(),
            "WeakRef regression probe expires after strong release");
        atr::sprite_refresh::refresh();
        g_report.check(!probeRef.valid(),
            "WeakRef regression expired probe remains pruned");
        checkAssociations("after probe cleanup");
        g_report.check(oldTexture->retainCount() <= oldCountBeforeCycles,
            "WeakRef regression old texture cleanup does not leak retains");
        g_report.check(newTexture->retainCount() <= newCountBeforeCycles,
            "WeakRef regression new texture cleanup does not leak retains");
    }

    static void replaceAll(std::string& text, std::string_view from,
                           std::string_view to) {
        if (from.empty()) return;
        std::size_t position = 0;
        while ((position = text.find(from, position)) != std::string::npos) {
            text.replace(position, from.size(), to);
            position += to.size();
        }
    }

    static std::string shipOffsetVariant(std::string contents, int offsetX) {
        auto const key = contents.find("<key>spriteOffset</key>");
        if (key == std::string::npos) return {};
        auto const valueStart = contents.find("<string>", key);
        if (valueStart == std::string::npos) return {};
        auto const valueEnd = contents.find("</string>", valueStart);
        if (valueEnd == std::string::npos) return {};
        auto const contentStart = valueStart + std::string_view("<string>").size();
        contents.replace(contentStart, valueEnd - contentStart,
            fmt::format("{{{}, {}}}", offsetX, 0));
        return contents;
    }

    bool setupShipFixture() {
        auto const sourceDirectory = std::filesystem::absolute(dirs::getResourcesDir()) / "icons";
        auto const sourcePlist = sourceDirectory / "ship_01-uhd.plist";
        auto const sourcePng = sourceDirectory / "ship_01-uhd.png";
        std::ifstream input(sourcePlist, std::ios::binary);
        if (!input) {
            g_report.check(false, "real ship_01-uhd plist fixture is available");
            return false;
        }
        m_shipOriginalPlist.assign(
            std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        input.close();
        if (m_shipOriginalPlist.empty() || !std::filesystem::is_regular_file(sourcePng)) {
            g_report.check(false, "real ship_01-uhd PNG and plist fixture are available");
            return false;
        }

        m_shipDirectory = m_root / "real-ship01-fixture";
        m_shipPngPath = m_shipDirectory / "atr-real-ship01-uhd.png";
        m_shipPlistPath = m_shipDirectory / "atr-real-ship01-uhd.plist";
        m_shipFrameName = "atr-real-ship01_001.png";
        auto fixture = m_shipOriginalPlist;
        replaceAll(fixture, "icons/ship_01-uhd.png", m_shipPngPath.filename().string());
        replaceAll(fixture, "ship_01_001.png", m_shipFrameName);
        replaceAll(fixture, "ship_01_2_001.png", "atr-real-ship01_2_001.png");
        replaceAll(fixture, "ship_01_glow_001.png", "atr-real-ship01_glow_001.png");
        m_shipOffsetZeroPlist = shipOffsetVariant(fixture, 0);
        m_shipOffsetTenPlist = shipOffsetVariant(fixture, 10);
        if (m_shipOffsetZeroPlist.empty() || m_shipOffsetTenPlist.empty()) {
            g_report.check(false, "real ship_01-uhd plist offset variants are valid");
            return false;
        }

        std::error_code error;
        std::filesystem::create_directories(m_shipDirectory, error);
        if (error || !std::filesystem::copy_file(
                sourcePng, m_shipPngPath,
                std::filesystem::copy_options::overwrite_existing, error)
            || !writeText(m_shipPlistPath, m_shipOffsetZeroPlist)) {
            g_report.check(false, "copy real ship_01 fixture into isolated Resources");
            return false;
        }

        auto cache = CCTextureCache::sharedTextureCache();
        auto frameCache = CCSpriteFrameCache::sharedSpriteFrameCache();
        m_shipTexture = cache ? cache->addImage(pathString(m_shipPngPath).c_str(), true) : nullptr;
        g_report.check(m_shipTexture != nullptr, "load copied real ship_01 texture at current quality");
        if (!m_shipTexture || !frameCache) return false;

        frameCache->addSpriteFramesWithFile(pathString(m_shipPlistPath).c_str(), m_shipTexture);
        m_shipFrame = canonicalFrame(frameCache, m_shipFrameName);
        if (!m_shipFrame) {
            g_report.note("retrying copied real ship_01 plist with normalized absolute path");
            frameCache->addSpriteFramesWithFile(
                pathString(std::filesystem::absolute(m_shipPlistPath)).c_str(), m_shipTexture);
            m_shipFrame = canonicalFrame(frameCache, m_shipFrameName);
        }
        g_report.check(m_shipFrame != nullptr, "load copied real ship_01 frame");
        if (!m_shipFrame) return false;
        m_shipFrame->retain();
        m_shipSprite = CCSprite::createWithSpriteFrame(m_shipFrame);
        g_report.check(m_shipSprite != nullptr, "create persistent copied real ship_01 sprite");
        if (!m_shipSprite) return false;
        m_shipSprite->setID("snix.auto_texture_reloader/runtime-real-ship01-sprite");
        m_shipSprite->setPosition(ccp(600.f, 500.f));
        addChild(m_shipSprite, 1);
        m_shipBaselineSpriteOffset = m_shipSprite->getOffsetPosition();

        g_report.check(m_shipTexture->getPixelsWide() == 557 &&
            m_shipTexture->getPixelsHigh() == 121,
            "copied real ship_01 texture dimensions are preserved");
        return true;
    }

    bool setupNativeGarage() {
        // Keep a real Garage layer alive while the copied ship atlas is edited.
        // This exercises the same native icon construction path as the crash
        // repro without replacing the isolated runner scene.
        m_garage = GJGarageLayer::node();
        g_report.check(m_garage != nullptr, "create native GJGarageLayer fixture");
        if (!m_garage) return false;
        m_garage->setID("snix.auto_texture_reloader/runtime-native-garage");
        m_garage->setVisible(false);
        addChild(m_garage, -10);
        g_report.check(m_garage->getParent() == this,
            "native GJGarageLayer remains attached during atlas edits");
        return m_garage->getParent() == this;
    }

    void verifyShipState(int expectedOffsetX, std::string_view stage) {
        auto const prefix = std::string(stage);
        auto frameCache = CCSpriteFrameCache::sharedSpriteFrameCache();
        auto frame = canonicalFrame(frameCache, m_shipFrameName);
        g_report.check(frame == m_shipFrame, prefix + " retains frame identity");
        g_report.check(frame && frame->getTexture() == m_shipTexture,
            prefix + " frame uses copied ship texture");
        if (frame) {
            g_report.check(pointInPixelsMatches(frame->getOffsetInPixels(), expectedOffsetX, 0),
                prefix + " frame offset is updated");
            g_report.check(rectInPixelsMatches(frame->getRectInPixels(), 0, 0, 182, 113),
                prefix + " frame rectangle is unchanged");
        }
        g_report.check(m_shipSprite && m_shipSprite->getParent() == this,
            prefix + " persistent sprite remains in the scene");
        g_report.check(m_shipSprite && m_shipSprite->getTexture() == m_shipTexture,
            prefix + " persistent sprite keeps the copied texture");
        if (m_shipSprite) {
            auto const spriteOffset = m_shipSprite->getOffsetPosition();
            auto const scale = CC_CONTENT_SCALE_FACTOR();
            auto const expectedSpriteOffsetX = m_shipBaselineSpriteOffset.x +
                static_cast<float>(expectedOffsetX) / (scale > 0.f ? scale : 1.f);
            g_report.check(std::abs(spriteOffset.x - expectedSpriteOffsetX) <= 0.01f &&
                std::abs(spriteOffset.y - m_shipBaselineSpriteOffset.y) <= 0.01f,
                prefix + " persistent sprite offset follows the frame metadata");
        }
        g_report.check(sceneAndSpriteStatePreserved(),
            prefix + " unrelated scene and sprites remain intact");
    }

    void verifyStaleBatchLifetimeRegression() {
        constexpr std::string_view stage = "stale batch lifetime regression";
        auto staleFrame = new CCSpriteFrame();
        auto const frameInitialized = staleFrame->initWithTexture(
            m_texture, CCRectMake(0.f, 0.f, 2.f, 2.f), false,
            CCPointZero, CCSizeMake(2.f, 2.f));
        g_report.check(frameInitialized, "stale batch regression creates frame");
        if (!frameInitialized) {
            staleFrame->release();
            return;
        }

        auto staleSprite = new CCSprite();
        auto const spriteInitialized = staleSprite->initWithSpriteFrame(staleFrame);
        g_report.check(spriteInitialized, "stale batch regression creates display-frame sprite");
        if (!spriteInitialized) {
            staleSprite->release();
            staleFrame->release();
            return;
        }
        // Keep the sprite alive after the batch destroys its child ownership.
        auto staleBatch = new CCSpriteBatchNode();
        auto const batchInitialized = staleBatch->initWithTexture(m_texture, 1);
        g_report.check(batchInitialized, "stale batch regression creates batch node");
        if (!batchInitialized) {
            staleSprite->release();
            staleFrame->release();
            staleBatch->release();
            return;
        }
        staleBatch->addChild(staleSprite);
        addChild(staleBatch, 1);
        staleBatch->removeFromParentAndCleanup(true);
        // The direct allocation's initial retain keeps the child alive while
        // the batch's destructor releases its ownership and leaves Cocos'
        // historical weak batch pointer behind.
        staleBatch->release();
        g_report.check(staleSprite->getParent() == nullptr,
            "stale batch regression child is detached from destroyed batch");

        atr::sprite_refresh::refresh();
        atr::sprite_refresh::applyAtlas(m_texture);
        g_report.check(true, "stale batch regression applyAtlas survives destroyed batch");

        // Clearing the stale association must be safe before the sprite is
        // attached to a fresh batch. This also proves the refresh did not
        // resurrect the destroyed batch as a live rendering parent.
        staleSprite->setBatchNode(nullptr);
        g_report.check(staleSprite->getBatchNode() == nullptr,
            "stale batch regression clears destroyed batch association");
        auto replacementBatch = new CCSpriteBatchNode();
        auto replacementInitialized = replacementBatch->initWithTexture(m_texture, 1);
        g_report.check(replacementInitialized,
            "stale batch regression creates replacement batch node");
        if (replacementInitialized) {
            replacementBatch->addChild(staleSprite);
            addChild(replacementBatch, 1);
            g_report.check(staleSprite->getBatchNode() == replacementBatch &&
                staleSprite->getParent() == replacementBatch,
                "stale batch regression reattaches sprite to replacement batch");
            replacementBatch->removeChild(staleSprite, true);
            replacementBatch->removeFromParentAndCleanup(true);
        }
        replacementBatch->release();
        staleSprite->release();
        staleFrame->release();
        atr::sprite_refresh::refresh();
        g_report.check(sceneAndSpriteStatePreserved(),
            std::string(stage) + " leaves unrelated scene state intact");
    }

    void verifyBatchWithoutAtlasRegression() {
        constexpr std::string_view stage = "batch missing texture atlas regression";
        auto missingBatch = new CCSpriteBatchNode();
        auto const batchInitialized = missingBatch->initWithTexture(m_texture, 1);
        g_report.check(batchInitialized,
            "missing-atlas batch regression creates live batch node");
        if (!batchInitialized) {
            missingBatch->release();
            return;
        }

        auto missingFrame = CCSpriteFrame::createWithTexture(
            m_texture, CCRectMake(0.f, 0.f, 2.f, 2.f), false,
            CCPointZero, CCSizeMake(2.f, 2.f));
        g_report.check(missingFrame != nullptr,
            "missing-atlas batch regression creates display frame");
        auto missingSprite = new CCSprite();
        auto const spriteInitialized = missingFrame &&
            missingSprite->initWithSpriteFrame(missingFrame);
        g_report.check(spriteInitialized,
            "missing-atlas batch regression creates live child sprite");
        if (!spriteInitialized) {
            missingSprite->release();
            missingBatch->release();
            return;
        }
        missingBatch->addChild(missingSprite);
        addChild(missingBatch, 1);

        // This mirrors a partially torn-down native batch: the batch object
        // and child are still live, but its CCTextureAtlas has already gone
        // away. Keep one explicit retain while the owning field is detached
        // so restoring it for ordinary Cocos cleanup remains safe.
        auto const savedAtlas = missingBatch->m_pobTextureAtlas;
        g_report.check(savedAtlas != nullptr,
            "missing-atlas batch regression has an atlas before detachment");
        if (!savedAtlas) {
            missingBatch->removeFromParentAndCleanup(true);
            missingBatch->release();
            missingSprite->release();
            return;
        }
        savedAtlas->retain();
        missingBatch->m_pobTextureAtlas = nullptr;

        // Do not call any Cocos method that dereferences the atlas while it is
        // detached. These are the production refresh paths which must simply
        // skip the damaged batch instead of calling its virtual getTexture().
        atr::sprite_refresh::applyAtlas(m_texture);
        atr::sprite_refresh::captureTexture(missingSprite, m_texture, true);
        atr::sprite_refresh::changeTexture(m_texture);
        g_report.check(missingBatch->m_pobTextureAtlas == nullptr,
            "missing-atlas batch remains detached after refresh paths");
        g_report.check(true,
            "missing-atlas batch refresh and changeTexture survive null atlas");

        missingBatch->m_pobTextureAtlas = savedAtlas;
        savedAtlas->release();
        atr::sprite_refresh::applyAtlas(m_texture);
        missingBatch->removeChild(missingSprite, true);
        missingBatch->removeFromParentAndCleanup(true);
        missingBatch->release();
        missingSprite->release();
        atr::sprite_refresh::refresh();
        g_report.check(sceneAndSpriteStatePreserved(),
            std::string(stage) + " leaves unrelated scene state intact");
    }

    bool setup() {
        m_root = std::filesystem::absolute(dirs::getResourcesDir()) / kTestRootName;
        m_primaryPath = m_root / "primary.png";
        m_qualityPath = m_root / "primary-hd.png";
        m_atlasPath = m_root / "runtime-atlas.png";
        m_atlasSecondPath = m_root / "runtime-atlas-second.png";
        m_atlasPlistPath = m_root / "runtime-atlas.plist";

        std::error_code error;
        std::filesystem::remove_all(m_root, error);
        if (error) {
            g_report.check(false, "remove stale isolated Resources test directory");
            return false;
        }
        std::filesystem::create_directories(m_root, error);
        if (error) {
            g_report.check(false, "create isolated Resources test directory");
            return false;
        }

        m_baselineColor = Color{32, 96, 224};
        m_editOneColor = Color{224, 48, 64, 128};
        m_editTwoColor = Color{64, 208, 96};
        m_repairColor = Color{240, 176, 32};
        m_atomicColor = Color{176, 64, 224};
        m_qualityColor = Color{24, 192, 208};
        m_initialAtlas = initialAtlas();
        m_geometryAtlas = geometryAtlas();
        m_membershipAtlas = membershipAndResizeAtlas();
        m_repairedAtlas = repairedAtlas();

        if (!writePng(m_primaryPath, 4, 4, m_baselineColor) ||
            !writePng(m_qualityPath, 4, 4, m_qualityColor) ||
            !writeAtlas(m_atlasPath, m_atlasPlistPath, m_initialAtlas, kAtlasPalette)) {
            g_report.check(false, "write initial PNG resources");
            return false;
        }

        auto cache = CCTextureCache::sharedTextureCache();
        if (!cache) {
            g_report.check(false, "texture cache available");
            return false;
        }
        auto const primary = pathString(m_primaryPath);
        auto const quality = pathString(m_qualityPath);
        auto const previousDefaultFormat = CCTexture2D::defaultAlphaPixelFormat();
        // Keep the fixture RGBA8888 so the semitransparent replacement can be
        // checked byte-for-byte after applying the texture's alpha convention.
        CCTexture2D::setDefaultAlphaPixelFormat(kCCTexture2DPixelFormat_RGBA8888);
        m_texture = cache->addImage(primary.c_str(), true);
        m_qualityTexture = cache->addImage(quality.c_str(), true);
        CCTexture2D::setDefaultAlphaPixelFormat(previousDefaultFormat);
        g_report.check(m_texture != nullptr, "addImage loads primary PNG");
        g_report.check(m_qualityTexture != nullptr, "addImage loads non-current quality PNG");
        if (!m_texture || !m_qualityTexture) return false;

        m_initialTexture = m_texture;
        m_initialName = m_texture->getName();
        m_initialQualityTexture = m_qualityTexture;
        m_initialQualityName = m_qualityTexture->getName();
        g_report.check(m_initialName != 0, "primary texture has GL name");
        g_report.check(m_initialQualityName != 0, "quality texture has GL name");
        g_report.check(m_texture->getPixelFormat() == kCCTexture2DPixelFormat_RGBA8888,
            "primary fixture uses RGBA8888");
        m_sampler = samplerParameters(m_texture);
        g_report.check(m_sampler.valid, "capture primary sampler parameters");

        auto frameCache = CCSpriteFrameCache::get();
        if (!frameCache) {
            g_report.check(false, "sprite frame cache available");
            return false;
        }

        auto const atlasTexturePath = pathString(m_atlasPath);
        auto const atlasPlistName = std::string(kTestRootName) + "/runtime-atlas.plist";
        CCTexture2D::setDefaultAlphaPixelFormat(kCCTexture2DPixelFormat_RGBA8888);
        auto const loadedAtlasTexture = cache->addImage(atlasTexturePath.c_str(), true);
        g_report.check(loadedAtlasTexture != nullptr, "addImage loads atlas PNG explicitly");
        if (!loadedAtlasTexture) {
            CCTexture2D::setDefaultAlphaPixelFormat(previousDefaultFormat);
            return false;
        }

        // Exercise the native resource-relative file overload.  If the
        // isolated runner's CCContentManager cannot resolve that name, retry
        // with the same native overload and a normalized absolute path.  The
        // test must only accept direct cache entries from Cocos' parser;
        // spriteFrameByName is deliberately avoided because Geode supplies a
        // fallback texture for missing names.
        frameCache->addSpriteFramesWithFile(atlasPlistName.c_str(), loadedAtlasTexture);
        auto loadedWithFile = canonicalFrame(frameCache, kAtlasFrameA) != nullptr &&
            canonicalFrame(frameCache, kAtlasFrameB) != nullptr;
        if (!loadedWithFile) {
            g_report.note("relative addSpriteFramesWithFile did not expose direct frames; retrying normalized absolute plist path");
            frameCache->addSpriteFramesWithFile(pathString(m_atlasPlistPath).c_str(), loadedAtlasTexture);
        }
        CCTexture2D::setDefaultAlphaPixelFormat(previousDefaultFormat);
        m_atlasFrameA = canonicalFrame(frameCache, kAtlasFrameA);
        m_atlasFrameB = canonicalFrame(frameCache, kAtlasFrameB);
        g_report.check(m_atlasFrameA != nullptr, "native atlas frame A is present in direct cache");
        g_report.check(m_atlasFrameB != nullptr, "native atlas frame B is present in direct cache");
        g_report.check(m_atlasFrameA && m_atlasFrameA->getTexture() == loadedAtlasTexture,
            "atlas frame A uses explicit atlas texture");
        g_report.check(m_atlasFrameB && m_atlasFrameB->getTexture() == loadedAtlasTexture,
            "atlas frame B uses explicit atlas texture");
        if (!m_atlasFrameA || !m_atlasFrameB ||
            m_atlasFrameA->getTexture() != loadedAtlasTexture ||
            m_atlasFrameB->getTexture() != loadedAtlasTexture) {
            return false;
        }
        m_atlasFrameA->retain();
        m_atlasFrameB->retain();
        m_atlasTexture = m_atlasFrameA->getTexture();
        m_initialAtlasTexture = m_atlasTexture;
        m_initialAtlasName = m_atlasTexture ? m_atlasTexture->getName() : 0;
        g_report.check(m_atlasTexture != nullptr, "atlas texture exists");
        g_report.check(m_initialAtlasName != 0, "atlas texture has GL name");
        if (!m_atlasTexture) return false;
        GLint actualAtlasWidth = 0;
        GLint actualAtlasHeight = 0;
        auto const atlasDimensionsValid = actualTextureDimensions(
            m_atlasTexture, actualAtlasWidth, actualAtlasHeight);
        g_report.check(atlasDimensionsValid &&
            actualAtlasWidth == m_initialAtlas.width &&
            actualAtlasHeight == m_initialAtlas.height,
            "atlas GL allocation matches parsed fixture dimensions");
        if (!atlasDimensionsValid || actualAtlasWidth != m_initialAtlas.width ||
            actualAtlasHeight != m_initialAtlas.height) {
            return false;
        }
        m_atlasSampler = samplerParameters(m_atlasTexture);
        g_report.check(m_atlasSampler.valid, "capture atlas sampler parameters");

        m_sprite = CCSprite::createWithTexture(m_texture);
        m_batch = CCSpriteBatchNode::createWithTexture(m_texture, 2);
        m_batchSprite = CCSprite::createWithTexture(m_texture);
        m_atlasSprite = CCSprite::createWithSpriteFrame(m_atlasFrameA);
        m_atlasBatch = CCSpriteBatchNode::createWithTexture(m_atlasTexture, 2);
        m_atlasBatchSprite = CCSprite::createWithSpriteFrame(m_atlasFrameA);
        g_report.check(m_sprite != nullptr, "create existing direct sprite");
        g_report.check(m_batch != nullptr, "create existing sprite batch");
        g_report.check(m_batchSprite != nullptr, "create existing batched sprite");
        g_report.check(m_atlasSprite != nullptr, "create existing atlas sprite");
        g_report.check(m_atlasBatch != nullptr, "create existing atlas sprite batch");
        g_report.check(m_atlasBatchSprite != nullptr, "create existing atlas batched sprite");
        if (!m_sprite || !m_batch || !m_batchSprite || !m_atlasSprite ||
            !m_atlasBatch || !m_atlasBatchSprite) return false;

        m_sprite->setID("snix.auto_texture_reloader/runtime-direct-sprite");
        m_sprite->setPosition(ccp(120.f, 120.f));
        m_sprite->setScale(5.f);
        m_batch->setID("snix.auto_texture_reloader/runtime-sprite-batch");
        m_batch->setPosition(ccp(360.f, 120.f));
        m_batchSprite->setID("snix.auto_texture_reloader/runtime-batched-sprite");
        m_batchSprite->setPosition(ccp(0.f, 0.f));
        m_batch->addChild(m_batchSprite);
        addChild(m_sprite, 1);
        addChild(m_batch, 1);

        m_atlasSprite->setID("snix.auto_texture_reloader/runtime-atlas-sprite");
        m_atlasSprite->setPosition(ccp(120.f, 320.f));
        m_atlasBatch->setID("snix.auto_texture_reloader/runtime-atlas-sprite-batch");
        m_atlasBatch->setPosition(ccp(360.f, 320.f));
        m_atlasBatchSprite->setID("snix.auto_texture_reloader/runtime-atlas-batched-sprite");
        m_atlasBatchSprite->setPosition(ccp(0.f, 0.f));
        m_atlasBatch->addChild(m_atlasBatchSprite);
        addChild(m_atlasSprite, 1);
        addChild(m_atlasBatch, 1);

        // Native flipping rebuilds the texture rectangle internally. It must
        // not sever a sprite's atlas or full-image association.
        m_sprite->setFlipX(true);
        m_batchSprite->setFlipY(true);
        m_atlasSprite->setFlipX(true);
        m_atlasBatchSprite->setFlipY(true);

        if (!setupShipFixture() || !setupNativeGarage()) return false;

        m_scene = CCDirector::sharedDirector()->getRunningScene();
        m_sceneChildCount = m_scene ? m_scene->getChildrenCount() : 0;
        g_report.check(m_scene != nullptr, "isolated test scene exists");
        g_report.check(m_sceneChildCount == 1, "test scene contains one persistent runner");
        if (!m_scene) return false;

        verifyShipState(0, "real ship_01 baseline");
        verifyStaleBatchLifetimeRegression();
        verifyBatchWithoutAtlasRegression();

        g_report.check(textureHasColor(m_texture, m_baselineColor), "baseline primary pixels visible");
        g_report.check(textureHasColor(m_qualityTexture, m_qualityColor), "baseline quality pixels visible");
        g_report.check(textureRegionHasColor(m_atlasTexture, 0, 0, 4, 4,
            Color{220, 48, 64}), "baseline atlas frame A pixels visible");
        g_report.check(textureRegionHasColor(m_atlasTexture, 4, 0, 4, 4,
            Color{48, 112, 224}), "baseline atlas frame B pixels visible");
        // Geometry Dash's native Windows plist loader does not expose the
        // format-3 aliases in the cache until this mod has processed a change.
        // Keep the native baseline focused on canonical frames and pixels;
        // alias behavior is checked after the first live atlas reload.
        verifyAtlasState(m_initialAtlas, "baseline", true, false, false);
        verifySceneAndBindings("baseline");
        verifyWeakRefRetargetRegression();

        return true;
    }

    void finish() {
        if (g_finished) return;
        Mod::get()->setSettingValue<bool>("enabled", true);
        m_step = Step::Finish;
        std::error_code error;
        if (!m_shipPlistPath.empty() && !m_shipOriginalPlist.empty() &&
            std::filesystem::exists(m_shipPlistPath) &&
            !writeText(m_shipPlistPath, m_shipOriginalPlist)) {
            g_report.note("could not restore isolated real ship_01 plist before cleanup");
        }
        std::filesystem::remove_all(m_root, error);
        if (error) g_report.note("isolated test directory cleanup returned an error");
        if (m_atlasFrameA) m_atlasFrameA->release();
        if (m_atlasFrameB) m_atlasFrameB->release();
        if (m_atlasFrameC) m_atlasFrameC->release();
        if (m_shipFrame) m_shipFrame->release();
        writeResultsAndExit();
    }

    void run(float delta) {
        if (g_finished) return;

        (void)delta;
        auto const now = std::chrono::steady_clock::now();
        if (!m_clockInitialized) {
            m_lastTick = now;
            m_clockInitialized = true;
        }
        else if (m_step != Step::Finish) {
            auto const elapsed = std::chrono::duration<float>(now - m_lastTick).count();
            if (elapsed > 0.f) m_elapsed += elapsed;
            m_lastTick = now;
        }
        switch (m_step) {
        case Step::Begin:
            if (!setup()) {
                finish();
                return;
            }
            m_elapsed = 0.f;
            // Give the service one short interval to process the legitimate
            // inventory change caused by creating/loading the test fixtures.
            // The measured interval starts only after that initial discovery
            // has had a chance to complete.
            m_step = Step::BaselineSettle;
            break;

        case Step::BaselineSettle:
            if (m_elapsed < .75f) break;
            atr::diagnostics::resetCounters();
            m_elapsed = 0.f;
            m_step = Step::BaselineMeasure;
            break;

        case Step::BaselineMeasure:
            if (m_elapsed < 1.5f) break;
            {
                auto const& diagnostics = atr::diagnostics::counters();
                g_report.check(diagnostics.ticks > 0,
                    "idle diagnostics capture live reload ticks");
                g_report.check(diagnostics.discoveries == 0,
                    "settled idle interval does not rediscover resources");
                g_report.note(fmt::format(
                    "idle diagnostics after settled measurement: ticks={}, discoveries={}, "
                    "tick-total-ms={:.3f}, tick-max-ms={:.3f}",
                    diagnostics.ticks, diagnostics.discoveries,
                    diagnostics.tickTotalMs, diagnostics.tickMaxMs));
            }
            atr::diagnostics::resetCounters();
            // The sprite/animation can retain its frame after native cache
            // eviction. A later plist edit must recover that identity safely.
            CCSpriteFrameCache::get()->removeSpriteFrameByName(m_shipFrameName.c_str());
            g_report.check(canonicalFrame(CCSpriteFrameCache::get(), m_shipFrameName) == nullptr,
                "ship frame evicted from cache while retained by the sprite");
            if (!writeText(m_shipPlistPath, m_shipOffsetTenPlist)) {
                abortTest("write real ship_01 offset +10 replacement");
                break;
            }
            g_report.note("real ship_01 spriteOffset +10 replacement written; waiting for automatic watcher");
            m_elapsed = 0.f;
            m_step = Step::WaitShipOffsetTen;
            break;

        case Step::WaitShipOffsetTen:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyShipState(10, "real ship_01 offset +10");
            {
                auto const& diagnostics = atr::diagnostics::counters();
                g_report.check(diagnostics.imageRequests == 0,
                    "ship PLIST-only edit does not request PNG decoding");
                g_report.check(diagnostics.imageUploads == 0,
                    "ship PLIST-only edit does not upload PNG pixels");
                g_report.check(diagnostics.metadataOnlyUpdates > 0,
                    "ship PLIST-only edit uses metadata-only refresh");
            }
            atr::diagnostics::resetCounters();
            if (!writeText(m_shipPlistPath, m_shipOffsetZeroPlist)) {
                abortTest("write real ship_01 offset zero replacement");
                break;
            }
            g_report.note("real ship_01 spriteOffset zero replacement written; waiting for automatic watcher");
            m_elapsed = 0.f;
            m_step = Step::WaitShipOffsetZero;
            break;

        case Step::WaitShipOffsetZero:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyShipState(0, "real ship_01 offset zero");
            {
                auto const& diagnostics = atr::diagnostics::counters();
                g_report.check(diagnostics.imageRequests == 0,
                    "second ship PLIST-only edit does not request PNG decoding");
                g_report.check(diagnostics.imageUploads == 0,
                    "second ship PLIST-only edit does not upload PNG pixels");
                g_report.check(diagnostics.metadataOnlyUpdates > 0,
                    "second ship PLIST-only edit uses metadata-only refresh");
            }
            Mod::get()->setSettingValue<bool>("enabled", false);
            m_elapsed = 0.f;
            m_step = Step::WaitDisabledSetting;
            break;

        case Step::WaitDisabledSetting:
            if (m_elapsed < .5f) break;
            atr::diagnostics::resetCounters();
            if (!writePng(m_primaryPath, 4, 4, m_editOneColor)) {
                abortTest("write same-dimension replacement one");
                break;
            }
            g_report.note("semitransparent replacement written while live reload is disabled");
            m_elapsed = 0.f;
            m_step = Step::WaitDisabledEdit;
            break;

        case Step::WaitDisabledEdit:
            if (m_elapsed < 1.f) break;
            g_report.check(textureHasColor(m_texture, m_baselineColor),
                "disabled live reload preserves previous pixels");
            g_report.check(atr::diagnostics::counters().imageUploads == 0,
                "disabled live reload does not upload edits");
            Mod::get()->setSettingValue<bool>("enabled", true);
            atr::diagnostics::resetCounters();
            g_report.note("live reload re-enabled without another save; waiting for catch-up");
            m_elapsed = 0.f;
            m_step = Step::WaitEditOne;
            break;

        case Step::WaitEditOne:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_editOneColor, 4, 4, "replacement one");
            {
                auto const& diagnostics = atr::diagnostics::counters();
                g_report.check(diagnostics.pixelOnlyUpdates > 0,
                    "same-size PNG edit uses pixel-only update");
                g_report.check(diagnostics.atlasCommits == 0,
                    "same-size non-atlas PNG edit does not commit atlas metadata");
            }
            atr::diagnostics::resetCounters();
            if (!writePng(m_primaryPath, 4, 4, m_editTwoColor)) {
                abortTest("write repeated same-dimension replacement two");
                break;
            }
            g_report.note("repeated same-dimension replacement written; waiting for automatic watcher");
            m_elapsed = 0.f;
            m_step = Step::WaitEditTwo;
            break;

        case Step::WaitEditTwo:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_editTwoColor, 4, 4, "replacement two");
            if (!writeInvalid(m_primaryPath)) {
                abortTest("write invalid temporary resource");
                break;
            }
            g_report.note("invalid resource written; waiting for old texture to survive");
            m_elapsed = 0.f;
            m_step = Step::WaitInvalid;
            break;

        case Step::WaitInvalid:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_editTwoColor, 4, 4, "invalid resource keeps old pixels");
            if (!writePng(m_primaryPath, 4, 4, m_repairColor)) {
                abortTest("repair invalid resource");
                break;
            }
            g_report.note("valid resource repaired; waiting for automatic watcher");
            m_elapsed = 0.f;
            m_step = Step::WaitRepair;
            break;

        case Step::WaitRepair:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_repairColor, 4, 4, "repaired resource");
            if (!writePng(m_primaryPath, 8, 4, Color{80, 80, 80})) {
                abortTest("write resized resource");
                break;
            }
            g_report.note("resized resource written; waiting for in-place storage and sprite rectangles to update");
            m_elapsed = 0.f;
            m_step = Step::WaitResize;
            break;

        case Step::WaitResize:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(Color{80, 80, 80}, 8, 4, "resized resource");
            if (!writeAtomicPng(m_primaryPath, 8, 4, m_atomicColor)) {
                abortTest("atomically replace resource");
                break;
            }
            g_report.note("atomic rename replacement written; waiting for automatic watcher");
            m_elapsed = 0.f;
            m_step = Step::WaitAtomic;
            break;

        case Step::WaitAtomic:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_atomicColor, 8, 4, "atomic rename replacement");
            if (!writeAtlasImage(m_atlasPath, m_initialAtlas, kAtlasEditedPalette)) {
                abortTest("write same-dimension atlas pixel replacement");
                break;
            }
            g_report.note("same-dimension atlas pixel replacement written; waiting for existing frames");
            m_elapsed = 0.f;
            m_step = Step::WaitAtlasPixels;
            break;

        case Step::WaitAtlasPixels:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_atomicColor, 8, 4, "atlas pixel replacement primary");
            verifyAtlasState(m_initialAtlas, "same-dimension atlas pixels", true, false);
            g_report.check(textureRegionHasColor(m_atlasTexture, 0, 0, 4, 4,
                kAtlasEditedPalette[0]), "same-dimension atlas frame A pixels updated");
            g_report.check(textureRegionHasColor(m_atlasTexture, 4, 0, 4, 4,
                kAtlasEditedPalette[1]), "same-dimension atlas frame B pixels updated");
            if (createAliasSpriteAfterReload()) {
                verifyAliasSprite(m_initialAtlas, "same-dimension atlas pixels");
            }
            if (!writeText(m_atlasPlistPath, atlasPlist(m_geometryAtlas,
                m_atlasPath.filename().string()))) {
                abortTest("write atlas plist geometry replacement");
                break;
            }
            g_report.note("atlas plist geometry replacement written; waiting for retained frame metadata");
            m_elapsed = 0.f;
            m_step = Step::WaitAtlasPlist;
            break;

        case Step::WaitAtlasPlist:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_atomicColor, 8, 4, "atlas plist geometry primary");
            verifyAtlasState(m_geometryAtlas, "atlas plist geometry", true, false);
            verifyAliasSprite(m_geometryAtlas, "atlas plist geometry");
            CCSpriteFrameCache::get()->removeSpriteFrameByName(kAtlasFrameB.data());
            g_report.check(canonicalFrame(CCSpriteFrameCache::get(), kAtlasFrameB) == nullptr,
                "removed atlas frame is already evicted before the removal transaction");
            if (!writeAtlas(m_atlasPath, m_atlasPlistPath, m_membershipAtlas,
                            kAtlasEditedPalette)) {
                abortTest("write paired atlas PNG and plist resize replacement");
                break;
            }
            g_report.note("paired atlas PNG and plist resize written; waiting for membership and aliases");
            m_elapsed = 0.f;
            m_step = Step::WaitAtlasMembership;
            break;

        case Step::WaitAtlasMembership: {
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_atomicColor, 8, 4, "atlas membership primary");
            verifyAtlasState(m_membershipAtlas, "paired atlas PNG and plist resize", false, true);
            verifyAliasSprite(m_membershipAtlas, "paired atlas PNG and plist resize");
            g_report.check(textureRegionHasColor(m_atlasTexture, 0, 0, 4, 6,
                kAtlasEditedPalette[0]), "resized atlas frame A pixels updated");
            g_report.check(textureRegionHasColor(m_atlasTexture, 5, 0, 3, 6,
                kAtlasEditedPalette[1]), "added atlas frame C pixels updated");
            auto const invalidAtlasPlist = atlasPlist(
                m_membershipAtlas, m_atlasPath.filename().string());
            if (!writeText(m_atlasPlistPath,
                    invalidAtlasPlist.substr(0, invalidAtlasPlist.size() / 2))) {
                abortTest("write truncated atlas plist");
                break;
            }
            g_report.note("truncated atlas plist written; waiting for previous frame state to survive");
            m_elapsed = 0.f;
            m_step = Step::WaitAtlasInvalid;
            break;
        }

        case Step::WaitAtlasInvalid:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_atomicColor, 8, 4, "invalid atlas plist primary");
            verifyAtlasState(m_membershipAtlas, "invalid atlas plist preserves state", false, true);
            verifyAliasSprite(m_membershipAtlas, "invalid atlas plist preserves state");
            g_report.check(textureRegionHasColor(m_atlasTexture, 0, 0, 4, 6,
                kAtlasEditedPalette[0]), "invalid atlas plist preserves frame pixels");
            if (!writeText(m_atlasPlistPath, atlasPlist(m_repairedAtlas,
                m_atlasPath.filename().string()))) {
                abortTest("repair truncated atlas plist");
                break;
            }
            g_report.note("valid atlas plist repair written; waiting for frame metadata recovery");
            m_elapsed = 0.f;
            m_step = Step::WaitAtlasRepair;
            break;

        case Step::WaitAtlasRepair:
            if (m_elapsed < kWaitAfterEdit) break;
            verifyTexture(m_atomicColor, 8, 4, "repaired atlas plist primary");
            verifyAtlasState(m_repairedAtlas, "repaired atlas plist", false, true);
            verifyAliasSprite(m_repairedAtlas, "repaired atlas plist");
            g_report.check(textureRegionHasColor(m_atlasTexture, 0, 0, 4, 6,
                kAtlasEditedPalette[0]), "repaired atlas frame A pixels remain current");
            if (!writeAtlasImage(m_atlasSecondPath, m_repairedAtlas, kAtlasMigrationPalette) ||
                !writeText(m_atlasPlistPath, atlasPlist(m_repairedAtlas,
                    m_atlasSecondPath.filename().string()))) {
                abortTest("write second atlas PNG and texture filename migration");
                break;
            }
            g_report.note("second atlas PNG and texture filename migration written; waiting for canonical and batch migration");
            m_elapsed = 0.f;
            m_step = Step::WaitAtlasTextureMigration;
            break;

        case Step::WaitAtlasTextureMigration:
            if (m_elapsed < kWaitAfterEdit) break;
            // A new PNG notification, an old-image retry, and the plist can
            // arrive together. The service deliberately processes one item
            // per frame, so allow its queue to drain in an unfocused game.
            if (m_elapsed < 8.f && m_atlasFrameA->getTexture() == m_initialAtlasTexture) break;
            verifyTexture(m_atomicColor, 8, 4, "atlas texture filename migration primary");
            verifyAtlasTextureMigration();
            finish();
            break;

        case Step::Finish:
            break;
        }
    }

    Step m_step = Step::Begin;
    float m_elapsed = 0.f;
    bool m_clockInitialized = false;
    std::chrono::steady_clock::time_point m_lastTick{};
    std::filesystem::path m_root;
    std::filesystem::path m_primaryPath;
    std::filesystem::path m_qualityPath;
    std::filesystem::path m_atlasPath;
    std::filesystem::path m_atlasSecondPath;
    std::filesystem::path m_atlasPlistPath;
    std::filesystem::path m_shipDirectory;
    std::filesystem::path m_shipPngPath;
    std::filesystem::path m_shipPlistPath;

    CCScene* m_scene = nullptr;
    unsigned int m_sceneChildCount = 0;
    CCSprite* m_sprite = nullptr;
    CCSpriteBatchNode* m_batch = nullptr;
    CCSprite* m_batchSprite = nullptr;
    CCTexture2D* m_texture = nullptr;
    CCTexture2D* m_initialTexture = nullptr;
    GLuint m_initialName = 0;
    CCTexture2D* m_qualityTexture = nullptr;
    CCTexture2D* m_initialQualityTexture = nullptr;
    GLuint m_initialQualityName = 0;
    CCSprite* m_atlasSprite = nullptr;
    CCSpriteBatchNode* m_atlasBatch = nullptr;
    CCSprite* m_atlasBatchSprite = nullptr;
    CCSprite* m_aliasSprite = nullptr;
    CCTexture2D* m_atlasTexture = nullptr;
    CCTexture2D* m_initialAtlasTexture = nullptr;
    GLuint m_initialAtlasName = 0;
    CCSpriteFrame* m_atlasFrameA = nullptr;
    CCSpriteFrame* m_atlasFrameB = nullptr;
    CCSpriteFrame* m_atlasFrameC = nullptr;
    CCTexture2D* m_shipTexture = nullptr;
    CCSpriteFrame* m_shipFrame = nullptr;
    CCSprite* m_shipSprite = nullptr;
    GJGarageLayer* m_garage = nullptr;
    CCPoint m_shipBaselineSpriteOffset{};

    Color m_baselineColor{};
    Color m_editOneColor{};
    Color m_editTwoColor{};
    Color m_repairColor{};
    Color m_atomicColor{};
    Color m_qualityColor{};
    AtlasSpec m_initialAtlas;
    AtlasSpec m_geometryAtlas;
    AtlasSpec m_membershipAtlas;
    AtlasSpec m_repairedAtlas;
    SamplerParameters m_sampler;
    SamplerParameters m_atlasSampler;
    std::string m_shipOriginalPlist;
    std::string m_shipOffsetZeroPlist;
    std::string m_shipOffsetTenPlist;
    std::string m_shipFrameName;
};

void openTestScene() {
    auto const scene = CCScene::create();
    auto const runner = RuntimeRunner::create();
    if (!scene || !runner) {
        g_report.check(false, "create isolated texture runtime scene");
        writeResultsAndExit();
        return;
    }
    scene->addChild(runner);
    CCDirector::sharedDirector()->replaceScene(scene);
}

class $modify(RuntimeMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        if (!Loader::get()->getLaunchFlag("auto-texture-tests") || g_menuScheduled) return true;

        g_menuScheduled = true;
        if (!verifyIsolationBeforeMutations()) {
            g_report.check(false, "runtime test process is isolated before mutations");
            writeResultsAndExit();
            return true;
        }

        if (auto audio = FMODAudioEngine::sharedEngine()) {
            audio->setBackgroundMusicVolume(0.f);
            audio->setEffectsVolume(0.f);
        }
        scheduleOnce(schedule_selector(RuntimeMenuLayer::openTextureTests), .35f);
        return true;
    }

    void openTextureTests(float) {
        ::openTestScene();
    }
};

} // namespace

#endif
