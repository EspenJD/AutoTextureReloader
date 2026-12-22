#ifdef ATR_RUNTIME_TESTS

#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/cocos/platform/CCImage.h>
#include "../src/LiveReload.hpp"
#include "../src/Paths.hpp"
#include "../src/ReloadDiagnostics.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <vector>

using namespace geode::prelude;

namespace {
int g_cycles = 0;
int g_failures = 0;
bool g_started = false;
bool g_finished = false;
CCSize g_expectedResolution{};
std::vector<std::string> g_results;
Ref<CCSprite> g_probeSprite;
std::filesystem::path g_probePath;
std::chrono::steady_clock::time_point g_written;

void check(bool condition, std::string const& text) {
    g_results.push_back(std::string(condition ? "PASS " : "FAIL ") + text);
    if (!condition) ++g_failures;
    log::info("[reload-lifecycle-tests] {}", g_results.back());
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

void writeLarge(std::filesystem::path const& path, unsigned color) {
    std::vector<unsigned> pixels(1024 * 1024, 0xFF000000 | color);
    auto const image = new CCImage();
    image->initWithImageData(pixels.data(), static_cast<int>(pixels.size() * 4), CCImage::kFmtRawData, 1024, 1024, 8);
    auto name = atr::toUtf8(path);
    std::replace(name.begin(), name.end(), '\\', '/');
    image->saveToFile(name.c_str(), false);
    image->release();
}

void finish() {
    if (g_finished) return;
    g_finished = true;
    // Release test-owned Cocos objects while the engine and GL context still
    // exist, rather than leaving them to DLL static destruction at exit.
    g_probeSprite = nullptr;
    std::error_code error;
    if (!g_probePath.empty()) std::filesystem::remove(g_probePath, error);
    std::filesystem::remove(std::filesystem::path(dirs::getResourcesDir().native()) / "atr-lifecycle-large.png", error);
    auto output = std::filesystem::absolute(std::filesystem::path(dirs::getGameDir().native())).parent_path()
        / "runtime-results" / "reload-lifecycle-tests.txt";
    std::ofstream report(output);
    for (auto const& line : g_results) report << line << '\n';
    report << (g_failures ? "RESULT FAIL\n" : "RESULT PASS\n");
    report.close();
    CCDirector::sharedDirector()->end();
}

bool writeProbe(unsigned char red, unsigned char green) {
    unsigned char pixels[4 * 4 * 4];
    for (int i = 0; i < 16; ++i) {
        pixels[i * 4] = red;
        pixels[i * 4 + 1] = green;
        pixels[i * 4 + 2] = 0;
        pixels[i * 4 + 3] = 255;
    }
    CCImage image;
    if (!image.initWithImageData(pixels, sizeof(pixels), CCImage::kFmtRawData, 4, 4, 8))
        return false;
    return image.saveToFile(atr::toUtf8(g_probePath).c_str(), false);
}

class $modify(ReloadLifecycleMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        if (!Loader::get()->getLaunchFlag("auto-texture-reload-tests") || g_finished) return true;
        if (!g_started) {
            g_started = true;
            check(isolated(), "native reload test uses isolated game and save directories");
            if (g_failures) { finish(); return true; }
            FMODAudioEngine::sharedEngine()->setBackgroundMusicVolume(0.f);
        } else {
            auto const scene = CCDirector::sharedDirector()->getRunningScene();
            check(scene && scene->getChildrenCount() > 0, "returned to native menu after reload " + std::to_string(g_cycles));
            if (g_cycles > 4) check(atr::diagnostics::counters().imageRequests == 0,
                "nothing was applied while the game reloaded its textures, reload " + std::to_string(g_cycles));
            auto frame = CCEGLView::sharedOpenGLView()->getFrameSize();
            if (g_expectedResolution.width > 0) {
                check(std::abs(frame.width - g_expectedResolution.width) < 2.f
                    && std::abs(frame.height - g_expectedResolution.height) < 2.f,
                    "window resolution applied after reload " + std::to_string(g_cycles));
            }
            auto* sprite = CCSprite::createWithSpriteFrameName("GJ_arrow_01_001.png");
            check(sprite && sprite->getTexture() && sprite->getContentSize().width > 0,
                "native atlas sprite usable after reload " + std::to_string(g_cycles));
        }
        scheduleOnce(schedule_selector(ReloadLifecycleMenu::nextReload), .4f);
        return true;
    }

    void nextReload(float) {
        if (g_cycles < 4) {
            ++g_cycles;
            g_expectedResolution = g_cycles % 2 ? CCSize{800.f, 600.f} : CCSize{1024.f, 768.f};
            auto quality = g_cycles % 2 ? TextureQuality::kTextureQualityLow : TextureQuality::kTextureQualityHigh;
            // Use the native graphics-settings transition, including window
            // resizing, content-scale changes, cache teardown and menu reload.
            auto* scene = GraphicsReloadLayer::scene(quality, g_expectedResolution, false, false, false, true);
            check(scene != nullptr, "created native graphics reload " + std::to_string(g_cycles));
            if (!scene) { finish(); return; }
            CCDirector::sharedDirector()->replaceScene(scene);
        } else if (g_cycles < 6) {
            ++g_cycles;
            log::info("[reload-lifecycle-tests] starting full resource reload {}", g_cycles);
            // Keep an edit waiting which becomes possible at the same moment:
            // the old textures still exist but are about to be thrown away.
            auto const path = std::filesystem::path(dirs::getResourcesDir().native()) / "atr-lifecycle-large.png";
            writeLarge(path, 0xFF2040);
            check(CCTextureCache::sharedTextureCache()->addImage(atr::toUtf8(path).c_str(), false) != nullptr,
                "loaded a large image before reload " + std::to_string(g_cycles));
            atr::LiveReload::setEnabled(false);
            writeLarge(path, 0x40FF20);
            scheduleOnce(schedule_selector(ReloadLifecycleMenu::reloadWithEdit), .3f);
        } else {
            g_probePath = std::filesystem::path(dirs::getResourcesDir().native()) / "atr-lifecycle-probe.png";
            check(writeProbe(255, 0), "created fresh texture after native reloads");
            g_probeSprite = CCSprite::create(atr::toUtf8(g_probePath).c_str());
            check(g_probeSprite && g_probeSprite->getTexture(), "loaded fresh sprite after native reloads");
            scheduleOnce(schedule_selector(ReloadLifecycleMenu::replaceProbe), .2f);
        }
    }

    void reloadWithEdit(float) {
        atr::diagnostics::resetCounters();
        atr::LiveReload::setEnabled(true);
        GameManager::get()->reloadAll(false, false, false, false, true);
    }

    void replaceProbe(float) {
        check(writeProbe(0, 255), "replaced PNG after native reloads");
        g_written = std::chrono::steady_clock::now();
        schedule(schedule_selector(ReloadLifecycleMenu::verifyProbe));
    }

    void verifyProbe(float) {
        if (std::chrono::steady_clock::now() - g_written < std::chrono::seconds(1)) return;
        unschedule(schedule_selector(ReloadLifecycleMenu::verifyProbe));
        auto* texture = g_probeSprite ? g_probeSprite->getTexture() : nullptr;
        bool green = false;
        if (texture) {
            GLint binding = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
            glBindTexture(GL_TEXTURE_2D, texture->getName());
            GLint width = 0, height = 0;
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
            glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
            if (width == 4 && height == 4) {
                GLint packBuffer = 0, alignment = 0, rowLength = 0, skipRows = 0, skipPixels = 0;
                glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
                glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
                glGetIntegerv(GL_PACK_ROW_LENGTH, &rowLength);
                glGetIntegerv(GL_PACK_SKIP_ROWS, &skipRows);
                glGetIntegerv(GL_PACK_SKIP_PIXELS, &skipPixels);
                glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glPixelStorei(GL_PACK_ROW_LENGTH, 0);
                glPixelStorei(GL_PACK_SKIP_ROWS, 0);
                glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
                unsigned char pixels[4 * 4 * 4]{};
                glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                green = pixels[0] == 0 && pixels[1] == 255 && pixels[3] == 255;
                glPixelStorei(GL_PACK_ALIGNMENT, alignment);
                glPixelStorei(GL_PACK_ROW_LENGTH, rowLength);
                glPixelStorei(GL_PACK_SKIP_ROWS, skipRows);
                glPixelStorei(GL_PACK_SKIP_PIXELS, skipPixels);
                glBindBuffer(GL_PIXEL_PACK_BUFFER, packBuffer);
            }
            glBindTexture(GL_TEXTURE_2D, binding);
        }
        check(green, "live PNG reload still updates GPU pixels after six native reloads");
        finish();
    }
};
}
#endif
