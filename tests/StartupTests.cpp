#ifdef ATR_RUNTIME_TESTS

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <Geode/Geode.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/cocos/platform/CCImage.h>
#include <Geode/cocos/sprite_nodes/CCSpriteFrameCache.h>
#include <Geode/modify/MenuLayer.hpp>

#include "../src/NativeAtlasCatalog.hpp"
#include "../src/ReloadDiagnostics.hpp"
#include "../src/SpriteRefresh.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace geode::prelude;

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::string_view kTestExecutableName = "AutoTextureReloaderTest";
constexpr auto kSampleDuration = std::chrono::seconds(5);
constexpr auto kFunctionalDeadline = std::chrono::seconds(8);
constexpr auto kWriterDelay = std::chrono::milliseconds(2);

constexpr std::string_view kRemovedFrameName = "atr-startup-frame-removed";
constexpr std::string_view kRemainingFrameName = "atr-startup-frame-remaining";
constexpr std::string_view kFallbackFrameName = "atr-startup-fallback-frame";

struct Color {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    std::uint8_t a = 255;
};

constexpr Color kInitialColor{224, 32, 64};
constexpr Color kEditedColor{32, 224, 96};
constexpr Color kAtlasRemovedColor{224, 176, 48};
constexpr Color kAtlasRemainingColor{48, 112, 224};

struct Report {
    std::vector<std::string> lines;
    int failures = 0;

    void check(bool condition, std::string_view name) {
        auto line = std::string(condition ? "PASS " : "FAIL ") + std::string(name);
        lines.push_back(line);
        if (condition) {
            log::info("[startup-tests] {}", line);
        }
        else {
            ++failures;
            log::error("[startup-tests] {}", line);
        }
    }

    void note(std::string const& text) {
        lines.emplace_back("NOTE " + text);
        log::info("[startup-tests] NOTE {}", text);
    }
};

Report g_report;
bool g_menuStarted = false;
bool g_finished = false;
std::filesystem::path g_probePath;
std::filesystem::path g_replacementPath;
std::filesystem::path g_atlasPngPath;
std::filesystem::path g_atlasPlistPath;
std::filesystem::path g_atlasPlistReplacementPath;
std::filesystem::path g_fallbackAtlasPngPath;
std::filesystem::path g_fallbackAtlasPlistPath;
std::filesystem::path g_fallbackAtlasPlistReplacementPath;
std::thread g_writer;
std::atomic_bool g_writeStarted{false};
std::atomic_bool g_writeSucceeded{false};
CCTexture2D* g_probeTexture = nullptr;
CCSprite* g_probeSprite = nullptr;
CCTexture2D* g_initialTexture = nullptr;
GLuint g_initialTextureName = 0;
CCTexture2D* g_atlasTexture = nullptr;
CCTexture2D* g_initialAtlasTexture = nullptr;
GLuint g_initialAtlasTextureName = 0;
CCTexture2D* g_fallbackAtlasTexture = nullptr;
CCSpriteFrame* g_removedFrame = nullptr;
CCSpriteFrame* g_remainingFrame = nullptr;
CCSpriteFrame* g_fallbackFrame = nullptr;
CCSprite* g_removedSprite = nullptr;
CCSprite* g_remainingSprite = nullptr;
CCSprite* g_fallbackSprite = nullptr;
CCNode* g_spriteParent = nullptr;
CCScene* g_sceneAtFirstSample = nullptr;
std::vector<double> g_frameIntervals;
Clock::time_point g_measureStart{};
Clock::time_point g_lastSample{};
bool g_haveFirstSample = false;
bool g_measurementComplete = false;
bool g_bootstrapPendingAtFirstUpdate = false;
bool g_pixelEditReady = false;
bool g_atlasEditReady = false;
Clock::time_point g_lastFunctionalPoll{};

struct NativeTimingSnapshot {
    std::uint64_t scopeCalls = 0;
    std::uint64_t captureCalls = 0;
    double scopeTotalMs = 0;
    double scopeMaxMs = 0;
    double captureTotalMs = 0;
    double captureMaxMs = 0;
};

NativeTimingSnapshot g_nativeBeforeReset;

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string pathString(std::filesystem::path const& path) {
    auto result = utils::string::pathToString(path);
    std::replace(result.begin(), result.end(), '\\', '/');
    return result;
}

std::filesystem::path resultPath() {
    return std::filesystem::absolute(dirs::getGameDir()).parent_path() /
        "runtime-results" / "startup-tests.txt";
}

NativeTimingSnapshot nativeTimingSnapshot(atr::diagnostics::Counters const& counters) {
    return NativeTimingSnapshot{
        counters.nativeScopeCalls,
        counters.nativeCaptureCalls,
        counters.nativeScopeTotalMs,
        counters.nativeScopeMaxMs,
        counters.nativeCaptureTotalMs,
        counters.nativeCaptureMaxMs,
    };
}

NativeTimingSnapshot combinedNativeTiming(
    NativeTimingSnapshot beforeReset,
    atr::diagnostics::Counters const& afterReset
) {
    return NativeTimingSnapshot{
        beforeReset.scopeCalls + afterReset.nativeScopeCalls,
        beforeReset.captureCalls + afterReset.nativeCaptureCalls,
        beforeReset.scopeTotalMs + afterReset.nativeScopeTotalMs,
        std::max(beforeReset.scopeMaxMs, afterReset.nativeScopeMaxMs),
        beforeReset.captureTotalMs + afterReset.nativeCaptureTotalMs,
        std::max(beforeReset.captureMaxMs, afterReset.nativeCaptureMaxMs),
    };
}

bool isolatedSavePaths() {
    auto const expected = lower(std::string(kTestExecutableName));
    auto const saveName = lower(pathString(dirs::getSaveDir().filename()));
    auto const geodeSaveParent = lower(pathString(dirs::getGeodeSaveDir().parent_path().filename()));

    std::filesystem::path writablePath;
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
    return gameName == "runtime" && resourcesDirectory.parent_path() == gameDirectory &&
        std::filesystem::is_directory(resourcesDirectory);
}

bool verifyIsolationBeforeMutations() {
    auto const saveIsolated = isolatedSavePaths();
    g_report.check(saveIsolated, "startup test uses an isolated Geometry Dash save path");

    auto const gameDirectory = std::filesystem::absolute(dirs::getGameDir());
    auto const resourcesDirectory = std::filesystem::absolute(dirs::getResourcesDir());
    g_report.check(isolatedGamePaths(), "startup test uses an isolated game directory");
    g_report.check(resourcesDirectory.parent_path() == gameDirectory,
        "startup test Resources directory belongs to isolated game");
    g_report.check(std::filesystem::is_directory(resourcesDirectory),
        "startup test isolated Resources directory exists");
    if (auto fileUtils = CCFileUtils::sharedFileUtils()) {
        auto const writable = lower(pathString(fileUtils->getWritablePath().c_str()));
        g_report.check(writable.find(lower(std::string(kTestExecutableName))) != std::string::npos,
            "startup test Cocos writable path is isolated");
    }
    else {
        g_report.check(false, "startup test Cocos writable path is available");
    }
    return saveIsolated && isolatedGamePaths();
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
        width, height, 8);
    auto const saved = initialized && image->saveToFile(pathString(path).c_str(), false);
    image->release();
    return saved;
}

bool writePng(std::filesystem::path const& path, Color color) {
    return writePngPixels(path, 4, 4,
        std::vector<Color>(16, color));
}

struct AtlasFrameSpec {
    std::string name;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int offsetX = 0;
    int offsetY = 0;
    int sourceWidth = 0;
    int sourceHeight = 0;
};

struct AtlasSpec {
    int width = 0;
    int height = 0;
    std::vector<AtlasFrameSpec> frames;
};

std::string plistSize(int width, int height) {
    return fmt::format("{{{}, {}}}", width, height);
}

std::string plistPoint(int x, int y) {
    return fmt::format("{{{}, {}}}", x, y);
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
               << "<key>aliases</key><array></array>\n"
               << "<key>spriteOffset</key><string>"
               << plistPoint(frame.offsetX, frame.offsetY) << "</string>\n"
               << "<key>spriteSize</key><string>"
               << plistSize(frame.width, frame.height) << "</string>\n"
               << "<key>spriteSourceSize</key><string>"
               << plistSize(frame.sourceWidth, frame.sourceHeight) << "</string>\n"
               << "<key>textureRect</key><string>"
               << plistRect(frame) << "</string>\n"
               << "<key>textureRotated</key><false/>\n"
               << "</dict>\n";
    }

    output << "</dict>\n"
              "<key>metadata</key><dict>\n"
              "<key>format</key><integer>3</integer>\n"
              "<key>textureFileName</key><string>" << textureFileName << "</string>\n"
              "<key>realTextureFileName</key><string>" << textureFileName << "</string>\n"
              "<key>size</key><string>" << plistSize(atlas.width, atlas.height) << "</string>\n"
              "</dict></dict></plist>\n";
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

AtlasSpec initialAtlas() {
    return AtlasSpec{
        8, 4,
        {
            AtlasFrameSpec{std::string(kRemovedFrameName), 0, 0, 4, 4, 0, 0, 4, 4},
            AtlasFrameSpec{std::string(kRemainingFrameName), 4, 0, 4, 4, 0, 0, 4, 4},
        },
    };
}

AtlasSpec editedAtlas() {
    return AtlasSpec{
        8, 4,
        {
            AtlasFrameSpec{std::string(kRemainingFrameName), 4, 0, 4, 4, 3, -1, 10, 8},
        },
    };
}

AtlasSpec fallbackInitialAtlas() {
    return AtlasSpec{
        8, 4,
        {
            AtlasFrameSpec{std::string(kFallbackFrameName), 0, 0, 4, 4, 0, 0, 4, 4},
        },
    };
}

AtlasSpec fallbackEditedAtlas() {
    return AtlasSpec{
        8, 4,
        {
            AtlasFrameSpec{std::string(kFallbackFrameName), 0, 0, 4, 4, -2, 2, 9, 9},
        },
    };
}

bool writeAtlasImage(std::filesystem::path const& path, AtlasSpec const& atlas) {
    std::vector<Color> pixels(static_cast<std::size_t>(atlas.width) * atlas.height,
        Color{16, 16, 16});
    for (std::size_t index = 0; index < atlas.frames.size(); ++index) {
        auto const& frame = atlas.frames[index];
        auto const color = frame.name == kRemainingFrameName
            ? kAtlasRemainingColor : kAtlasRemovedColor;
        for (int row = frame.y; row < frame.y + frame.height; ++row) {
            for (int column = frame.x; column < frame.x + frame.width; ++column) {
                if (row >= 0 && row < atlas.height && column >= 0 && column < atlas.width) {
                    pixels[static_cast<std::size_t>(row) * atlas.width + column] = color;
                }
            }
        }
    }
    return writePngPixels(path, atlas.width, atlas.height, pixels);
}

CCSpriteFrame* canonicalFrame(CCSpriteFrameCache* cache, std::string_view name) {
    if (!cache || !cache->m_pSpriteFrames) return nullptr;
    return dynamic_cast<CCSpriteFrame*>(cache->m_pSpriteFrames->objectForKey(name.data()));
}

bool frameRectIsZero(CCSpriteFrame* frame) {
    if (!frame) return false;
    auto const rect = frame->getRectInPixels();
    return rect.size.width == 0.f && rect.size.height == 0.f &&
        frame->getOriginalSizeInPixels().width == 0.f &&
        frame->getOriginalSizeInPixels().height == 0.f;
}

// The edit thread only performs atomic filesystem replacements. It never
// enters Cocos or OpenGL, so it can safely overlap the main-thread bootstrap.
void startAtomicEdit() {
    auto const probeSource = g_replacementPath;
    auto const probeTarget = g_probePath;
    auto const plistSource = g_atlasPlistReplacementPath;
    auto const plistTarget = g_atlasPlistPath;
    auto const fallbackSource = g_fallbackAtlasPlistReplacementPath;
    auto const fallbackTarget = g_fallbackAtlasPlistPath;
    g_writer = std::thread([
        probeSource, probeTarget, plistSource, plistTarget, fallbackSource, fallbackTarget
    ] {
        std::this_thread::sleep_for(kWriterDelay);
        auto const probeMoved = MoveFileExW(
            probeSource.c_str(), probeTarget.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        ) != 0;
        auto const plistMoved = MoveFileExW(
            plistSource.c_str(), plistTarget.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        ) != 0;
        auto const fallbackMoved = MoveFileExW(
            fallbackSource.c_str(), fallbackTarget.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH
        ) != 0;
        g_writeSucceeded.store(probeMoved && plistMoved && fallbackMoved,
            std::memory_order_release);
    });
}

bool textureHasFirstPixel(CCTexture2D* texture, Color expected) {
    if (!texture || texture->getName() == 0 || texture->getPixelsWide() != 4 ||
        texture->getPixelsHigh() != 4 || !glGetTexImage) {
        return false;
    }

    for (int index = 0; index < 16 && glGetError() != GL_NO_ERROR; ++index) {}

    GLint activeTexture = GL_TEXTURE0;
    GLint previousBinding = 0;
    GLint packBuffer = 0;
    GLint packAlignment = 4;
    GLint packRowLength = 0;
    GLint packSkipRows = 0;
    GLint packSkipPixels = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousBinding);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &packAlignment);
    glGetIntegerv(GL_PACK_ROW_LENGTH, &packRowLength);
    glGetIntegerv(GL_PACK_SKIP_ROWS, &packSkipRows);
    glGetIntegerv(GL_PACK_SKIP_PIXELS, &packSkipPixels);

    glBindTexture(GL_TEXTURE_2D, texture->getName());
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    std::array<std::uint8_t, 4 * 4 * 4> pixels{};
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    auto const error = glGetError();

    glPixelStorei(GL_PACK_ALIGNMENT, packAlignment);
    glPixelStorei(GL_PACK_ROW_LENGTH, packRowLength);
    glPixelStorei(GL_PACK_SKIP_ROWS, packSkipRows);
    glPixelStorei(GL_PACK_SKIP_PIXELS, packSkipPixels);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, packBuffer);
    glBindTexture(GL_TEXTURE_2D, previousBinding);
    glActiveTexture(activeTexture);

    if (error != GL_NO_ERROR) return false;
    return pixels[0] == expected.r && pixels[1] == expected.g &&
        pixels[2] == expected.b && pixels[3] == expected.a;
}

double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    auto const position = fraction * static_cast<double>(values.size() - 1);
    auto const lowerIndex = static_cast<std::size_t>(std::floor(position));
    auto const upperIndex = static_cast<std::size_t>(std::ceil(position));
    if (lowerIndex == upperIndex) return values[lowerIndex];
    auto const weight = position - static_cast<double>(lowerIndex);
    return values[lowerIndex] +
        (values[upperIndex] - values[lowerIndex]) * weight;
}

bool atlasReloadReady() {
    auto const cache = CCSpriteFrameCache::get();
    auto const removed = canonicalFrame(cache, kRemovedFrameName);
    auto const remaining = canonicalFrame(cache, kRemainingFrameName);
    auto const fallback = canonicalFrame(cache, kFallbackFrameName);
    if (!g_atlasTexture || g_atlasTexture != g_initialAtlasTexture ||
        g_atlasTexture->getName() != g_initialAtlasTextureName ||
        removed != nullptr || remaining != g_remainingFrame ||
        fallback != g_fallbackFrame || !frameRectIsZero(g_removedFrame) ||
        !g_remainingFrame || !g_fallbackFrame ||
        g_fallbackFrame->getTexture() != g_fallbackAtlasTexture) {
        return false;
    }

    auto const remainingRect = g_remainingFrame->getRectInPixels();
    auto const remainingOffset = g_remainingFrame->getOffsetInPixels();
    auto const remainingSource = g_remainingFrame->getOriginalSizeInPixels();
    auto const fallbackRect = g_fallbackFrame->getRectInPixels();
    auto const fallbackOffset = g_fallbackFrame->getOffsetInPixels();
    auto const fallbackSource = g_fallbackFrame->getOriginalSizeInPixels();
    return remainingRect.origin.x == 4.f && remainingRect.origin.y == 0.f &&
        remainingRect.size.width == 4.f && remainingRect.size.height == 4.f &&
        remainingOffset.x == 3.f && remainingOffset.y == -1.f &&
        remainingSource.width == 10.f && remainingSource.height == 8.f &&
        fallbackRect.origin.x == 0.f && fallbackRect.origin.y == 0.f &&
        fallbackRect.size.width == 4.f && fallbackRect.size.height == 4.f &&
        fallbackOffset.x == -2.f && fallbackOffset.y == 2.f &&
        fallbackSource.width == 9.f && fallbackSource.height == 9.f &&
        g_removedSprite && g_remainingSprite && g_fallbackSprite &&
        g_removedSprite->getParent() == g_spriteParent &&
        g_remainingSprite->getParent() == g_spriteParent &&
        g_fallbackSprite->getParent() == g_spriteParent;
}

void finish() {
    if (g_finished) return;
    g_finished = true;

    if (g_writer.joinable()) g_writer.join();

    auto const& diagnostics = atr::diagnostics::counters();
    auto const nativeTiming = combinedNativeTiming(g_nativeBeforeReset, diagnostics);
    auto const maximum = g_frameIntervals.empty()
        ? 0.0 : *std::max_element(g_frameIntervals.begin(), g_frameIntervals.end());
    auto const average = g_frameIntervals.empty()
        ? 0.0
        : std::accumulate(g_frameIntervals.begin(), g_frameIntervals.end(), 0.0) /
            static_cast<double>(g_frameIntervals.size());

    g_report.check(g_haveFirstSample, "captured the first main-menu update");
    g_report.check(g_measurementComplete,
        "completed the five-second startup measurement window");
    g_report.check(g_frameIntervals.size() >= 2,
        "captured startup frame intervals during the five-second window");
    g_report.check(diagnostics.ticks > 0,
        "live reload service remained scheduled during startup");
    g_report.check(diagnostics.tickMaxMs < 40.0,
        "startup service tick maximum stays below the 40 ms regression bound");
    g_report.check(diagnostics.discoveries > 0,
        "startup bootstrap performed resource discovery");
    g_report.check(diagnostics.inventoryFramesRegistered > 0,
        "startup bootstrap enrolled cached atlas frames");
    g_report.check(diagnostics.inventoryPassesCompleted > 0 && !diagnostics.inventoryBusy,
        "startup inventory enrollment eventually completed");
    g_report.check(g_bootstrapPendingAtFirstUpdate,
        "first startup update observed before inventory enrollment completed");
    g_report.check(g_writeSucceeded.load(std::memory_order_acquire),
        "atomic PNG and PLIST edits completed during startup bootstrap");
    g_report.check(diagnostics.imageUploads > 0,
        "startup edit eventually produced a texture upload");
    g_report.check(diagnostics.atlasCommits > 0,
        "startup PLIST edit eventually committed atlas metadata");
    g_report.check(nativeTiming.scopeCalls > 0,
        "native atlas path/version timing recorded at least one call");
    g_report.check(nativeTiming.captureCalls > 0,
        "native atlas membership timing recorded at least one call");
    g_report.check(nativeTiming.scopeMaxMs < 40.0,
        "native atlas path/version timing stays below the 40 ms regression bound");
    g_report.check(nativeTiming.captureMaxMs < 40.0,
        "native atlas membership timing stays below the 40 ms regression bound");
    g_report.check(g_probeTexture == g_initialTexture,
        "startup edit preserved the original texture object");
    g_report.check(g_probeTexture && g_probeTexture->getName() == g_initialTextureName,
        "startup edit preserved the original OpenGL texture name");
    g_report.check(textureHasFirstPixel(g_probeTexture, kEditedColor),
        "startup edit reached the GPU texture pixels");
    g_report.check(atlasReloadReady(),
        "startup PLIST edit removed one retained frame and updated the other offset");
    auto const fallbackCanonical = canonicalFrame(
        CCSpriteFrameCache::get(), kFallbackFrameName);
    auto const fallbackOffset = g_fallbackFrame
        ? g_fallbackFrame->getOffsetInPixels() : CCPoint{};
    g_report.check(fallbackCanonical == g_fallbackFrame,
        "worker fallback atlas preserved canonical frame identity");
    g_report.check(g_fallbackFrame && fallbackOffset.x == -2.f && fallbackOffset.y == 2.f,
        "worker fallback atlas applied the changed offset");

    auto const sceneUnchanged = g_sceneAtFirstSample &&
        CCDirector::sharedDirector()->getRunningScene() == g_sceneAtFirstSample;
    g_report.check(sceneUnchanged, "startup edit completed without replacing the menu scene");
    g_report.check(g_probeSprite && g_probeSprite->getParent() == g_spriteParent,
        "startup edit preserved the probe sprite parent");

    g_report.note(fmt::format(
        "startup frame intervals ms: samples={}, average={:.3f}, p50={:.3f}, "
        "p95={:.3f}, p99={:.3f}, max={:.3f}",
        g_frameIntervals.size(), average, percentile(g_frameIntervals, .50),
        percentile(g_frameIntervals, .95), percentile(g_frameIntervals, .99), maximum));
    g_report.note(fmt::format(
        "startup reload diagnostics: ticks={}, tick-total-ms={:.3f}, tick-max-ms={:.3f}, "
        "discoveries={}, image-uploads={}, atlas-commits={}, inventory-frames={}, "
        "inventory-passes={}, inventory-busy={}",
        diagnostics.ticks, diagnostics.tickTotalMs, diagnostics.tickMaxMs,
        diagnostics.discoveries, diagnostics.imageUploads, diagnostics.atlasCommits,
        diagnostics.inventoryFramesRegistered, diagnostics.inventoryPassesCompleted,
        diagnostics.inventoryBusy));
    g_report.note(fmt::format(
        "native synchronous diagnostics: scope-count={}, scope-total-ms={:.3f}, "
        "scope-max-ms={:.3f}, capture-count={}, capture-total-ms={:.3f}, "
        "capture-max-ms={:.3f}, pre-reset-scope-count={}, post-reset-scope-count={}, "
        "pre-reset-capture-count={}, post-reset-capture-count={}",
        nativeTiming.scopeCalls, nativeTiming.scopeTotalMs, nativeTiming.scopeMaxMs,
        nativeTiming.captureCalls, nativeTiming.captureTotalMs, nativeTiming.captureMaxMs,
        g_nativeBeforeReset.scopeCalls, diagnostics.nativeScopeCalls,
        g_nativeBeforeReset.captureCalls, diagnostics.nativeCaptureCalls));

    if (g_probeSprite) {
        g_probeSprite->removeFromParentAndCleanup(true);
        g_probeSprite = nullptr;
    }
    if (g_removedSprite) {
        g_removedSprite->removeFromParentAndCleanup(true);
        g_removedSprite = nullptr;
    }
    if (g_remainingSprite) {
        g_remainingSprite->removeFromParentAndCleanup(true);
        g_remainingSprite = nullptr;
    }
    if (g_fallbackSprite) {
        g_fallbackSprite->removeFromParentAndCleanup(true);
        g_fallbackSprite = nullptr;
    }
    atr::sprite_refresh::refresh();

    if (g_removedFrame) {
        g_removedFrame->release();
        g_removedFrame = nullptr;
    }
    if (g_remainingFrame) {
        g_remainingFrame->release();
        g_remainingFrame = nullptr;
    }
    if (g_fallbackFrame) {
        g_fallbackFrame->release();
        g_fallbackFrame = nullptr;
    }

    std::error_code error;
    if (!g_probePath.empty()) std::filesystem::remove(g_probePath, error);
    if (!g_replacementPath.empty()) std::filesystem::remove(g_replacementPath, error);
    if (!g_atlasPngPath.empty()) std::filesystem::remove(g_atlasPngPath, error);
    if (!g_atlasPlistPath.empty()) std::filesystem::remove(g_atlasPlistPath, error);
    if (!g_atlasPlistReplacementPath.empty()) {
        std::filesystem::remove(g_atlasPlistReplacementPath, error);
    }
    if (!g_fallbackAtlasPngPath.empty()) {
        std::filesystem::remove(g_fallbackAtlasPngPath, error);
    }
    if (!g_fallbackAtlasPlistPath.empty()) {
        std::filesystem::remove(g_fallbackAtlasPlistPath, error);
    }
    if (!g_fallbackAtlasPlistReplacementPath.empty()) {
        std::filesystem::remove(g_fallbackAtlasPlistReplacementPath, error);
    }

    std::filesystem::create_directories(resultPath().parent_path(), error);
    std::ofstream output(resultPath(), std::ios::binary | std::ios::trunc);
    if (!output) {
        log::error("[startup-tests] cannot write {}", pathString(resultPath()));
    }
    else {
        for (auto const& line : g_report.lines) output << line << '\n';
        output << (g_report.failures == 0 ? "RESULT PASS\n" : "RESULT FAIL\n");
        output.close();
    }

    if (auto director = CCDirector::sharedDirector()) director->end();
}

class StartupProbe final : public CCLayer {
public:
    static StartupProbe* create() {
        auto result = new StartupProbe();
        if (result->init()) {
            result->autorelease();
            return result;
        }
        delete result;
        return nullptr;
    }

    bool init() override {
        if (!CCLayer::init()) return false;
        setID("snix.auto_texture_reloader/startup-probe");
        // Run before zero-priority scheduler timers. The live reload service
        // uses a zero-interval selector, so the first update starts the edit
        // while its first bootstrap tick is still pending.
        scheduleUpdateWithPriority(-1000);
        return true;
    }

    void update(float) override {
        if (g_finished) return;

        auto const now = Clock::now();
        if (!g_haveFirstSample) {
            g_haveFirstSample = true;
            g_measureStart = now;
            g_lastSample = now;
            g_sceneAtFirstSample = CCDirector::sharedDirector()->getRunningScene();
            auto const& diagnostics = atr::diagnostics::counters();
            g_bootstrapPendingAtFirstUpdate = diagnostics.inventoryBusy ||
                diagnostics.inventoryPassesCompleted == 0;
            g_report.note(fmt::format(
                "first startup update inventory: registered={}, passes={}, busy={}",
                diagnostics.inventoryFramesRegistered,
                diagnostics.inventoryPassesCompleted, diagnostics.inventoryBusy));
            if (!g_writeStarted.exchange(true, std::memory_order_acq_rel)) {
                startAtomicEdit();
            }
            return;
        }

        auto const elapsed = now - g_measureStart;
        if (!g_measurementComplete) {
            g_frameIntervals.push_back(std::chrono::duration<double, std::milli>(
                now - g_lastSample).count());
            if (elapsed >= kSampleDuration) {
                g_measurementComplete = true;
            }
        }
        g_lastSample = now;

        // GPU readback is intentionally sampled at a low rate so the harness
        // does not add a per-frame stall to the five-second startup trace.
        if (g_lastFunctionalPoll.time_since_epoch().count() == 0 ||
            now - g_lastFunctionalPoll >= std::chrono::milliseconds(100)) {
            g_lastFunctionalPoll = now;
            g_pixelEditReady = textureHasFirstPixel(g_probeTexture, kEditedColor);
            g_atlasEditReady = atlasReloadReady();
        }

        // Menu animation can load another sheet at the end of the timing
        // window. Let that bounded registration finish before checking the
        // final ownership state, within the same functional deadline.
        auto const& diagnostics = atr::diagnostics::counters();
        if (g_measurementComplete && g_pixelEditReady && g_atlasEditReady
            && diagnostics.inventoryPassesCompleted > 0 && !diagnostics.inventoryBusy) {
            finish();
        }
        else if (elapsed >= kFunctionalDeadline) {
            finish();
        }
    }
};

} // namespace

class $modify(StartupMenuLayer, MenuLayer) {
    static void onModify(auto& self) {
        // This post-hook must run before AutoTextureMenu::init starts the
        // service. The fixture is therefore in the cache before the first
        // bootstrap tick, and the probe's first update can edit it while the
        // bootstrap is active.
        if (!self.setHookPriorityBeforePost("MenuLayer::init", "snix.auto_texture_reloader")) {
            log::error("[startup-tests] failed to run before AutoTextureMenu::init");
        }
    }

    bool init() {
        if (!MenuLayer::init()) return false;
        if (!Loader::get()->getLaunchFlag("auto-texture-startup-tests") || g_menuStarted) {
            return true;
        }
        g_menuStarted = true;

        if (!verifyIsolationBeforeMutations()) {
            g_report.check(false, "startup test process is isolated before mutations");
            finish();
            return true;
        }

        g_probePath = std::filesystem::absolute(dirs::getResourcesDir()) /
            "atr-startup-probe.png";
        g_replacementPath = g_probePath;
        g_replacementPath += ".atr-startup.png";
        g_atlasPngPath = std::filesystem::absolute(dirs::getResourcesDir()) /
            "atr-startup-atlas.png";
        g_atlasPlistPath = std::filesystem::absolute(dirs::getResourcesDir()) /
            "atr-startup-atlas.plist";
        g_atlasPlistReplacementPath = g_atlasPlistPath;
        g_atlasPlistReplacementPath += ".atr-startup.plist";
        g_fallbackAtlasPngPath = std::filesystem::absolute(dirs::getResourcesDir()) /
            "atr-startup-fallback-atlas.png";
        g_fallbackAtlasPlistPath = std::filesystem::absolute(dirs::getResourcesDir()) /
            "atr-startup-fallback-atlas.plist";
        g_fallbackAtlasPlistReplacementPath = g_fallbackAtlasPlistPath;
        g_fallbackAtlasPlistReplacementPath += ".atr-startup.plist";

        std::error_code error;
        std::filesystem::remove(g_probePath, error);
        std::filesystem::remove(g_replacementPath, error);
        std::filesystem::remove(g_atlasPngPath, error);
        std::filesystem::remove(g_atlasPlistPath, error);
        std::filesystem::remove(g_atlasPlistReplacementPath, error);
        std::filesystem::remove(g_fallbackAtlasPngPath, error);
        std::filesystem::remove(g_fallbackAtlasPlistPath, error);
        std::filesystem::remove(g_fallbackAtlasPlistReplacementPath, error);
        g_report.check(writePng(g_probePath, kInitialColor),
            "created the early 4x4 startup fixture");
        g_report.check(writePng(g_replacementPath, kEditedColor),
            "prepared the startup replacement PNG");
        auto const initialAtlasSpec = initialAtlas();
        auto const editedAtlasSpec = editedAtlas();
        auto const fallbackInitialAtlasSpec = fallbackInitialAtlas();
        auto const fallbackEditedAtlasSpec = fallbackEditedAtlas();
        g_report.check(writeAtlasImage(g_atlasPngPath, initialAtlasSpec),
            "created the early native atlas PNG fixture");
        g_report.check(writeAtlasImage(g_fallbackAtlasPngPath, fallbackInitialAtlasSpec),
            "created the dedicated fallback atlas PNG fixture");
        g_report.check(writeText(g_atlasPlistPath,
            atlasPlist(initialAtlasSpec, g_atlasPngPath.filename().string())),
            "created the early native atlas PLIST fixture");
        g_report.check(writeText(g_atlasPlistReplacementPath,
            atlasPlist(editedAtlasSpec, g_atlasPngPath.filename().string())),
            "prepared the startup atlas membership and offset edit");
        g_report.check(writeText(g_fallbackAtlasPlistPath,
            atlasPlist(fallbackInitialAtlasSpec, g_fallbackAtlasPngPath.filename().string())),
            "created the fallback atlas PLIST fixture");
        g_report.check(writeText(g_fallbackAtlasPlistReplacementPath,
            atlasPlist(fallbackEditedAtlasSpec, g_fallbackAtlasPngPath.filename().string())),
            "prepared the fallback atlas offset edit");
        if (g_report.failures != 0) {
            finish();
            return true;
        }

        auto* cache = CCTextureCache::sharedTextureCache();
        g_probeTexture = cache ? cache->addImage(pathString(g_probePath).c_str(), true) : nullptr;
        g_report.check(g_probeTexture != nullptr, "loaded the early fixture into the texture cache");
        g_report.check(textureHasFirstPixel(g_probeTexture, kInitialColor),
            "early fixture initially has the red GPU pixels");
        if (!g_probeTexture) {
            finish();
            return true;
        }
        g_initialTexture = g_probeTexture;
        g_initialTextureName = g_probeTexture->getName();

        // Load the fixture through Cocos' native PLIST path before the first
        // service scheduler tick. The first probe update then edits the file
        // while staged inventory enrollment is still pending.
        g_atlasTexture = cache->addImage(pathString(g_atlasPngPath).c_str(), true);
        g_report.check(g_atlasTexture != nullptr,
            "loaded the early native atlas texture");
        auto const atlasPlistName = std::string("atr-startup-atlas.plist");
        auto* frameCache = CCSpriteFrameCache::get();
        if (frameCache && g_atlasTexture) {
            frameCache->addSpriteFramesWithFile(atlasPlistName.c_str(), g_atlasTexture);
            if (!canonicalFrame(frameCache, kRemovedFrameName) ||
                !canonicalFrame(frameCache, kRemainingFrameName)) {
                g_report.note("relative native atlas load did not expose both direct frames; retrying absolute path");
                frameCache->addSpriteFramesWithFile(pathString(g_atlasPlistPath).c_str(), g_atlasTexture);
            }
        }
        g_removedFrame = canonicalFrame(frameCache, kRemovedFrameName);
        g_remainingFrame = canonicalFrame(frameCache, kRemainingFrameName);
        g_report.check(g_removedFrame != nullptr,
            "native atlas loaded the frame that will be removed");
        g_report.check(g_remainingFrame != nullptr,
            "native atlas loaded the frame that will receive an offset edit");
        if (g_removedFrame) g_removedFrame->retain();
        if (g_remainingFrame) g_remainingFrame->retain();

        auto const fallbackPlistName = std::string("atr-startup-fallback-atlas.plist");
        if (frameCache && g_atlasTexture) {
            // Use Cocos' normal single-file overload here so the engine adds
            // this PLIST to m_pLoadedFileNames. The explicit-texture overload
            // can install the frames without making the fallback candidate
            // discoverable during the first inventory pass.
            frameCache->addSpriteFramesWithFile(fallbackPlistName.c_str());
            if (!canonicalFrame(frameCache, kFallbackFrameName)) {
                g_report.note("relative fallback atlas load did not expose the direct frame; retrying absolute single-file load");
                frameCache->addSpriteFramesWithFile(pathString(g_fallbackAtlasPlistPath).c_str());
            }
        }
        g_fallbackFrame = canonicalFrame(frameCache, kFallbackFrameName);
        g_report.check(g_fallbackFrame != nullptr,
            "native fallback atlas loaded its canonical frame");
        g_fallbackAtlasTexture = g_fallbackFrame ? g_fallbackFrame->getTexture() : nullptr;
        g_report.check(g_fallbackAtlasTexture != nullptr,
            "native fallback atlas selected a texture");
        if (g_fallbackFrame) g_fallbackFrame->retain();
        g_report.check(atr::findNativeAtlas(g_atlasPlistPath) != nullptr,
            "native catalog captured the primary atlas snapshot");
        g_report.check(atr::findNativeAtlas(g_fallbackAtlasPlistPath) != nullptr,
            "native catalog captured the fallback atlas snapshot");
        // Force the next inventory pass to use the worker parser while the
        // native frame remains in the cache. This reproduces a fallback-only
        // startup candidate without changing production behavior.
        atr::forgetNativeAtlas(g_fallbackAtlasPlistPath);
        g_initialAtlasTexture = g_atlasTexture;
        g_initialAtlasTextureName = g_atlasTexture ? g_atlasTexture->getName() : 0;

        g_probeSprite = CCSprite::createWithTexture(g_probeTexture);
        g_report.check(g_probeSprite != nullptr, "created the startup probe sprite");
        if (g_probeSprite) {
            g_probeSprite->setID("snix.auto_texture_reloader/startup-probe-sprite");
            g_probeSprite->setPosition(ccp(24.f, 24.f));
            addChild(g_probeSprite, 0x3fffffff);
            g_spriteParent = g_probeSprite->getParent();
        }

        g_removedSprite = g_removedFrame ? CCSprite::createWithSpriteFrame(g_removedFrame) : nullptr;
        g_remainingSprite = g_remainingFrame ? CCSprite::createWithSpriteFrame(g_remainingFrame) : nullptr;
        g_report.check(g_removedSprite != nullptr,
            "created a sprite retaining the atlas frame that will be removed");
        g_report.check(g_remainingSprite != nullptr,
            "created a sprite retaining the atlas frame that will be edited");
        if (g_removedSprite) {
            g_removedSprite->setID("snix.auto_texture_reloader/startup-removed-frame");
            g_removedSprite->setPosition(ccp(64.f, 24.f));
            addChild(g_removedSprite, 0x3fffffff);
            if (!g_spriteParent) g_spriteParent = g_removedSprite->getParent();
        }
        if (g_remainingSprite) {
            g_remainingSprite->setID("snix.auto_texture_reloader/startup-remaining-frame");
            g_remainingSprite->setPosition(ccp(96.f, 24.f));
            addChild(g_remainingSprite, 0x3fffffff);
            if (!g_spriteParent) g_spriteParent = g_remainingSprite->getParent();
        }
        g_fallbackSprite = g_fallbackFrame
            ? CCSprite::createWithSpriteFrame(g_fallbackFrame) : nullptr;
        g_report.check(g_fallbackSprite != nullptr,
            "created a sprite retaining the fallback atlas frame");
        if (g_fallbackSprite) {
            g_fallbackSprite->setID("snix.auto_texture_reloader/startup-fallback-frame");
            g_fallbackSprite->setPosition(ccp(128.f, 24.f));
            addChild(g_fallbackSprite, 0x3fffffff);
            if (!g_spriteParent) g_spriteParent = g_fallbackSprite->getParent();
        }

        g_nativeBeforeReset = nativeTimingSnapshot(atr::diagnostics::counters());

        // Exclude fixture setup and menu construction from the service
        // counters. The next scheduler turn is the bootstrap measurement.
        atr::diagnostics::resetCounters();

        auto* probe = StartupProbe::create();
        g_report.check(probe != nullptr, "created the immediate startup frame probe");
        if (!probe) {
            finish();
            return true;
        }
        addChild(probe, 0x3fffffff);
        if (auto audio = FMODAudioEngine::sharedEngine()) {
            audio->setBackgroundMusicVolume(0.f);
            audio->setEffectsVolume(0.f);
        }
        return true;
    }
};

#endif
