#ifdef ATR_RUNTIME_TESTS

#include <Geode/Geode.hpp>
#include <Geode/binding/GameLevelManager.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/cocos/platform/CCImage.h>
#include <Geode/modify/MenuLayer.hpp>

#include "../src/Paths.hpp"
#include "../src/ReloadDiagnostics.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

using namespace geode::prelude;

namespace {

constexpr std::string_view kTestExecutableName = "AutoTextureReloaderTest";
constexpr auto kSettleDuration = std::chrono::seconds(3);
constexpr auto kMeasureDuration = std::chrono::seconds(5);
constexpr auto kDeferSettingWait = std::chrono::milliseconds(200);
constexpr auto kDeferActiveWait = std::chrono::seconds(1);
constexpr auto kDeferPausedWait = std::chrono::seconds(2);

struct Color {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    std::uint8_t a = 255;
};

constexpr Color kDeferOldColor{224, 32, 64, 255};
constexpr Color kDeferNewColor{32, 224, 96, 255};

bool g_started = false;
bool g_finished = false;
int g_failures = 0;
std::vector<std::string> g_results;
std::filesystem::path g_deferPath;
CCTexture2D* g_deferTexture = nullptr;
CCSprite* g_deferSprite = nullptr;
bool g_deferSettingChanged = false;

void check(bool condition, std::string const& text) {
    g_results.push_back(std::string(condition ? "PASS " : "FAIL ") + text);
    if (!condition) ++g_failures;
    log::info("[performance-tests] {}", g_results.back());
}

void note(std::string const& text) {
    g_results.push_back("NOTE " + text);
    log::info("[performance-tests] NOTE {}", text);
}

bool isolated() {
    auto game = std::filesystem::absolute(std::filesystem::path(dirs::getGameDir().native()));
    auto save = std::filesystem::path(dirs::getSaveDir().native()).filename().string();
    std::transform(save.begin(), save.end(), save.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return game.filename() == "runtime"
        && std::filesystem::absolute(std::filesystem::path(dirs::getResourcesDir().native())).parent_path() == game
        && save == "autotexturereloadertest";
}

std::filesystem::path resultPath() {
    return std::filesystem::absolute(std::filesystem::path(dirs::getGameDir().native())).parent_path()
        / "runtime-results" / "performance-tests.txt";
}

std::string pathString(std::filesystem::path const& path) {
    auto result = atr::toUtf8(path);
    std::replace(result.begin(), result.end(), '\\', '/');
    return result;
}

bool writeProbePng(std::filesystem::path const& path, Color color) {
    std::array<std::uint8_t, 4 * 4 * 4> pixels{};
    for (std::size_t index = 0; index < pixels.size(); index += 4) {
        pixels[index] = color.r;
        pixels[index + 1] = color.g;
        pixels[index + 2] = color.b;
        pixels[index + 3] = color.a;
    }

    auto image = new CCImage();
    auto const initialized = image->initWithImageData(
        pixels.data(), static_cast<int>(pixels.size()), CCImage::kFmtRawData, 4, 4, 8);
    auto const saved = initialized && image->saveToFile(pathString(path).c_str(), false);
    image->release();
    return saved;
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

void releaseDeferFixture() {
    if (g_deferSprite) {
        g_deferSprite->removeFromParentAndCleanup(true);
        g_deferSprite = nullptr;
    }
    g_deferTexture = nullptr;

    if (!g_deferPath.empty()) {
        std::error_code error;
        std::filesystem::remove(g_deferPath, error);
        g_deferPath.clear();
    }
}

void finish() {
    if (g_finished) return;
    g_finished = true;

    if (g_deferSettingChanged) {
        if (auto mod = Mod::get()) {
            mod->setSettingValue<bool>("defer-while-playing", false);
        }
        g_deferSettingChanged = false;
    }
    releaseDeferFixture();

    std::error_code error;
    std::filesystem::create_directories(resultPath().parent_path(), error);
    std::ofstream report(resultPath(), std::ios::binary | std::ios::trunc);
    if (!report) {
        log::error("[performance-tests] cannot write {}", resultPath().string());
    }
    else {
        for (auto const& line : g_results) report << line << '\n';
        report << (g_failures == 0 ? "RESULT PASS\n" : "RESULT FAIL\n");
        report.close();
    }

    // Cocos/Geode objects must be released while the engine and GL context are
    // still alive. The process runner accepts the normal GD shutdown exit code.
    if (auto director = CCDirector::sharedDirector()) director->end();
}

double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    auto const position = fraction * static_cast<double>(values.size() - 1);
    auto const lower = static_cast<std::size_t>(std::floor(position));
    auto const upper = static_cast<std::size_t>(std::ceil(position));
    if (lower == upper) return values[lower];
    auto const weight = position - static_cast<double>(lower);
    return values[lower] + (values[upper] - values[lower]) * weight;
}

class PerformanceProbe final : public CCLayer {
public:
    static PerformanceProbe* create() {
        auto result = new PerformanceProbe();
        if (result->init()) {
            result->autorelease();
            return result;
        }
        delete result;
        return nullptr;
    }

    bool init() override {
        if (!CCLayer::init()) return false;
        setID("snix.auto_texture_reloader/performance-probe");
        schedule(schedule_selector(PerformanceProbe::sample));
        return true;
    }

private:
    using Clock = std::chrono::steady_clock;

    enum class Phase {
        Settle,
        Measure,
        DeferSettingWait,
        DeferActiveWait,
        DeferPausedWait,
    };

    bool prepareDeferFixture() {
        g_deferPath = std::filesystem::absolute(std::filesystem::path(dirs::getResourcesDir().native())) /
            "atr-performance-defer.png";
        std::error_code error;
        std::filesystem::remove(g_deferPath, error);
        if (!writeProbePng(g_deferPath, kDeferOldColor)) return false;

        auto* cache = CCTextureCache::sharedTextureCache();
        if (!cache) return false;
        g_deferTexture = cache->addImage(pathString(g_deferPath).c_str(), true);
        if (!g_deferTexture || !textureHasFirstPixel(g_deferTexture, kDeferOldColor)) {
            return false;
        }

        g_deferSprite = CCSprite::createWithTexture(g_deferTexture);
        if (!g_deferSprite) return false;
        g_deferSprite->setID("snix.auto_texture_reloader/performance-defer-probe");
        g_deferSprite->setPosition(ccp(24.f, 24.f));
        addChild(g_deferSprite, 1);
        return g_deferSprite->getParent() == this;
    }

    void beginDeferRegression(Clock::time_point now) {
        auto* mod = Mod::get();
        if (!mod) {
            check(false, "mod instance available for defer-while-playing setting");
            note("BLOCKER: mod instance unavailable for defer-while-playing setting");
            finish();
            return;
        }

        mod->setSettingValue<bool>("defer-while-playing", true);
        g_deferSettingChanged = true;
        m_phase = Phase::DeferSettingWait;
        m_phaseUntil = now + kDeferSettingWait;
        note("defer-while-playing enabled; it must apply at once");
    }

    void beginDeferFileReplacement(Clock::time_point now) {
        auto* playLayer = PlayLayer::get();
        check(playLayer != nullptr, "defer regression still has a native PlayLayer");
        check(playLayer && !playLayer->m_isPaused,
            "defer regression starts while the native PlayLayer is unpaused");
        if (!playLayer || playLayer->m_isPaused) {
            note("BLOCKER: native PlayLayer was paused before the active defer edit");
            finish();
            return;
        }

        atr::diagnostics::resetCounters();
        check(writeProbePng(g_deferPath, kDeferNewColor),
            "wrote green PNG while native gameplay was active");
        m_phase = Phase::DeferActiveWait;
        m_phaseUntil = now + kDeferActiveWait;
    }

    void verifyActiveDefer(Clock::time_point now) {
        if (now < m_phaseUntil) return;

        auto* playLayer = PlayLayer::get();
        auto const& diagnostics = atr::diagnostics::counters();
        check(playLayer != nullptr, "native PlayLayer remains alive after deferred edit");
        check(playLayer && !playLayer->m_isPaused,
            "native PlayLayer remains unpaused while deferred edit is pending");
        check(diagnostics.imageUploads == 0,
            "defer-while-playing performs no PNG upload during active gameplay");
        check(textureHasFirstPixel(g_deferTexture, kDeferOldColor),
            "defer-while-playing keeps the old red pixels during active gameplay");

        if (!playLayer || playLayer->m_isPaused) {
            note("BLOCKER: native PlayLayer paused before deferred-edit verification");
            finish();
            return;
        }

        // This uses the game's native pause path. The probe is attached to the
        // CCScene root, so its scheduler continues while PlayLayer pauses.
        playLayer->pauseGame(true);
        m_phase = Phase::DeferPausedWait;
        m_phaseUntil = now + kDeferPausedWait;
        note("native PlayLayer paused; waiting for the deferred upload to commit");
    }

    void verifyPausedDefer(Clock::time_point now) {
        auto* playLayer = PlayLayer::get();
        auto const& diagnostics = atr::diagnostics::counters();
        auto const uploaded = diagnostics.imageUploads > 0;
        auto const green = textureHasFirstPixel(g_deferTexture, kDeferNewColor);
        if (playLayer && playLayer->m_isPaused && uploaded && green) {
            check(true, "deferred PNG upload commits after native gameplay pause");
            check(true, "deferred PNG upload exposes the new green pixels after pause");
            finish();
            return;
        }

        if (now < m_phaseUntil) return;
        check(playLayer && playLayer->m_isPaused,
            "native PlayLayer reports paused during deferred upload verification");
        check(uploaded, "deferred PNG upload occurs after native gameplay pause");
        check(green, "deferred PNG pixels become green after native gameplay pause");
        finish();
    }

    void sample(float) {
        if (g_finished) return;

        auto const now = Clock::now();
        if (!m_started) {
            m_started = true;
            m_settleUntil = now + kSettleDuration;
            auto const prepared = prepareDeferFixture();
            check(prepared, "created and cached the 4x4 defer fixture before settle");
            if (!prepared) {
                note("BLOCKER: could not create and cache the 4x4 defer fixture");
                finish();
                return;
            }
            return;
        }

        if (m_phase == Phase::Settle) {
            if (now < m_settleUntil) return;

            // The official level may finish loading additional cached assets
            // during scene construction. Only the stable post-settle interval
            // is used for the no-file-change assertion.
            auto* playLayer = PlayLayer::get();
            check(playLayer != nullptr, "official level entered a native PlayLayer");
            if (!playLayer) {
                note("BLOCKER: PlayLayer::get() was null after the native scene settle");
                finish();
                return;
            }

            atr::diagnostics::resetCounters();
            m_phase = Phase::Measure;
            m_measureUntil = now + kMeasureDuration;
            m_lastFrame = now;
            m_haveLastFrame = true;
            m_samples.clear();
            return;
        }

        if (m_phase == Phase::Measure) {
            if (m_haveLastFrame) {
                auto const frameMs = std::chrono::duration<double, std::milli>(
                    now - m_lastFrame).count();
                if (std::isfinite(frameMs) && frameMs >= 0.0) {
                    m_samples.push_back(frameMs);
                }
            }
            m_lastFrame = now;
            m_haveLastFrame = true;
            if (now >= m_measureUntil) finishBenchmark();
            return;
        }

        if (m_phase == Phase::DeferSettingWait) {
            if (now >= m_phaseUntil) beginDeferFileReplacement(now);
            return;
        }

        if (m_phase == Phase::DeferActiveWait) {
            verifyActiveDefer(now);
            return;
        }

        if (m_phase == Phase::DeferPausedWait) {
            verifyPausedDefer(now);
        }
    }

    void finishBenchmark() {
        auto const& diagnostics = atr::diagnostics::counters();
        auto const p50 = percentile(m_samples, .50);
        auto const p95 = percentile(m_samples, .95);
        auto const p99 = percentile(m_samples, .99);
        auto const max = m_samples.empty()
            ? 0.0 : *std::max_element(m_samples.begin(), m_samples.end());
        auto const averageTickMs = diagnostics.ticks == 0
            ? 0.0 : diagnostics.tickTotalMs / static_cast<double>(diagnostics.ticks);

        check(!m_samples.empty(), "captured native PlayLayer frame samples");
        check(diagnostics.imageRequests == 0 && diagnostics.atlasCommits == 0,
            "nothing is reloaded during settled gameplay without file changes");
        check(diagnostics.imageUploads == 0,
            "no texture uploads during settled gameplay without file changes");
        check(diagnostics.ticks > 0,
            "captured live reload service ticks during gameplay");

        note(fmt::format(
            "native gameplay frame interval ms: samples={}, p50={:.3f}, p95={:.3f}, "
            "p99={:.3f}, max={:.3f}",
            m_samples.size(), p50, p95, p99, max));
        note(fmt::format(
            "live reload tick timing ms: ticks={}, average={:.5f}, max={:.5f}, image-uploads={}",
            diagnostics.ticks, averageTickMs, diagnostics.tickMaxMs,
            diagnostics.imageUploads));
        beginDeferRegression(Clock::now());
    }

    bool m_started = false;
    Phase m_phase = Phase::Settle;
    Clock::time_point m_settleUntil{};
    Clock::time_point m_measureUntil{};
    Clock::time_point m_phaseUntil{};
    Clock::time_point m_lastFrame{};
    bool m_haveLastFrame = false;
    std::vector<double> m_samples;
};

void openPerformanceScene() {
    auto* manager = GameLevelManager::get();
    auto* level = manager ? manager->getMainLevel(1, false) : nullptr;
    check(level != nullptr, "official Stereo Madness level is available");
    if (!level) {
        note("BLOCKER: GameLevelManager::getMainLevel(1, false) returned null");
        finish();
        return;
    }

    auto* scene = PlayLayer::scene(level, false);
    check(scene != nullptr, "created native PlayLayer scene for official level 1");
    if (!scene) {
        note("BLOCKER: PlayLayer::scene could not create the official level scene");
        finish();
        return;
    }

    auto* probe = PerformanceProbe::create();
    check(probe != nullptr, "created gameplay performance probe");
    if (!probe) {
        finish();
        return;
    }
    scene->addChild(probe, 0x3fffffff);
    CCDirector::sharedDirector()->replaceScene(scene);
}

class $modify(PerformanceMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        if (!Loader::get()->getLaunchFlag("auto-texture-performance-tests") || g_started) {
            return true;
        }

        g_started = true;
        check(isolated(), "performance test uses isolated game and save directories");
        if (g_failures) {
            finish();
            return true;
        }

        if (auto audio = FMODAudioEngine::sharedEngine()) {
            audio->setBackgroundMusicVolume(0.f);
            audio->setEffectsVolume(0.f);
        }
        scheduleOnce(schedule_selector(PerformanceMenuLayer::openBenchmark), .5f);
        return true;
    }

    void openBenchmark(float) {
        ::openPerformanceScene();
    }
};

} // namespace

#endif
