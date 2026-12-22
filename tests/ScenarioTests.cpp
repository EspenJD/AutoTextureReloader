#ifdef ATR_RUNTIME_TESTS

// Situations which occur while somebody edits textures, run in the real game.
// Every frame of every test sheet has its own color, so a sprite is correct
// when the pixels inside its texture rectangle have the color of its frame.

#include <Windows.h>

#include <Geode/Geode.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/cocos/platform/CCImage.h>
#include <Geode/modify/MenuLayer.hpp>

#include "../src/AtlasDocument.hpp"
#include "../src/FileRead.hpp"
#include "../src/FrameTable.hpp"
#include "../src/Paths.hpp"
#include "../src/ReloadDiagnostics.hpp"
#include "../src/SpriteTracker.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace geode::prelude;

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

bool g_started = false, g_finished = false;
int g_failures = 0;

fs::path gameDirectory() { return fs::absolute(atr::gameDirectory()); }

void line(std::string const& text) {
    static std::ofstream report = [] {
        auto const output = gameDirectory().parent_path() / "runtime-results";
        std::error_code error;
        fs::create_directories(output, error);
        return std::ofstream(output / "scenario-tests.txt", std::ios::binary | std::ios::trunc);
    }();
    log::info("[scenario-tests] {}", text);
    report << text << std::endl;
}
void check(bool condition, std::string const& text) {
    if (!condition) ++g_failures;
    line((condition ? "PASS " : "FAIL ") + text);
}
double elapsedMs(Clock::time_point since) {
    return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
}

bool isIsolated() {
    auto const save = fs::path(dirs::getSaveDir().native()).filename().string();
    return gameDirectory().filename() == "runtime" && _stricmp(save.c_str(), "AutoTextureReloaderTest") == 0;
}

std::string qualitySuffix() {
    auto const scale = CC_CONTENT_SCALE_FACTOR();
    return scale > 3 ? "-uhd" : scale > 1.5f ? "-hd" : "";
}
fs::path root() { return gameDirectory() / "Resources" / "atr-scenarios"; }
std::string slashes(fs::path const& path) {
    auto text = atr::toUtf8(path);
    std::ranges::replace(text, '\\', '/');
    return text;
}

void finish() {
    if (std::exchange(g_finished, true)) return;
    line(g_failures ? "RESULT FAIL" : "RESULT PASS");
    std::error_code error;
    fs::remove_all(root(), error);
    CCDirector::sharedDirector()->end();
}

// ---- Test sheets -----------------------------------------------------------

using Color = std::uint32_t; // 0xBBGGRR, always opaque

struct Frame {
    std::string name;
    Color color = 0;
    int x = 0, y = 0, width = 0, height = 0;
    bool rotated = false;
    int offsetX = 0, offsetY = 0;
    std::vector<std::string> aliases;
};

struct Sheet {
    std::string name;
    int width = 0, height = 0;
    std::vector<Frame> frames;

    fs::path png() const { return root() / (name + qualitySuffix() + ".png"); }
    fs::path plist() const { return root() / (name + qualitySuffix() + ".plist"); }
    /** The name that the game would use; it adds the suffix itself. */
    std::string resource() const { return "atr-scenarios/" + name + ".plist"; }
    Frame& operator[](std::string_view frame) { return *std::ranges::find(frames, frame, &Frame::name); }
};

std::string pngBytes(Sheet const& sheet) {
    std::vector<Color> pixels(std::size_t(sheet.width) * sheet.height, 0xFF101010);
    for (auto const& frame : sheet.frames) {
        auto const width = frame.rotated ? frame.height : frame.width, height = frame.rotated ? frame.width : frame.height;
        for (int y = frame.y; y < frame.y + height; ++y) for (int x = frame.x; x < frame.x + width; ++x)
            pixels.at(std::size_t(y) * sheet.width + x) = frame.color | 0xFF000000;
    }
    auto const temporary = fs::path(sheet.png()).replace_extension(".png.build.png");
    auto const image = new CCImage();
    image->initWithImageData(pixels.data(), static_cast<int>(pixels.size() * 4), CCImage::kFmtRawData, sheet.width, sheet.height, 8);
    image->saveToFile(slashes(temporary).c_str(), false);
    image->release();
    std::string bytes;
    atr::FileVersion version;
    atr::readFile(temporary, bytes, version);
    fs::remove(temporary);
    return bytes;
}

std::string plistText(Sheet const& sheet) {
    std::string frames;
    for (auto const& frame : sheet.frames) {
        std::string aliases;
        for (auto const& alias : frame.aliases) aliases += "<string>" + alias + "</string>";
        frames += fmt::format("<key>{0}</key><dict><key>aliases</key><array>{1}</array>"
            "<key>spriteOffset</key><string>{{{2},{3}}}</string><key>spriteSize</key><string>{{{4},{5}}}</string>"
            "<key>spriteSourceSize</key><string>{{{4},{5}}}</string>"
            "<key>textureRect</key><string>{{{{{6},{7}}},{{{4},{5}}}}}</string><key>textureRotated</key><{8}/></dict>\n",
            frame.name, aliases, frame.offsetX, frame.offsetY, frame.width, frame.height, frame.x, frame.y, frame.rotated);
    }
    return fmt::format("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple Computer//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict><key>frames</key><dict>\n{}</dict>"
        "<key>metadata</key><dict><key>format</key><integer>3</integer><key>textureFileName</key><string>{}</string>"
        "</dict></dict></plist>\n", frames, "atr-scenarios/" + sheet.name + qualitySuffix() + ".png");
}

void write(fs::path const& path, std::string const& bytes) {
    std::ofstream(path, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}
void save(Sheet const& sheet) {
    write(sheet.png(), pngBytes(sheet));
    write(sheet.plist(), plistText(sheet));
}

CCSpriteFrameCache* frameCache() { return CCSpriteFrameCache::sharedSpriteFrameCache(); }
CCSpriteFrame* frameOf(std::string const& name) {
    // spriteFrameByName() would substitute a placeholder for missing frames.
    return static_cast<CCSpriteFrame*>(frameCache()->m_pSpriteFrames->objectForKey(name));
}
void load(Sheet const& sheet) { frameCache()->addSpriteFramesWithFile(sheet.resource().c_str()); }
void unload(Sheet const& sheet) {
    auto const texture = frameOf(sheet.frames[0].name) ? frameOf(sheet.frames[0].name)->getTexture() : nullptr;
    for (auto const& frame : sheet.frames) frameCache()->removeSpriteFrameByName(frame.name.c_str());
    if (texture) CCTextureCache::sharedTextureCache()->removeTexture(texture);
}

/** Read back what the GPU has. */
std::vector<Color> pixelsOf(CCTexture2D* texture) {
    std::vector<Color> pixels(std::size_t(texture->getPixelsWide()) * texture->getPixelsHigh());
    GLint binding = 0, packBuffer = 0, alignment = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packBuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &alignment);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, texture->getName());
    GLint width = 0, height = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &width);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &height);
    if (width == int(texture->getPixelsWide()) && height == int(texture->getPixelsHigh()))
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    else pixels.clear();
    glBindTexture(GL_TEXTURE_2D, binding);
    glPixelStorei(GL_PACK_ALIGNMENT, alignment);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, packBuffer);
    return pixels;
}

/** What a sprite displays, judging by the texture coordinates it gives to the GPU. */
struct Shown {
    bool valid = false;
    float x = 0, y = 0, width = 0, height = 0;
    Color color = 0;
    bool uniform = false;
};
Shown shownBy(CCSprite* sprite) {
    Shown shown;
    auto const texture = sprite->getTexture();
    if (!texture) return shown;
    auto const& quad = sprite->m_sQuad;
    float const wide = float(texture->getPixelsWide()), high = float(texture->getPixelsHigh());
    float const u[] = {quad.tl.texCoords.u, quad.tr.texCoords.u, quad.bl.texCoords.u, quad.br.texCoords.u};
    float const v[] = {quad.tl.texCoords.v, quad.tr.texCoords.v, quad.bl.texCoords.v, quad.br.texCoords.v};
    shown.x = *std::ranges::min_element(u) * wide;
    shown.y = *std::ranges::min_element(v) * high;
    shown.width = *std::ranges::max_element(u) * wide - shown.x;
    shown.height = *std::ranges::max_element(v) * high - shown.y;
    if (shown.width < .5f || shown.height < .5f || shown.x < -.1f || shown.y < -.1f
        || shown.x + shown.width > wide + .1f || shown.y + shown.height > high + .1f) return shown;
    auto const pixels = pixelsOf(texture);
    if (pixels.empty()) return shown;
    shown.valid = shown.uniform = true;
    auto const at = [&](int x, int y) { return pixels[std::size_t(y) * texture->getPixelsWide() + x] & 0xFFFFFF; };
    int const left = int(shown.x + .5f), top = int(shown.y + .5f);
    shown.color = at(left, top);
    for (int y = 0; y < int(shown.height + .5f); ++y) for (int x = 0; x < int(shown.width + .5f); ++x)
        if (at(left + x, top + y) != shown.color) shown.uniform = false;
    return shown;
}

bool shows(CCSprite* sprite, Frame const& frame) {
    auto const shown = shownBy(sprite);
    auto const scale = CC_CONTENT_SCALE_FACTOR();
    auto const& size = sprite->getContentSize();
    auto const& offset = sprite->m_obUnflippedOffsetPositionFromCenter;
    return shown.valid && shown.uniform && shown.color == frame.color
        && std::abs(shown.x - frame.x) < .1f && std::abs(shown.y - frame.y) < .1f
        && std::abs(size.width * scale - frame.width) < .1f && std::abs(size.height * scale - frame.height) < .1f
        && std::abs(offset.x * scale - frame.offsetX) < .1f && std::abs(offset.y * scale - frame.offsetY) < .1f;
}

// ---- Runner ----------------------------------------------------------------

class ScenarioRunner final : public CCLayer {
public:
    /** An edit from before the reload service exists. */
    Sheet startup{"startup", 32, 32, {{"atr-startup-a", 0x2040E0, 0, 0, 12, 10}, {"atr-startup-b", 0x40E020, 16, 0, 8, 8}}};

    static ScenarioRunner* create() {
        auto const runner = new ScenarioRunner();
        runner->init();
        runner->autorelease();
        return runner;
    }

    void editBeforeStart() {
        std::error_code error;
        fs::remove_all(root(), error);
        fs::create_directories(root(), error);
        save(startup);
        load(startup);
        for (auto const& frame : startup.frames) addSprite(startup, frame.name);
        startup["atr-startup-a"].color = 0xE0A010;
        startup["atr-startup-b"].y = 20;
        save(startup);
    }

    void begin() {
        // Otherwise the frame rate depends on the display, even on whether it
        // is switched on. More frames also mean more checks between edits.
        CCApplication::sharedApplication()->toggleVerticalSync(false);
        CCDirector::sharedDirector()->setAnimationInterval(1 / 240.0);
        buildSteps();
        schedule(schedule_selector(ScenarioRunner::tick));
    }

private:
    struct Watched { Sheet const* sheet; std::string frame; CCSprite* sprite; };

    std::vector<std::function<bool()>> m_steps;
    std::size_t m_step = 0;
    std::vector<Watched> m_sprites;
    // While set, m_sprites are checked against these versions in every frame.
    std::vector<Sheet> m_allowed;
    std::string m_broken;
    std::thread m_writer;
    std::atomic_bool m_written = false;
    CCSpriteBatchNode* m_batch = nullptr;

    CCSprite* addSprite(Sheet const& sheet, std::string const& frame, CCNode* parent = nullptr) {
        auto const sprite = CCSprite::createWithSpriteFrameName(frame.c_str());
        sprite->setPosition(ccp(20.f + m_sprites.size() * 24.f, 40.f));
        (parent ? parent : this)->addChild(sprite);
        m_sprites.push_back({&sheet, frame, sprite});
        return sprite;
    }
    void removeSprites() {
        for (auto const& watched : m_sprites) watched.sprite->removeFromParentAndCleanup(true);
        m_sprites.clear();
    }

    void once(std::function<void()> body) { m_steps.push_back([body = std::move(body)] { body(); return true; }); }
    void wait(double ms) {
        m_steps.push_back([ms, start = Clock::time_point{}]() mutable {
            if (start == Clock::time_point{}) start = Clock::now();
            return elapsedMs(start) >= ms;
        });
    }
    void expect(std::string label, std::function<bool()> condition, double timeout = 1500) {
        m_steps.push_back([label = std::move(label), condition = std::move(condition), timeout, start = Clock::time_point{}]() mutable {
            if (start == Clock::time_point{}) start = Clock::now();
            auto const done = condition();
            if (!done && elapsedMs(start) < timeout) return false;
            check(done, label + (done ? fmt::format(" ({:.0f} ms)", elapsedMs(start)) : ""));
            return true;
        });
    }
    bool allShow() {
        return std::ranges::all_of(m_sprites, [](Watched const& watched) {
            auto const frame = std::ranges::find(watched.sheet->frames, watched.frame, &Frame::name);
            return shows(watched.sprite, *frame);
        });
    }

    /** From now on, every sprite must match one of these versions in every frame. */
    void allowOnly(std::vector<Sheet> versions) { m_allowed = std::move(versions); m_broken.clear(); }
    void checkAllowed() {
        if (m_allowed.empty() || !m_broken.empty()) return;
        for (auto const& watched : m_sprites) {
            auto const ok = std::ranges::any_of(m_allowed, [&](Sheet const& version) {
                auto const frame = std::ranges::find(version.frames, watched.frame, &Frame::name);
                return frame != version.frames.end() && shows(watched.sprite, *frame);
            });
            if (ok) continue;
            auto const shown = shownBy(watched.sprite);
            m_broken = fmt::format("{} showed {:06X} at {},{} {}x{} (valid {}, uniform {})", watched.frame,
                shown.color, shown.x, shown.y, shown.width, shown.height, shown.valid, shown.uniform);
        }
    }
    void neverBroken(std::string label) {
        once([this, label] {
            check(m_broken.empty(), label + (m_broken.empty() ? "" : ": " + m_broken));
            m_allowed.clear();
        });
    }

    void startWriter(std::function<void()> body) {
        if (m_writer.joinable()) m_writer.join();
        m_written = false;
        m_writer = std::thread([this, body = std::move(body)] { body(); m_written = true; });
    }

    static void sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

    // -- Scenarios

    void nativeSheets() {
        once([] {
            auto& table = atr::FrameTable::get();
            table.removeUnloaded();
            unsigned sheets = 0, frames = 0, wrong = 0, unparsed = 0;
            for (auto const& [key, atlas] : table.atlases()) {
                std::string bytes;
                atr::FileVersion version;
                atr::readFile(atlas.path, bytes, version);
                auto const parsed = atr::parseAtlas(bytes);
                if (!parsed.document) { ++unparsed; line("NOTE not parsed: " + atr::toUtf8(atlas.path) + ": " + parsed.message); continue; }
                ++sheets;
                auto const& extent = table.extentOf(atlas);
                if (extent.width > parsed.document->requiredWidth() + .1f || extent.height > parsed.document->requiredHeight() + .1f) ++wrong;
                for (auto const& frame : parsed.document->frames()) {
                    auto const native = frameOf(std::string(parsed.document->name(frame)));
                    if (!native || table.idOf(native) == 0) { ++wrong; continue; }
                    // A name which another sheet defined first belongs to that sheet.
                    if (native->getTexture() != table.textureOf(atlas)) continue;
                    auto const& g = frame.geometry;
                    auto const& rect = native->getRectInPixels();
                    auto const& size = native->getOriginalSizeInPixels();
                    ++frames;
                    if (rect.origin.x != g.x || rect.origin.y != g.y || rect.size.width != g.width || rect.size.height != g.height
                        || native->getOffsetInPixels().x != g.offsetX || native->getOffsetInPixels().y != g.offsetY
                        || size.width != g.sourceWidth || size.height != g.sourceHeight || native->isRotated() != g.rotated) ++wrong;
                }
            }
            // This one is loaded for the loading screen, before most mods.
            check(table.find(atr::fileKey(atr::resolveResource("GJ_LaunchSheet.plist", false))) != nullptr,
                "the sheet of the loading screen is followed");
            check(sheets > 5 && frames > 1000 && !wrong && !unparsed, fmt::format(
                "the game's own sheets are read exactly as the game reads them ({} sheets, {} frames, {} wrong)", sheets, frames, wrong));
        });
    }

    void sheetsWhichAreNotLoaded() {
        static Sheet sheet{"unloaded", 32, 32, {{"atr-unloaded-a", 0x3060F0, 0, 0, 10, 10}, {"atr-unloaded-b", 0x60F030, 12, 0, 6, 6}}};
        once([this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-unloaded-a");
            check(allShow(), "a sheet is loaded");
            removeSprites();
            unload(sheet);
        });
        wait(100);
        once([] {
            atr::diagnostics::resetCounters();
            sheet["atr-unloaded-a"] = {"atr-unloaded-a", 0x10D0D0, 4, 12, 14, 9, false, 2, -1};
            save(sheet);
        });
        wait(150);
        once([this] {
            auto const& counters = atr::diagnostics::counters();
            check(!counters.imageRequests && !counters.imageUploads && !counters.atlasCommits, "edits to an unloaded sheet cost nothing");
            load(sheet);
            addSprite(sheet, "atr-unloaded-a");
            check(allShow(), "a sheet edited while it was unloaded is read from disk when it is loaded again");
        });
        once([this] { sheet["atr-unloaded-a"].x = 8; sheet["atr-unloaded-a"].color = 0xD010D0; save(sheet); });
        expect("the reloaded sheet still follows edits", [this] { return allShow(); });
        once([this] {
            // Loading and unloading sheets over and over must not accumulate anything.
            removeSprites();
            unload(sheet);
            auto& table = atr::FrameTable::get();
            load(sheet);
            auto const limit = table.idLimit();
            for (int i = 0; i < 50; ++i) { unload(sheet); load(sheet); }
            check(table.idLimit() == limit, "loading a sheet repeatedly does not grow the frame table");
            unload(sheet);
            table.removeUnloaded();
            check(!table.find(atr::fileKey(sheet.plist())), "an unloaded sheet is forgotten");
        });
    }

    void namesInTwoSheets() {
        static Sheet first{"first", 32, 16, {{"atr-shared", 0x5050F0, 0, 0, 8, 8}, {"atr-first", 0x50F050, 8, 0, 8, 8}}};
        static Sheet second{"second", 32, 16, {{"atr-shared", 0xF05050, 0, 0, 8, 8}, {"atr-second", 0xF0F050, 8, 0, 8, 8}}};
        once([this] {
            save(first); save(second);
            load(first); load(second);
            addSprite(first, "atr-shared"); addSprite(first, "atr-first"); addSprite(second, "atr-second");
            check(allShow(), "two sheets which share a frame name are loaded");
            second["atr-shared"].x = 20;
            second["atr-second"].x = 12;
            save(second);
        });
        expect("a sheet follows edits although one of its names belongs to another sheet", [this] { return allShow(); });
        once([] { first["atr-shared"].x = 20; first["atr-first"].y = 6; save(first); });
        expect("the sheet which owns the shared name follows edits too", [this] { return allShow(); });
        once([this] { removeSprites(); unload(first); unload(second); });
    }

    void imageAndPlistApart() {
        static Sheet sheet{"apart", 32, 32, {{"atr-apart-a", 0x2050D0, 0, 0, 16, 12}, {"atr-apart-b", 0x50D020, 16, 0, 10, 12}}};
        once([this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-apart-a");
            auto const batch = CCSpriteBatchNode::createWithTexture(frameOf("atr-apart-a")->getTexture(), 4);
            addChild(batch);
            m_batch = batch;
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name, batch);
        });
        auto const repack = [this](int width, int height, int x, int y, Color color, bool imageFirst, int delay) {
            once([=, this] {
                auto const before = sheet;
                sheet.width = width; sheet.height = height;
                sheet["atr-apart-a"].x = x; sheet["atr-apart-a"].y = y;
                sheet["atr-apart-b"].color = color;
                allowOnly({before, sheet});
                startWriter([image = pngBytes(sheet), text = plistText(sheet), png = sheet.png(), list = sheet.plist(), imageFirst, delay] {
                    if (imageFirst) write(png, image); else write(list, text);
                    sleep(delay);
                    if (imageFirst) write(list, text); else write(png, image);
                });
            });
        };
        repack(64, 32, 40, 16, 0xA030C0, true, 90);
        expect("a larger image followed by its plist 90 ms later", [this] { return allShow(); });
        neverBroken("no frame mixed the old and new layout");
        repack(80, 48, 60, 30, 0x30C0A0, false, 250);
        expect("a plist followed by its larger image 250 ms later", [this] { return allShow(); });
        neverBroken("no frame mixed the old and new layout, plist first");
        repack(48, 40, 8, 20, 0xC0A030, true, 20);
        expect("a smaller image followed by its plist 20 ms later", [this] { return allShow(); });
        neverBroken("no frame mixed the old and new layout, smaller image");
        once([this] {
            // The new image is too small for the old plist, so it has to wait.
            auto const before = sheet;
            sheet.width = 24; sheet.height = 24;
            sheet["atr-apart-a"].x = 0; sheet["atr-apart-a"].y = 12;
            sheet["atr-apart-b"].x = 0;
            allowOnly({before, sheet});
            write(sheet.png(), pngBytes(sheet));
        });
        wait(400);
        once([this] { check(!allShow(), "an image which does not fit its sheet is held back"); write(sheet.plist(), plistText(sheet)); });
        expect("both are applied once the plist fits", [this] { return allShow(); });
        neverBroken("no frame mixed the old and new layout, held back");
        once([this] { sheet["atr-apart-a"].color = 0x1177CC; write(sheet.png(), pngBytes(sheet)); });
        expect("the image alone can be edited afterwards", [this] { return allShow(); });
        once([this] { removeSprites(); m_batch->removeFromParentAndCleanup(true); unload(sheet); });
    }

    void slowAndBrokenWriters() {
        static Sheet sheet{"slow", 64, 64, {{"atr-slow", 0x8040F0, 4, 4, 40, 40}}};
        once([this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-slow");
            auto const before = sheet;
            sheet["atr-slow"].color = 0x40F080;
            allowOnly({before, sheet});
            startWriter([bytes = pngBytes(sheet), png = sheet.png()] {
                std::ofstream file(png, std::ios::binary | std::ios::trunc);
                for (std::size_t at = 0, part = bytes.size() / 8 + 1; at < bytes.size(); at += part) {
                    file.write(bytes.data() + at, static_cast<std::streamsize>(std::min(part, bytes.size() - at)));
                    file.flush();
                    sleep(30);
                }
            });
        });
        expect("an image written slowly in place", [this] { return allShow(); });
        neverBroken("half-written images are never shown");
        once([this] {
            allowOnly({sheet});
            write(sheet.png(), "this is not a PNG");
            write(sheet.plist(), plistText(sheet).substr(0, 300));
        });
        wait(300);
        once([] { std::error_code error; fs::remove(sheet.png(), error); fs::remove(sheet.plist(), error); });
        wait(150);
        neverBroken("broken and deleted files change nothing");
        once([] { sheet["atr-slow"].color = 0x2222EE; sheet["atr-slow"].x = 12; save(sheet); });
        expect("the files are followed again when they come back", [this] { return allShow(); });
        once([this] { removeSprites(); unload(sheet); });
    }

    void spritesWithTheirOwnGeometry() {
        static Sheet sheet{"custom", 64, 32, {{"atr-custom", 0x2288DD, 0, 0, 20, 20}, {"atr-other", 0x88DD22, 32, 0, 16, 16}}};
        static CCSprite *cropped, *stretched, *flipped;
        once([this] {
            save(sheet);
            load(sheet);
            cropped = addSprite(sheet, "atr-custom");
            stretched = addSprite(sheet, "atr-custom");
            flipped = addSprite(sheet, "atr-custom");
            m_sprites.clear();
            auto const scale = CC_CONTENT_SCALE_FACTOR();
            cropped->setTextureRect(CCRect(2 / scale, 3 / scale, 5 / scale, 4 / scale));
            stretched->setContentSize({123, 45});
            flipped->setFlipX(true);
            sheet.width = 128;
            sheet["atr-custom"].x = 64;
            sheet["atr-custom"].offsetX = 3;
            sheet["atr-other"].x = 0; // now lies where the cropped sprite looks
            save(sheet);
        });
        expect("a moved frame with a flipped sprite", [] { return shows(flipped, sheet["atr-custom"]) && flipped->isFlipX(); });
        once([this] {
            auto const shown = shownBy(cropped);
            check(std::abs(shown.x - 2) < .1f && std::abs(shown.y - 3) < .1f && std::abs(shown.width - 5) < .1f && std::abs(shown.height - 4) < .1f,
                "a sprite with its own rectangle keeps it, with correct coordinates in the resized image");
            check(stretched->getContentSize().equals({123, 45}) && shownBy(stretched).color == sheet["atr-custom"].color,
                "a sprite with its own content size keeps it and shows the moved frame");
            for (auto const sprite : {cropped, stretched, flipped}) sprite->removeFromParentAndCleanup(true);
            unload(sheet);
        });
    }

    void framesWhichOutliveTheirSheet() {
        static Sheet sheet{"outlived", 32, 32, {{"atr-outlived", 0x4477AA, 0, 0, 10, 10}, {"atr-gone", 0xAA7744, 16, 0, 8, 8}}};
        static CCSpriteFrame* old;
        once([this] {
            save(sheet);
            load(sheet);
            old = frameOf("atr-outlived");
            old->retain();
            addSprite(sheet, "atr-outlived");
            // The game drops frames nobody seems to use and loads them again later.
            for (auto const& frame : sheet.frames) frameCache()->removeSpriteFrameByName(frame.name.c_str());
            load(sheet);
            check(frameOf("atr-outlived") != old, "the sheet is loaded a second time");
            addSprite(sheet, "atr-outlived");
            sheet["atr-outlived"].y = 16;
            sheet["atr-outlived"].height = 14;
            save(sheet);
        });
        expect("sprites of both generations follow an edit", [this] { return allShow(); });
        once([this] {
            check(old->getRectInPixels().size.height == 14, "the frame object from the first load is updated too");
            m_sprites.push_back({&sheet, "atr-outlived", CCSprite::createWithSpriteFrame(old)});
            addChild(m_sprites.back().sprite);
            old->release();
            check(allShow(), "a sprite created from the old frame object is correct");
            sheet.frames.pop_back();
            sheet["atr-outlived"].color = 0x99CC33;
            save(sheet);
        });
        expect("removing a frame from the plist", [this] { return allShow() && !frameOf("atr-gone"); });
        once([this] { removeSprites(); unload(sheet); });
    }

    void framesAddedByEdits() {
        static Sheet sheet{"added", 32, 32, {{"atr-kept", 0x336699, 0, 0, 8, 8}}};
        static Frame const extra{"atr-added", 0x996633, 16, 4, 9, 7};
        static Frame const moved{"atr-added", 0x669933, 4, 18, 12, 10};
        once([this] { save(sheet); load(sheet); addSprite(sheet, "atr-kept"); });
        for (int round = 0; round < 3; ++round) {
            once([this, round] { sheet.frames.push_back(round & 1 ? moved : extra); save(sheet); });
            expect("a frame which the plist did not have before", [] { return frameOf("atr-added") != nullptr; });
            once([this] {
                addSprite(sheet, "atr-added");
                check(allShow(), "a sprite can use the new frame at once");
                // Nothing but the frame cache keeps the frame alive now.
                m_sprites.back().sprite->removeFromParentAndCleanup(true);
                m_sprites.pop_back();
                sheet.frames.pop_back();
                save(sheet);
            });
            expect("the new frame is removed again", [] { return !frameOf("atr-added"); });
            wait(50);
            once([] {
                // Reuse the memory, so that a stale pointer to the frame is noticed.
                for (int i = 0; i < 200; ++i) CCSprite::create();
                auto& table = atr::FrameTable::get();
                auto const atlas = table.find(atr::fileKey(sheet.plist()));
                check(atlas && atlas->frames.size() == 1, "the table has forgotten the removed frame");
            });
        }
        once([this] {
            // The game can also throw away a frame which an edit created.
            sheet.frames.push_back(extra);
            save(sheet);
        });
        expect("the frame is added once more", [] { return frameOf("atr-added") != nullptr; });
        once([this] {
            removeSprites();
            unload(sheet);
        });
        wait(50);
        once([] {
            atr::FrameTable::get().removeUnloaded();
            check(!atr::FrameTable::get().find(atr::fileKey(sheet.plist())), "a sheet with an added frame can be unloaded");
        });
    }

    void namesReplacedInTheCache() {
        static Sheet first{"evicted", 32, 16, {{"atr-again", 0x1155AA, 0, 0, 8, 8}, {"atr-only-first", 0x55AA11, 8, 0, 8, 8}}};
        static Sheet second{"replacing", 32, 16, {{"atr-again", 0xAA1155, 4, 4, 10, 10}, {"atr-only-second", 0xAA5511, 20, 0, 8, 8}}};
        static CCSpriteFrame* old;
        once([this] {
            save(first); save(second);
            load(first);
            old = frameOf("atr-again");
            old->retain();
            // Something keeps the frame while the game loads another sheet
            // which uses the same name for a different picture.
            frameCache()->removeSpriteFrameByName("atr-again");
            load(second);
            check(frameOf("atr-again") != old, "another sheet takes over a name");
            addSprite(second, "atr-again"); addSprite(first, "atr-only-first");
            m_sprites.push_back({&first, "atr-again", CCSprite::createWithSpriteFrame(old)});
            addChild(m_sprites.back().sprite);
            check(allShow(), "both pictures are shown");
            allowOnly({first, second});
            second["atr-again"].x = 9;
            m_allowed.push_back(second);
            save(second);
        });
        expect("the sheet which has the name now follows an edit", [this] { return allShow(); });
        once([this] { first["atr-only-first"].x = 20; m_allowed.push_back(first); save(first); });
        expect("the sheet which lost the name follows edits of its other frames", [this] { return allShow(); });
        neverBroken("neither sheet disturbed the other");
        once([this] { removeSprites(); old->release(); unload(first); unload(second); });
    }

    void twoKindsOfAlpha() {
        static Sheet sheet{"alpha", 32, 16, {{"atr-alpha-a", 0x3399CC, 0, 0, 8, 8}, {"atr-alpha-b", 0xCC9933, 8, 0, 8, 8}}};
        static CCTexture2D* straight;
        once([this] {
            save(sheet);
            // The same file again, under a name which Cocos takes for another.
            auto const path = root() / ".." / root().filename() / sheet.png().filename();
            straight = CCTextureCache::sharedTextureCache()->addImage(slashes(path).c_str(), false);
            load(sheet);
            auto const premultiplied = frameOf("atr-alpha-a")->getTexture();
            check(straight && straight != premultiplied && premultiplied->hasPremultipliedAlpha(), "an image is loaded twice");
            straight->m_bHasPremultipliedAlpha = false;
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
            auto const before = sheet;
            sheet["atr-alpha-a"].x = 20; sheet["atr-alpha-a"].y = 6;
            sheet["atr-alpha-b"].x = 2;
            allowOnly({before, sheet});
            save(sheet);
        });
        expect("an edited sheet whose image is loaded with and without premultiplied alpha", [this] { return allShow(); });
        once([this] {
            sheet.width = 64; sheet.height = 48;
            sheet["atr-alpha-a"].x = 50; sheet["atr-alpha-a"].y = 30;
            m_allowed.push_back(sheet);
            save(sheet);
        });
        expect("the same with a larger image", [this] {
            return allShow() && straight->getPixelsWide() == 64 && straight->getPixelsHigh() == 48; });
        neverBroken("no frame mixed the old and new layout, two textures");
        once([this] {
            CCTextureCache::sharedTextureCache()->removeTexture(straight);
            removeSprites();
            unload(sheet);
        });
    }

    void deathsOnOtherThreads() {
        static Sheet sheet{"threads", 32, 16, {{"atr-thread", 0x8855CC, 0, 0, 8, 8}}};
        static std::size_t before;
        once([] {
            save(sheet);
            load(sheet);
            before = atr::SpriteTracker::get().spriteCount();
            auto const sprite = new CCSprite;
            sprite->initWithSpriteFrame(frameOf("atr-thread"));
            auto const batch = new CCSpriteBatchNode;
            batch->initWithTexture(sprite->getTexture(), 4);
            auto const frame = frameOf("atr-thread");
            frame->retain();
            unload(sheet);
            std::thread([=] { sprite->release(); frame->release(); batch->release(); }).join();
            // Any use of the tables makes them catch up.
            for (int i = 0; i < 100; ++i) { CCSprite::create(); CCSpriteBatchNode::createWithTexture(CCSprite::create()->getTexture()); }
            atr::FrameTable::get().removeUnloaded();
            check(!atr::FrameTable::get().find(atr::fileKey(sheet.plist())), "a frame deleted by another thread is forgotten");
        });
        wait(50);
        once([] { check(atr::SpriteTracker::get().spriteCount() <= before, "a sprite deleted by another thread is forgotten"); });
    }

    void framesWhichChangeSheets() {
        static Sheet from{"movefrom", 32, 16, {{"atr-stays", 0x2277BB, 0, 0, 8, 8}, {"atr-moves", 0xBB7722, 16, 0, 10, 8}}};
        // Sorts before the other one, so its plist is applied first.
        static Sheet to{"moveinto", 32, 32, {{"atr-target", 0x77BB22, 0, 0, 8, 8}}};
        static Sheet* first = nullptr;
        once([this] {
            save(from); save(to);
            load(from); load(to);
            addSprite(from, "atr-stays"); addSprite(from, "atr-moves"); addSprite(to, "atr-target");
            check(allShow(), "two sheets are loaded");
        });
        auto const move = [this](Sheet& source, Sheet& target, int delay, char const* label) {
            once([this, &source, &target, delay] {
                auto frame = source["atr-moves"];
                std::erase_if(source.frames, [](Frame const& candidate) { return candidate.name == "atr-moves"; });
                frame.x = 12; frame.y = 4; frame.color ^= 0x404040;
                target.frames.push_back(frame);
                m_sprites[1].sheet = &target;
                // The sheet that gains the frame is saved first.
                save(target);
                if (!delay) save(source);
            });
            if (delay) { wait(delay); once([&source] { save(source); }); }
            expect(label, [this] { return allShow(); });
            wait(100);
            once([this, label] { check(allShow() && frameOf("atr-moves"), std::string(label) + " and stays there"); });
        };
        move(from, to, 0, "a frame moves to another sheet");
        move(to, from, 0, "the frame moves back");
        move(from, to, 200, "the frame moves with 200 ms between the saves");
        once([this] { removeSprites(); unload(from); unload(to); });
    }

    void savesDuringReloads() {
        static CCTexture2D* texture;
        static std::vector<std::string> versions;
        static std::vector<Color> last;
        constexpr int kSize = 4096;
        auto const path = root() / "often.png";
        once([this, path] {
            for (int version = 0; version < 4; ++version) {
                // Small files of large images: quick to save but slow to decode,
                // so that a save often happens while the one before is loaded.
                std::vector<Color> pixels(kSize * kSize, 0xFF204060 + version * 0x301010);
                auto const image = new CCImage();
                image->initWithImageData(pixels.data(), static_cast<int>(pixels.size() * 4), CCImage::kFmtRawData, kSize, kSize, 8);
                image->saveToFile(slashes(path).c_str(), false);
                image->release();
                atr::FileVersion fileVersion;
                atr::readFile(path, versions.emplace_back(), fileVersion);
                last = std::move(pixels);
            }
            write(path, versions[0]);
            texture = CCTextureCache::sharedTextureCache()->addImage(slashes(path).c_str(), false);
            check(texture && texture->hasPremultipliedAlpha(), "an image with premultiplied alpha is loaded");
        });
        // What matters is during which step of a reload the last save happens.
        static int late = 0;
        for (int gap : {11, 25, 35}) for (int saves = 4; saves < 13; ++saves) {
            once([this, path, gap, saves] {
                startWriter([path, gap, saves] {
                    for (int i = 0; i < saves; ++i) { write(path, versions[i % 3]); sleep(gap); }
                    write(path, versions[3]);
                });
            });
            // Without blocking the game, which has to reload meanwhile.
            m_steps.push_back([this] { return m_written.load(); });
            wait(200);
            once([] { late += pixelsOf(texture) != last; });
        }
        once([] { check(!late, fmt::format("the last of many quick saves is always the one on screen ({} of 27 are not)", late)); });
        once([this, path] {
            CCTextureCache::sharedTextureCache()->removeTextureForKey(slashes(path).c_str());
            versions.clear(); last.clear();
        });
    }

    void translucentPixels() {
        static CCTexture2D* texture;
        static std::vector<Color> pixels;
        constexpr int kSize = 256;
        auto const writeTo = [](fs::path const& path) {
            // Not saved premultiplied: every color with every alpha.
            auto const image = new CCImage();
            image->initWithImageData(pixels.data(), static_cast<int>(pixels.size() * 4), CCImage::kFmtRawData, kSize, kSize, 8);
            image->saveToFile(slashes(path).c_str(), false);
            image->release();
        };
        auto const edited = root() / "translucent.png", fresh = root() / "translucent-fresh.png";
        once([=] {
            pixels.assign(kSize * kSize, 0x80808080);
            writeTo(edited);
            texture = CCTextureCache::sharedTextureCache()->addImage(slashes(edited).c_str(), false);
            for (int i = 0; i < kSize * kSize; ++i) pixels[i] = Color(i >> 8) << 24 | (i & 255) * 0x010101;
            writeTo(edited);
            writeTo(fresh);
        });
        wait(150);
        once([=] {
            auto const cache = CCTextureCache::sharedTextureCache();
            auto const native = pixelsOf(cache->addImage(slashes(fresh).c_str(), false));
            auto const live = pixelsOf(texture);
            int different = 0;
            for (std::size_t i = 0; i < native.size(); ++i) different += live.at(i) != native[i];
            check(!different && native[0x80FF] != native[0xFFFF], fmt::format(
                "translucent pixels are exactly those which the game would load ({} differ)", different));
            for (auto const& path : {edited, fresh}) cache->removeTextureForKey(slashes(path).c_str());
        });
    }

    void aliases() {
        static Sheet sheet{"aliases", 32, 32, {{"atr-real-a", 0x1199FF, 0, 0, 8, 8, false, 0, 0, {"atr-alias"}}, {"atr-real-b", 0xFF9911, 16, 0, 12, 8}}};
        static CCSprite* sprite;
        once([this] { save(sheet); load(sheet); addSprite(sheet, "atr-real-a"); sheet["atr-real-a"].x = 4; save(sheet); });
        expect("a sheet with aliases is loaded and edited", [this] { return allShow(); });
        once([this] {
            sprite = CCSprite::createWithSpriteFrameName("atr-alias");
            addChild(sprite);
            check(shows(sprite, sheet["atr-real-a"]), "a sprite created by an alternative name shows the right frame");
            sheet["atr-real-a"].aliases.clear();
            sheet["atr-real-b"].aliases = {"atr-alias"};
            save(sheet);
        });
        expect("the sprite follows its name to another frame", [] { return shows(sprite, sheet["atr-real-b"]); });
        once([this] {
            check(allShow(), "a sprite using the real name stays with its frame");
            // The names go while a sprite still uses one of them.
            removeSprites();
            unload(sheet);
            atr::FrameTable::get().removeUnloaded();
            CCSprite::create();
            sheet["atr-real-b"].x = 18;
            save(sheet);
            load(sheet);
            sheet["atr-real-b"].x = 14;
            sheet["atr-real-b"].color = 0x9911FF;
            save(sheet);
        });
        expect("the alias works again after its sheet was unloaded and loaded", [] {
            auto const frame = frameOf("atr-real-b");
            return frame && frame->getRectInPixels().origin.x == 14
                && shows(CCSprite::createWithSpriteFrameName("atr-alias"), sheet["atr-real-b"]); });
        once([] { sprite->removeFromParentAndCleanup(true); unload(sheet); });
    }

    void largeImages() {
        static std::vector<Color> pixels;
        static CCTexture2D* texture;
        constexpr int kSize = 2048;
        auto const path = root() / "large.png";
        auto const writePixels = [path] {
            auto const image = new CCImage();
            image->initWithImageData(pixels.data(), static_cast<int>(pixels.size() * 4), CCImage::kFmtRawData, kSize, kSize, 8);
            image->saveToFile(slashes(path).c_str(), false);
            image->release();
        };
        once([=] {
            pixels.resize(kSize * kSize);
            for (int i = 0; i < kSize * kSize; ++i) pixels[i] = 0xFF000000 | (i * 2654435761u >> 9);
            writePixels();
            texture = CCTextureCache::sharedTextureCache()->addImage(slashes(path).c_str(), false);
            check(texture && pixelsOf(texture) == pixels, "a 2048x2048 image is loaded");
            for (auto& pixel : pixels) pixel ^= 0x00FFFFFF;
            writePixels();
        });
        expect("the first edit replaces the whole image", [] { return pixelsOf(texture) == pixels; });
        once([=] {
            atr::diagnostics::resetCounters();
            pixels[5 * kSize + 700] = 0xFF123456;
            pixels[2047 * kSize + 2047] = 0xFF654321;
            writePixels();
        });
        expect("the next edit gives exactly the same result", [] { return pixelsOf(texture) == pixels; });
        once([] { check(atr::diagnostics::counters().uploadedBytes == 2 * 64 * 64 * 4, fmt::format(
            "only the two changed tiles were uploaded ({} bytes)", atr::diagnostics::counters().uploadedBytes)); });
        once([=] { for (int i = 0; i < kSize * kSize; i += 3) pixels[i] ^= 0xFF; writePixels(); });
        expect("a third edit which changes everything", [] { return pixelsOf(texture) == pixels; });
        once([=] {
            // The mod must not trust its record of a texture which the game loaded anew.
            CCTextureCache::sharedTextureCache()->removeTextureForKey(slashes(path).c_str());
            for (int i = 0; i < kSize * kSize; i += 5) pixels[i] ^= 0xFF00;
            writePixels();
        });
        wait(200);
        once([=] { texture = CCTextureCache::sharedTextureCache()->addImage(slashes(path).c_str(), false); pixels[0] = 0xFF010203; writePixels(); });
        expect("an image which was unloaded and loaded again", [] { return pixelsOf(texture) == pixels; });
        once([=] { CCTextureCache::sharedTextureCache()->removeTextureForKey(slashes(path).c_str()); pixels.clear(); });
    }

    void manySprites() {
        static std::size_t before;
        static Sheet sheet{"many", 64, 64, {}};
        once([this] {
            for (int i = 0; i < 64; ++i)
                sheet.frames.push_back({fmt::format("atr-many-{}", i), Color(0x102030 + i * 0x030201), i % 8 * 8, i / 8 * 8, 6, 6});
            before = atr::SpriteTracker::get().spriteCount();
            save(sheet);
            load(sheet);
            for (int i = 0; i < 64; ++i) addSprite(sheet, sheet.frames[i].name);
            for (int i = 0; i < 20'000; ++i) CCSprite::createWithSpriteFrameName(sheet.frames[i % 64].name.c_str())->setPositionX(float(i));
        });
        wait(50);
        once([this] {
            check(atr::SpriteTracker::get().spriteCount() == before + 64, "20000 short-lived sprites leave no trace");
            // Reverse the layout: every frame moves onto the place of another one.
            for (int i = 0; i < 64; ++i) { sheet.frames[i].x = (63 - i) % 8 * 8; sheet.frames[i].y = (63 - i) / 8 * 8; }
            allowOnly({sheet, [] { auto old = sheet; for (int i = 0; i < 64; ++i) { old.frames[i].x = i % 8 * 8; old.frames[i].y = i / 8 * 8; } return old; }()});
            save(sheet);
        });
        expect("a sheet whose frames all change places", [this] { return allShow(); });
        neverBroken("no sprite showed the wrong frame meanwhile");
        once([this] { removeSprites(); unload(sheet); check(atr::SpriteTracker::get().spriteCount() == before, "all sprites are forgotten"); });
    }

    void buildSteps() {
        expect("an edit made before the reload service started is applied", [this] { return allShow(); }, 3000);
        once([this] { removeSprites(); unload(startup); });
        nativeSheets();
        sheetsWhichAreNotLoaded();
        namesInTwoSheets();
        imageAndPlistApart();
        slowAndBrokenWriters();
        spritesWithTheirOwnGeometry();
        framesWhichOutliveTheirSheet();
        framesAddedByEdits();
        framesWhichChangeSheets();
        namesReplacedInTheCache();
        twoKindsOfAlpha();
        deathsOnOtherThreads();
        aliases();
        translucentPixels();
        savesDuringReloads();
        largeImages();
        manySprites();
        once([this] { if (m_writer.joinable()) m_writer.join(); finish(); });
    }

    void tick(float) {
        if (g_finished) return;
        try {
            checkAllowed();
            // Everything that is ready runs in the same frame.
            if (m_step < m_steps.size() && m_steps[m_step]()) ++m_step;
        } catch (std::exception const& error) {
            check(false, std::string("a step raised ") + error.what());
            if (m_writer.joinable()) m_writer.join();
            finish();
        }
    }
};

class $modify(ScenarioMenuLayer, MenuLayer) {
    bool init() {
        auto const run = Loader::get()->getLaunchFlag("auto-texture-scenario-tests") && !std::exchange(g_started, true);
        if (!run) return MenuLayer::init();
        if (!isIsolated()) {
            check(false, "scenario tests use isolated game and save directories");
            finish();
            return MenuLayer::init();
        }
        // The reload service starts at the end of MenuLayer::init().
        auto const runner = ScenarioRunner::create();
        runner->editBeforeStart();
        if (!MenuLayer::init()) return false;
        addChild(runner, 1000);
        runner->begin();
        return true;
    }
};

} // namespace

#endif
