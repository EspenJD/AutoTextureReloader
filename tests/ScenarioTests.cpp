#ifdef ATR_RUNTIME_TESTS

// Situations which occur while somebody edits textures, run in the real game.
// Every frame of every test sheet has its own color, so a sprite is correct
// when the pixels inside its texture rectangle have the color of its frame.

#include <Windows.h>

#include <Geode/Geode.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/cocos/platform/CCImage.h>
#include <Geode/loader/Dispatch.hpp>
#include <Geode/modify/CCSpriteFrameCache.hpp>
#include <Geode/modify/MenuLayer.hpp>

#include "../src/AtlasDocument.hpp"
#include "../src/FileRead.hpp"
#include "../src/FrameTable.hpp"
#include "../src/ImageDecoder.hpp"
#include "../src/LiveReload.hpp"
#include "../src/Paths.hpp"
#include "../src/ReloadDiagnostics.hpp"
#include "../src/SpriteTracker.hpp"
#include "../src/TextureUpload.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace atr { struct ScenarioSheetLoad; }

// The dictionary overload is private, but the cache befriends this template.
template <>
struct geode::modifier::ModifyDerive<atr::ScenarioSheetLoad, cocos2d::CCSpriteFrameCache> {
    static void call(cocos2d::CCSpriteFrameCache* cache, cocos2d::CCDictionary* dictionary, cocos2d::CCTexture2D* texture) {
        cache->addSpriteFramesWithDictionary(dictionary, texture);
    }
};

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
    // Instead of the one for the current quality, or of the test folder.
    std::string suffix;
    fs::path folder;

    std::string file() const { return name + (suffix.empty() ? qualitySuffix() : suffix); }
    fs::path png() const { return (folder.empty() ? root() : folder) / (file() + ".png"); }
    fs::path plist() const { return (folder.empty() ? root() : folder) / (file() + ".plist"); }
    /** The name that the game would use; it adds the usual suffix itself. */
    std::string resource() const { return "atr-scenarios/" + name + suffix + ".plist"; }
    Frame& operator[](std::string_view frame) { return *std::ranges::find(frames, frame, &Frame::name); }
};

std::vector<Color> pixelsFor(Sheet const& sheet) {
    std::vector<Color> pixels(std::size_t(sheet.width) * sheet.height, 0xFF101010);
    for (auto const& frame : sheet.frames) {
        auto const width = frame.rotated ? frame.height : frame.width, height = frame.rotated ? frame.width : frame.height;
        for (int y = frame.y; y < frame.y + height; ++y) for (int x = frame.x; x < frame.x + width; ++x)
            pixels.at(std::size_t(y) * sheet.width + x) = frame.color | 0xFF000000;
    }
    return pixels;
}

std::string pngBytes(Sheet const& sheet) {
    auto pixels = pixelsFor(sheet);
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

/** The plist can also name the image of another sheet. */
std::string plistText(Sheet const& sheet, std::string const& imageOf = {}) {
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
        "</dict></dict></plist>\n", frames, "atr-scenarios/" + (imageOf.empty() ? sheet.file() : imageOf + qualitySuffix()) + ".png");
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

constexpr GLenum kLodBias = 0x8501, kAnisotropy = 0x84FE;

/** Give a texture storage whose size cannot be changed, like Async Load API and Extra High Quality do. */
void useFixedStorage(CCTexture2D* texture) {
    using TexStorage = void(APIENTRY*)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    auto const storage = reinterpret_cast<TexStorage>(wglGetProcAddress("glTexStorage2D"));
    auto const pixels = pixelsOf(texture);
    GLuint name = 0;
    glGenTextures(1, &name);
    ccGLBindTexture2D(name);
    storage(GL_TEXTURE_2D, 1, GL_RGBA8, texture->getPixelsWide(), texture->getPixelsHigh());
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, texture->getPixelsWide(), texture->getPixelsHigh(), GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameterf(GL_TEXTURE_2D, kLodBias, -.25f);
    glTexParameterf(GL_TEXTURE_2D, kAnisotropy, 4);
    ccGLDeleteTexture(texture->m_uName);
    texture->m_uName = name;
}

/** Load a sheet without the game's own function, as Texture Loader and other mods do. */
CCTexture2D* loadLikeAnotherMod(Sheet const& sheet) {
    auto const texture = CCTextureCache::sharedTextureCache()->addImage(slashes(sheet.png()).c_str(), false);
    for (auto const& frame : sheet.frames) {
        if (frameOf(frame.name)) continue;
        auto const created = new CCSpriteFrame;
        created->initWithTexture(texture, CCRect(frame.x, frame.y, frame.width, frame.height), frame.rotated,
            CCPoint(frame.offsetX, frame.offsetY), CCSize(frame.width, frame.height));
        frameCache()->m_pSpriteFrames->setObject(created, frame.name);
        created->release();
        for (auto const& alias : frame.aliases) frameCache()->m_pSpriteFramesAliases->setObject(CCString::create(frame.name), alias);
    }
    frameCache()->m_pLoadedFileNames->insert(sheet.resource());
    return texture;
}

/** While set, loading any sheet loads these instead, like a texture pack and the game's own sheet below it. */
std::vector<Sheet const*> g_stack;
bool g_stackByDictionary = false;

class $modify(StackedLoad, CCSpriteFrameCache) {
    static void onModify(auto& self) {
        // Before Texture Loader, which does not call the next function.
        (void)self.setHookPriority("cocos2d::CCSpriteFrameCache::addSpriteFramesWithFile", -500);
    }
    void addSpriteFramesWithFile(char const* plist) {
        if (g_stack.empty()) return CCSpriteFrameCache::addSpriteFramesWithFile(plist);
        for (auto const sheet : g_stack) {
            if (!g_stackByDictionary) { loadLikeAnotherMod(*sheet); continue; }
            auto const dictionary = CCDictionary::createWithContentsOfFileThreadSafe(slashes(sheet->plist()).c_str());
            geode::modifier::ModifyDerive<atr::ScenarioSheetLoad, CCSpriteFrameCache>::call(this, dictionary,
                CCTextureCache::sharedTextureCache()->addImage(slashes(sheet->png()).c_str(), false));
            dictionary->release();
        }
    }
};

/** The game drops an icon's texture from its cache but keeps the frames, and may load the image again. */
CCTexture2D* loadImageAgain(Sheet const& sheet) {
    auto const cache = CCTextureCache::sharedTextureCache();
    cache->removeTexture(frameOf(sheet.frames[0].name)->getTexture());
    return cache->addImage(slashes(sheet.png()).c_str(), false);
}

// The texture for which the API of Extra High Quality reports a doubled resolution.
CCTexture2D* g_doubled = nullptr;
using TextureScale = Result<float>(*)(CCTexture2D*);
Result<float> textureScale(CCTexture2D* texture) { return Ok(texture && texture == g_doubled ? 2.f : 1.f); }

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

/** Whether the game has an image in its cache, under any spelling of its path. */
bool isCached(Sheet const& sheet) {
    for (auto entry = CCTextureCache::sharedTextureCache()->m_pTextures->m_pElements; entry; entry = static_cast<CCDictElement*>(entry->hh.next))
        if (std::string_view(entry->getStrKey()).ends_with(sheet.file() + ".png")) return true;
    return false;
}

CCParticleSystemQuad* particlesWith(std::string const& frame) {
    auto const particles = CCParticleSystemQuad::createWithTotalParticles(4, false);
    particles->setDisplayFrame(frameOf(frame));
    return particles;
}
/** The part of the image which the particles show. */
std::vector<float> coordinatesOf(CCParticleSystemQuad* particles) {
    std::vector<float> result;
    for (int i = 0; i < 4; ++i) for (auto const* corner : {&particles->m_pQuads[i].bl, &particles->m_pQuads[i].br, &particles->m_pQuads[i].tl, &particles->m_pQuads[i].tr}) {
        result.push_back(corner->texCoords.u);
        result.push_back(corner->texCoords.v);
    }
    return result;
}
bool showParticles(CCParticleSystemQuad* particles, std::string const& frame) {
    auto const expected = particlesWith(frame);
    return particles->getTexture() == expected->getTexture() && coordinatesOf(particles) == coordinatesOf(expected);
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
        // The mod asks for this function once, when it applies the first edit.
        Dispatch<TextureScale*>(std::string("snix.extra_high_quality/getTextureScaleMultiplier")).listen([](TextureScale* function) {
            *function = &textureScale;
            return ListenerResult::Stop;
        }).leak();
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
    static bool isEmpty(CCSprite* sprite) { return sprite->getTextureRect().size.width == 0; }
    bool allShow() {
        return std::ranges::all_of(m_sprites, [](Watched const& watched) {
            auto const frame = std::ranges::find(watched.sheet->frames, watched.frame, &Frame::name);
            return shows(watched.sprite, *frame);
        });
    }

    /** Whether the frame cache has this version of a sheet. */
    static bool shownNow(Sheet const& sheet) {
        return std::ranges::all_of(sheet.frames, [](Frame const& frame) { return frameOf(frame.name)->getRectInPixels().origin.x == frame.x; });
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
        once([] {
            // The game keeps parsed plists by their name without the quality.
            CCContentManager::sharedManager()->m_pDictCache->setObject(CCDictionary::create(), "atr-scenarios/remembered.plist");
            write(root() / "remembered-xuhd.plist", plistText(sheet));
        });
        expect("a parsed plist is forgotten when any of its qualities is edited", [] {
            return !CCContentManager::sharedManager()->m_pDictCache->objectForKey("atr-scenarios/remembered.plist"); });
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

    void spritesChangedByTheGame() {
        static Sheet sheet{"altered", 32, 32, {{"atr-altered", 0x44CC88, 0, 0, 10, 8, false, 3, -2}, {"atr-altered-too", 0xCC8844, 16, 0, 8, 8}}};
        // One frame takes up the whole image.
        static Sheet other{"stranger", 32, 32, {{"atr-stranger", 0x8844CC, 0, 0, 32, 32}}};
        static CCSprite *swapped, *flipped, *sized, *whole, *framed;
        static CCParticleSystemQuad* system;
        static CCPoint offsets[2];
        once([this] {
            save(sheet); save(other);
            load(sheet); load(other);
            swapped = addSprite(sheet, "atr-altered");
            flipped = addSprite(sheet, "atr-altered");
            sized = addSprite(sheet, "atr-altered");
            framed = addSprite(other, "atr-stranger");
            m_sprites.clear();
            flipped->setFlipX(true);
            flipped->setFlipY(true);
            sized->setContentSize({50, 60});
            auto const texture = frameOf("atr-stranger")->getTexture();
            whole = CCSprite::createWithTexture(texture);
            whole->setContentSize({70, 20});
            addChild(whole);
            // Both now show the same place in another image.
            swapped->setTexture(texture);
            system = particlesWith("atr-altered");
            system->setTexture(texture);
            addChild(system);
            sheet["atr-altered"].y = 20;
            save(sheet);
        });
        expect("the frame of some altered sprites moves", [] { return shows(flipped, sheet["atr-altered"]); });
        once([] {
            auto const texture = frameOf("atr-stranger")->getTexture();
            check(swapped->getTexture() == texture && swapped->getTextureRect().origin.y == 0 && system->getTexture() == texture,
                "a sprite and particles which were given another image keep it");
            offsets[0] = flipped->getOffsetPosition();
            offsets[1] = sized->getOffsetPosition();
            sheet.width = other.width = 64;
            write(sheet.png(), pngBytes(sheet));
            write(other.png(), pngBytes(other));
        });
        expect("both images get a new size, but no new plist", [] {
            return flipped->getTexture()->getPixelsWide() == 64 && whole->getTexture()->getPixelsWide() == 64; });
        once([] {
            check(shows(flipped, sheet["atr-altered"]) && flipped->getOffsetPosition().equals(offsets[0]), "a flipped sprite stays in its place");
            check(sized->getContentSize().equals({50, 60}) && sized->getOffsetPosition().equals(offsets[1])
                && shownBy(sized).color == sheet["atr-altered"].color, "and so does one with its own content size");
            check(whole->getContentSize().equals({70, 20}) && shownBy(whole).width == 64, "a sprite of a whole image shows the new one in its own size");
            check(shows(framed, other["atr-stranger"]), "a frame as large as the old image keeps its size");
            for (auto const sprite : {swapped, flipped, sized, whole, framed}) sprite->removeFromParentAndCleanup(true);
            system->removeFromParentAndCleanup(true);
            unload(sheet); unload(other);
        });
    }

    void framesWhichOutliveTheirSheet() {
        static Sheet sheet{"outlived", 32, 32, {{"atr-outlived", 0x4477AA, 0, 0, 10, 10}, {"atr-gone", 0xAA7744, 16, 0, 8, 8}}};
        static CCSpriteFrame* old;
        static CCParticleSystemQuad* system;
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
        once([this] {
            // One sprite is older than the frames, and one is made from a frame before its name is known.
            unload(sheet);
            loadLikeAnotherMod(sheet);
            m_sprites.push_back({&sheet, "atr-outlived", CCSprite::createWithSpriteFrame(frameOf("atr-outlived"))});
            addChild(m_sprites.back().sprite);
            system = particlesWith("atr-outlived");
            addChild(system);
            sheet["atr-outlived"].x = 2; sheet["atr-outlived"].width = 7;
            write(sheet.plist(), plistText(sheet));
        });
        auto const isShown = [this] { return shows(m_sprites.back().sprite, sheet["atr-outlived"]) && showParticles(system, "atr-outlived"); };
        expect("another mod loads the sheet for the third generation", isShown);
        once([] { sheet["atr-outlived"].x = 1; write(sheet.plist(), plistText(sheet)); });
        expect("and it is edited once more", isShown);
        once([this] { removeSprites(); system->removeFromParentAndCleanup(true); unload(sheet); });
    }

    void namesInTwoPlistsOfAnImage() {
        static Sheet sheet{"shared", 32, 32, {{"atr-shared-a", 0xBB3377, 0, 0, 8, 8}, {"atr-shared-b", 0x77BB33, 16, 0, 9, 9}}};
        static Sheet const copy{"sharedtoo"};
        // The other sheet takes over the only name of this one, while something still uses its frame.
        static Sheet loser{"losesname", 32, 32, {{"atr-lost", 0x3377BB, 0, 0, 8, 8}}};
        static Sheet winner{"getsname", 32, 32, {{"atr-lost", 0xBB7733, 4, 4, 9, 7}}};
        static CCSpriteFrame* old;
        once([this] {
            save(sheet);
            write(copy.plist(), plistText(sheet, "shared"));
            load(sheet); load(copy);
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
            sheet["atr-shared-a"].y = 18; sheet["atr-shared-b"].width = 12;
            save(sheet);
        });
        expect("the first of two plists with the same frames is edited", [this] { return allShow(); });
        once([this] {
            removeSprites();
            unload(sheet);
            save(loser); save(winner);
            load(loser);
            old = frameOf("atr-lost");
            old->retain();
            unload(loser);
            load(winner);
            addSprite(winner, "atr-lost");
            check(!isCached(loser), "a sheet loses its only name and its image");
            loser.frames.push_back({"atr-lost-new", 0x33BB77, 16, 16, 8, 8});
            save(loser);
            winner["atr-lost"].x = 12;
            save(winner);
        });
        expect("a sheet with the only name of another one is edited", [this] { return allShow(); });
        wait(150);
        once([this] {
            check(!frameOf("atr-lost-new") && !isCached(loser) && allShow(), "it is not loaded again");
            old->release();
            removeSprites();
            unload(winner);
        });
    }

    void sheetsWithoutFrames() {
        static Sheet sheet{"emptied", 32, 32, {{"atr-emptied", 0x7799BB, 0, 0, 10, 10}}};
        once([this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-emptied");
            auto empty = sheet;
            empty.frames.clear();
            write(sheet.plist(), plistText(empty));
        });
        expect("all frames are removed from a sheet", [] { return !frameOf("atr-emptied"); });
        once([] { sheet["atr-emptied"].x = 3; sheet["atr-emptied"].width = 6; write(sheet.plist(), plistText(sheet)); });
        expect("and come back", [this] { return allShow(); });
        once([this] { removeSprites(); unload(sheet); });
    }

    void sheetsLoadedWhileSwitchedOff() {
        static Sheet sheet{"paused", 32, 32, {{"atr-paused-a", 0xBB9977, 0, 0, 10, 10}, {"atr-paused-b", 0x77BB99, 12, 0, 10, 10}}};
        once([this] {
            save(sheet);
            load(sheet);
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
            sheet["atr-paused-a"].y = 4;
            save(sheet);
        });
        expect("a sheet is edited", [this] { return allShow(); });
        once([this] {
            atr::LiveReload::setEnabled(false);
            auto const applied = sheet;
            sheet["atr-paused-a"].y = 16;
            save(sheet);
            // The game loads this version of one frame, and then the file changes back.
            frameCache()->removeSpriteFrameByName("atr-paused-a");
            CCContentManager::sharedManager()->clearCache();
            load(sheet);
            check(frameOf("atr-paused-a")->getRectInPixels().origin.y == 16, "the game loads a frame while live reload is off");
            sheet = applied;
            save(sheet);
        });
        wait(80);
        once([] { atr::LiveReload::setEnabled(true); });
        expect("the version before that is applied again", [this] {
            return allShow() && frameOf("atr-paused-a")->getRectInPixels().origin.y == 4; });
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
        once([this] {
            check(old->getRectInPixels().equals(CCRect(0, 0, 8, 8)) && old->getTexture() == frameOf("atr-only-first")->getTexture(),
                "the frame object which the first sheet lost is unchanged");
            removeSprites(); old->release(); unload(first); unload(second);
        });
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
            // Image Plus multiplies by alpha in its own way, which rounds differently.
            int const allowed = Loader::get()->isModLoaded("prevter.imageplus") ? 1 : 0;
            int different = 0;
            for (std::size_t i = 0; i < native.size(); ++i) for (int shift = 0; shift < 32; shift += 8)
                different += std::abs(int(live.at(i) >> shift & 255) - int(native[i] >> shift & 255)) > allowed;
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
            // Looking up a name says nothing about sprites with another frame, or later ones.
            frameCache()->spriteFrameByName("atr-alias");
            m_sprites.push_back({&sheet, "atr-real-a", CCSprite::createWithSpriteFrame(frameOf("atr-real-a"))});
            addChild(m_sprites.back().sprite);
            frameCache()->spriteFrameByName("atr-alias");
        });
        wait(20);
        once([this] {
            m_sprites.push_back({&sheet, "atr-real-b", CCSprite::createWithSpriteFrame(frameOf("atr-real-b"))});
            addChild(m_sprites.back().sprite);
            sheet["atr-real-b"].aliases.clear();
            sheet["atr-real-a"].aliases = {"atr-alias"};
            sheet["atr-real-a"].y = 12;
            save(sheet);
        });
        expect("sprites which only have the same frame keep it when the name moves", [this] { return allShow() && shows(sprite, sheet["atr-real-a"]); });
        once([this] {
            sheet["atr-real-a"].aliases.clear();
            sheet["atr-real-b"].aliases = {"atr-alias"};
            save(sheet);
        });
        expect("and when it moves back", [this] { return allShow() && shows(sprite, sheet["atr-real-b"]); });
        once([this] {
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
        once([this] {
            sprite->removeFromParentAndCleanup(true);
            addSprite(sheet, "atr-real-a");
            // The alternative name now has a frame of its own, and an alias uses the name of a frame.
            sheet["atr-real-b"].aliases = {"atr-real-a"};
            sheet.frames.push_back({"atr-alias", 0x55EE88, 2, 22, 11, 9});
            save(sheet);
        });
        expect("an alternative name becomes a frame", [this] {
            return allShow() && frameOf("atr-alias") && shows(CCSprite::createWithSpriteFrameName("atr-alias"), sheet["atr-alias"]); });
        once([this] {
            auto const aliasOf = [](char const* name) { return frameCache()->m_pSpriteFramesAliases->objectForKey(name); };
            check(!aliasOf("atr-alias") && !aliasOf("atr-real-a"), "no alias has the name of a frame");
            sheet.frames.pop_back();
            sheet["atr-real-b"].aliases = {"atr-alias"};
            save(sheet);
        });
        expect("and an alternative name again", [] { return frameCache()->m_pSpriteFramesAliases->objectForKey("atr-alias") != nullptr; });
        once([this] {
            removeSprites();
            unload(sheet);
            atr::FrameTable::get().removeUnloaded();
            check(!frameCache()->m_pSpriteFramesAliases->objectForKey("atr-alias"), "it is gone when its sheet is unloaded");
        });
    }

    void aliasesOfOtherMods() {
        static Sheet sheet{"modalias", 32, 32, {{"atr-ma-a", 0x99BB11, 0, 0, 8, 8, false, 0, 0, {"atr-ma-alias"}}, {"atr-ma-b", 0x1199BB, 16, 0, 12, 8}}};
        static Sheet unknown{"maunknown", 16, 16, {{"atr-ma-taken", 0xBB1199, 2, 2, 7, 7}}};
        static CCSprite* sprite;
        once([this] {
            save(sheet);
            write(unknown.png(), pngBytes(unknown));
            loadLikeAnotherMod(sheet);
            loadLikeAnotherMod(unknown);
            addSprite(sheet, "atr-ma-a"); addSprite(unknown, "atr-ma-taken");
            sheet["atr-ma-a"].x = 4;
            save(sheet);
        });
        expect("another mod's sheet with an alias is edited", [this] { return allShow(); });
        once([this] {
            sprite = CCSprite::createWithSpriteFrameName("atr-ma-alias");
            addChild(sprite);
            sheet["atr-ma-a"].aliases.clear();
            // Nobody knows yet which sheet the second name belongs to.
            sheet["atr-ma-b"].aliases = {"atr-ma-alias", "atr-ma-taken"};
            save(sheet);
        });
        expect("a sprite follows the alias to another frame", [] { return shows(sprite, sheet["atr-ma-b"]); });
        once([] {
            check(!frameCache()->m_pSpriteFramesAliases->objectForKey("atr-ma-taken"), "an alias does not take the name of a frame");
            unknown["atr-ma-taken"].x = 5; unknown["atr-ma-taken"].y = 8;
            save(unknown);
        });
        expect("whose own sheet can still be edited", [this] { return allShow(); });
        once([this] { sprite->removeFromParentAndCleanup(true); removeSprites(); unload(sheet); unload(unknown); });
    }

    void unusualTextures() {
        // An odd width, so that rows of pixels end in the middle of eight bytes.
        static Sheet sheet{"settings", 33, 32, {{"atr-settings", 0x25A7E3, 0, 0, 15, 11}, {"atr-settings-too", 0xE3A725, 20, 4, 9, 9}}};
        static Sheet coarse{"coarse", 32, 32, {{"atr-coarse", 0x123457, 0, 0, 12, 12}, {"atr-coarse-too", 0x9A7B5D, 16, 16, 10, 10}}};
        static Sheet small{"mipmaps", 32, 32, {{"atr-mipmaps", 0x5D9A7B, 0, 0, 16, 16}}};
        constexpr GLenum kNames[] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_PIXELS};
        constexpr GLint kUnusual[] = {8, 7, 3, 5}, kUsual[] = {4, 0, 0, 0};
        once([=, this] {
            save(sheet); save(coarse); save(small);
            load(sheet); load(small);
            CCTexture2D::setDefaultAlphaPixelFormat(kCCTexture2DPixelFormat_RGBA4444);
            load(coarse);
            CCTexture2D::setDefaultAlphaPixelFormat(kCCTexture2DPixelFormat_RGBA8888);
            for (auto const loaded : {&sheet, &small}) for (auto const& frame : loaded->frames) addSprite(*loaded, frame.name);
            auto const texture = frameOf("atr-mipmaps")->getTexture();
            texture->generateMipmap();
            check(allShow() && texture->hasMipmaps() && frameOf("atr-coarse")->getTexture()->getPixelFormat() == kCCTexture2DPixelFormat_RGBA4444,
                "sheets with unusual textures are loaded");
            sheet["atr-settings"].color = 0xA7E325; coarse["atr-coarse"].color = 0x573412; small["atr-mipmaps"].color = 0x7B5D9A;
            save(sheet); save(coarse); save(small);
        });
        expect("their images are edited", [this] {
            return allShow() && pixelsOf(frameOf("atr-coarse")->getTexture()) == pixelsFor(coarse); });
        once([=] {
            check(frameOf("atr-coarse")->getTexture()->getPixelFormat() == kCCTexture2DPixelFormat_RGBA8888, "an image with fewer colors gets all of them");
            std::vector<Color> half(16 * 16);
            ccGLBindTexture2D(frameOf("atr-mipmaps")->getTexture()->getName());
            glGetTexImage(GL_TEXTURE_2D, 1, GL_RGBA, GL_UNSIGNED_BYTE, half.data());
            check((half[3 * 16 + 3] & 0xFFFFFF) == small["atr-mipmaps"].color, "the smaller versions of an image are updated too");

            // Cocos remembers some settings, so an upload must neither depend on them nor change them.
            auto const texture = frameOf("atr-settings")->getTexture();
            atr::DecodedImage image;
            atr::ImageDecoder decoder;
            sheet["atr-settings"].color = 0x31C95F;
            auto const decoded = decoder.decode(pngBytes(sheet), texture->hasPremultipliedAlpha(), 4096, image);
            GLint active = 0, activeAfter = 0, bound = 0, now[4]{};
            glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
            glActiveTexture(GL_TEXTURE1);
            for (int i = 0; i < 4; ++i) glPixelStorei(kNames[i], kUnusual[i]);
            auto const problem = atr::uploadTexture(texture, {image, {{0, 0, image.width, 5}, {0, 5, image.width, image.height - 5}}});
            for (int i = 0; i < 4; ++i) glGetIntegerv(kNames[i], &now[i]);
            for (int i = 0; i < 4; ++i) glPixelStorei(kNames[i], kUsual[i]);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &activeAfter);
            glActiveTexture(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
            glActiveTexture(active);
            check(decoded.status == atr::DecodeStatus::Ok && problem.empty() && allShow(), "an image is uploaded with unusual settings");
            check(std::ranges::equal(now, kUnusual), "the settings stay as they were");
            check(activeAfter == GL_TEXTURE1 && bound == static_cast<GLint>(frameOf("atr-mipmaps")->getTexture()->getName()),
                "and so does the bound texture");
            save(sheet);
        });
        once([this] { removeSprites(); for (auto const loaded : {&sheet, &coarse, &small}) unload(*loaded); });
    }

    void imagesWithAWrongName() {
        static Sheet sheet{"misnamed", 32, 32, {{"atr-misnamed", 0x6A3CB8, 0, 0, 16, 16}}};
        static Sheet edited = sheet;
        once([this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-misnamed");
            edited["atr-misnamed"].color = 0xB86A3C;
            auto pixels = pixelsFor(edited);
            auto const jpeg = root() / "misnamed.build.jpg";
            auto const image = new CCImage();
            image->initWithImageData(pixels.data(), static_cast<int>(pixels.size() * 4), CCImage::kFmtRawData, 32, 32, 8);
            image->saveToFile(slashes(jpeg).c_str(), true);
            image->release();
            std::string bytes;
            atr::FileVersion version;
            atr::readFile(jpeg, bytes, version);
            check(bytes.starts_with("\xFF\xD8"), "a JPEG is saved under the name of a PNG");
            write(sheet.png(), bytes);
        });
        wait(200);
        once([this] { check(allShow(), "an image which the game could not load is not shown"); save(edited); });
        expect("until it is a PNG", [] { return shownBy(CCSprite::createWithSpriteFrameName("atr-misnamed")).color == edited["atr-misnamed"].color; });
        once([this] { removeSprites(); unload(sheet); });
    }

    void sheetsThroughALink() {
        static Sheet sheet{"linked", 32, 32, {{"atr-linked", 0x4FA1D3, 0, 0, 12, 12}}};
        static auto const link = gameDirectory() / "atr-link";
        once([this] {
            save(sheet);
            // Creating other kinds of links needs special rights.
            auto command = L"cmd /c mklink /J \"" + link.native() + L"\" \"" + root().native() + L"\"";
            STARTUPINFOW startup{.cb = sizeof(startup)};
            PROCESS_INFORMATION process{};
            if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, false, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
                WaitForSingleObject(process.hProcess, 5000);
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
            }
            frameCache()->addSpriteFramesWithFile(slashes(link / (sheet.file() + ".plist")).c_str());
            addSprite(sheet, "atr-linked");
            check(allShow(), "a sheet is loaded through a link from outside of Resources");
            sheet["atr-linked"].x = 9;
            save(sheet);
        });
        expect("and follows its file", [this] { return allShow(); });
        once([this] {
            removeSprites(); unload(sheet);
            std::error_code error;
            fs::remove(link, error); // only the link
        });
    }

    static constexpr int kSize = 2048;
    std::vector<Color> m_pixels;
    CCTexture2D* m_texture = nullptr;
    Clock::time_point m_lastLargeEdit;

    static fs::path largeImage() { return root() / "large.png"; }
    void writePixels() {
        auto const image = new CCImage();
        image->initWithImageData(m_pixels.data(), static_cast<int>(m_pixels.size() * 4), CCImage::kFmtRawData, kSize, kSize, 8);
        image->saveToFile(slashes(largeImage()).c_str(), false);
        image->release();
        m_lastLargeEdit = Clock::now();
    }
    void expectPixels(std::string label) { expect(std::move(label), [this] { return pixelsOf(m_texture) == m_pixels; }); }

    void largeImages() {
        auto const path = largeImage();
        once([=, this] {
            m_pixels.resize(kSize * kSize);
            for (int i = 0; i < kSize * kSize; ++i) m_pixels[i] = 0xFF000000 | (i * 2654435761u >> 9);
            writePixels();
            m_texture = CCTextureCache::sharedTextureCache()->addImage(slashes(path).c_str(), false);
            check(m_texture && pixelsOf(m_texture) == m_pixels, "a 2048x2048 image is loaded");
            for (auto& pixel : m_pixels) pixel ^= 0x00FFFFFF;
            writePixels();
        });
        expectPixels("the first edit replaces the whole image");
        once([this] {
            atr::diagnostics::resetCounters();
            m_pixels[5 * kSize + 700] = 0xFF123456;
            m_pixels[2047 * kSize + 2047] = 0xFF654321;
            writePixels();
        });
        expectPixels("the next edit gives exactly the same result");
        once([this] {
            auto const& counters = atr::diagnostics::counters();
            check(counters.uploadedBytes == 2 * 64 * 64 * 4 && counters.stagedUploads == 1, fmt::format(
                "only the two changed tiles were uploaded ({} bytes)", counters.uploadedBytes));
            atr::diagnostics::resetCounters();
            for (int y = 0; y < kSize; ++y) if (y / 256 == 1 || y / 256 == 5)
                for (int x = 0; x < kSize; ++x) m_pixels[y * kSize + x] ^= 0x00F0F0F0;
            writePixels();
        });
        expectPixels("two large areas change");
        once([this] {
            auto const& counters = atr::diagnostics::counters();
            check(counters.uploadedBytes == 2 * 256 * kSize * 4 && counters.stagedUploads == 1, fmt::format(
                "only those were uploaded, by the worker ({} bytes)", counters.uploadedBytes));
        });
        once([this] { for (int i = 0; i < kSize * kSize; i += 3) m_pixels[i] ^= 0xFF; writePixels(); });
        expectPixels("a third edit which changes everything");
        once([=, this] {
            // The mod must not trust its record of a texture which the game loaded anew.
            CCTextureCache::sharedTextureCache()->removeTextureForKey(slashes(path).c_str());
            for (int i = 0; i < kSize * kSize; i += 5) m_pixels[i] ^= 0xFF00;
            writePixels();
        });
        wait(200);
        once([=, this] { m_texture = CCTextureCache::sharedTextureCache()->addImage(slashes(path).c_str(), false); m_pixels[0] = 0xFF010203; writePixels(); });
        expectPixels("an image which was unloaded and loaded again");
    }

    /** The memory shared with the GPU has been given back by now. */
    void largeImagesAfterAPause() {
        m_steps.push_back([this] { return elapsedMs(m_lastLargeEdit) > 12000; });
        once([this] {
            atr::diagnostics::resetCounters();
            for (int i = 704 * kSize; i < 1000 * kSize; ++i) m_pixels[i] ^= 0x00333333;
            writePixels();
        });
        expectPixels("a part of an image changes after a pause");
        once([this] {
            auto const& counters = atr::diagnostics::counters();
            check(counters.stagedUploads == 1 && !counters.stagingRequests, "it needs only one frame");
            for (auto& pixel : m_pixels) pixel ^= 0x000F0F0F;
            writePixels();
        });
        expectPixels("then everything changes");
        once([this] {
            auto const& counters = atr::diagnostics::counters();
            check(counters.stagedUploads == 2 && counters.stagingRequests == 1, "that needs more memory");
            CCTextureCache::sharedTextureCache()->removeTextureForKey(slashes(largeImage()).c_str());
            m_pixels = {};
        });
    }

    void imagesWhichKeepChanging() {
        static Sheet calm{"calm", 32, 32, {{"atr-calm-a", 0x66AA22, 0, 0, 12, 12}, {"atr-calm-b", 0x22AA66, 16, 0, 12, 12}}};
        static Sheet growing{"growing", 32, 32, {{"atr-growing-a", 0xAA2266, 0, 0, 12, 12}, {"atr-growing-b", 0x6622AA, 16, 0, 12, 12}}};
        static std::atomic<double> gap;
        once([this] {
            for (auto const sheet : {&calm, &growing}) {
                save(*sheet);
                load(*sheet);
                for (auto const& frame : sheet->frames) addSprite(*sheet, frame.name);
            }
        });
        wait(60);
        once([this] {
            std::vector<Sheet> versions{calm, growing};
            std::vector<std::string> images;
            for (int i = 1; i <= 8; ++i) {
                growing.width = 32 + i * 8;
                growing["atr-growing-a"].y = i;
                images.push_back(pngBytes(growing));
            }
            calm.width = 64;
            std::swap(calm["atr-calm-a"].x, calm["atr-calm-b"].x);
            versions.insert(versions.end(), {calm, growing});
            allowOnly(versions);
            // The plist only comes at the very end, together with the last image.
            startWriter([images, calmImage = pngBytes(calm), calmText = plistText(calm), text = plistText(growing)] {
                auto const start = Clock::now();
                auto saved = start;
                gap = 0;
                auto const next = [&] { gap = std::max(gap.load(), elapsedMs(saved)); saved = Clock::now(); };
                for (std::size_t i = 0; elapsedMs(start) < 1600; ++i) {
                    write(growing.png(), images[i % 7]);
                    next();
                    if (i == 4) { write(calm.png(), calmImage); write(calm.plist(), calmText); }
                    sleep(25);
                }
                write(growing.png(), images[7]);
                next();
                write(growing.plist(), text);
                next();
            });
        });
        expect("an image which is saved with new sizes all the time does not keep other edits waiting", [] { return shownNow(calm); }, 1000);
        expect("its last version is applied with its plist", [this] { return m_written && allShow(); }, 2500);
        // After such a pause, the image is right to stop waiting for a plist.
        once([this] { if (gap > 90) { line(fmt::format("NOTE the saves were up to {:.0f} ms apart", gap.load())); m_broken.clear(); } });
        neverBroken("no version in between was shown");
        once([this] { removeSprites(); unload(calm); unload(growing); });
    }

    void sheetsLoadedInTwoParts() {
        static Sheet pack, game;
        static CCSprite* alias;
        for (bool const byDictionary : {false, true}) {
            once([this, byDictionary] {
                pack = {"stack", 32, 32, {{"atr-stack-a", 0x50C0F0, 0, 0, 12, 10, false, 0, 0, {"atr-stack-alias"}}, {"atr-stack-b", 0xF050C0, 16, 0, 8, 8}}};
                game = {"stack-game", 32, 32, {{"atr-stack-b", 0x111199, 0, 0, 6, 6}, {"atr-stack-d", 0xC0F050, 16, 16, 10, 6}}};
                save(pack); save(game);
                g_stack = {&pack, &game};
                g_stackByDictionary = byDictionary;
                load(pack);
                g_stack.clear();
                addSprite(pack, "atr-stack-a"); addSprite(game, "atr-stack-d");
                // The game itself ignores aliases.
                alias = CCSprite::createWithSpriteFrameName(byDictionary ? "atr-stack-a" : "atr-stack-alias");
                addChild(alias);
                auto const atlas = atr::FrameTable::get().find(atr::fileKey(pack.plist()));
                check(allShow() && atlas && atlas->frames.size() == 2, byDictionary
                    ? "another mod loads two dictionaries for one sheet" : "another mod loads two sheets instead of one");
                auto const before = pack;
                pack.width = 64;
                pack["atr-stack-a"].x = 40; pack["atr-stack-a"].y = 12;
                pack["atr-stack-a"].aliases.clear();
                pack["atr-stack-b"] = {"atr-stack-c", 0x30F080, 0, 20, 9, 7, false, 0, 0, {"atr-stack-alias"}};
                allowOnly({before, pack, game});
                startWriter([image = pngBytes(pack), text = plistText(pack)] {
                    write(pack.png(), image); sleep(90); write(pack.plist(), text);
                });
            });
            expect("the first edit moves and renames frames", [this] {
                // The sheet below has the old name too, and gets it back once its own file was read.
                auto const old = frameOf("atr-stack-b");
                return allShow() && frameOf("atr-stack-c") && (!old || old->getTexture() == frameOf("atr-stack-d")->getTexture()); });
            neverBroken("no frame mixed the old and new layout, stacked sheets");
            once([this, byDictionary] {
                check(shows(alias, pack[byDictionary ? "atr-stack-a" : "atr-stack-c"]), "a sprite created by an alternative name follows it");
                alias->removeFromParentAndCleanup(true);
                game["atr-stack-d"].x = 4;
                save(game);
            });
            expect("the other sheet can be edited too", [this] { return allShow(); });
            once([this] {
                removeSprites();
                unload(pack); unload(game);
                atr::FrameTable::get().removeUnloaded();
            });
        }
    }

    void sheetsOfOtherMods() {
        static Sheet sheet{"loader", 32, 32, {{"atr-mod-a", 0x30A0E0, 0, 0, 12, 10}, {"atr-mod-b", 0xA0E030, 16, 0, 8, 8},
            {"atr-mod-c", 0xE030A0, 16, 16, 8, 8}, {"atr-mod-e", 0xA030E0, 24, 24, 8, 8}}};
        // A texture pack can have replaced single frames of a sheet.
        static Sheet pack{"pack", 16, 16, {{"atr-mod-c", 0x7070F0, 2, 2, 6, 6}}};
        // Nothing tells which plist these come from.
        static Sheet unknown{"unknown", 16, 16, {{"atr-mod-e", 0x70F070, 3, 1, 7, 9}}};
        once([this] {
            save(sheet); save(pack);
            write(unknown.png(), pngBytes(unknown));
            load(pack);
            loadLikeAnotherMod(unknown);
            loadLikeAnotherMod(sheet);
            addSprite(sheet, "atr-mod-a"); addSprite(sheet, "atr-mod-b"); addSprite(pack, "atr-mod-c"); addSprite(unknown, "atr-mod-e");
            check(allShow() && !atr::FrameTable::get().find(atr::fileKey(sheet.plist())), "another mod loads a sheet in its own way");
            sheet["atr-mod-a"].x = 2; sheet["atr-mod-a"].width = 7; sheet["atr-mod-a"].height = 6;
            write(sheet.plist(), plistText(sheet));
        });
        expect("its plist is followed", [this] { return allShow(); });
        once([this] {
            auto const before = sheet;
            sheet.width = 64;
            sheet["atr-mod-a"].x = 40; sheet["atr-mod-a"].y = 12;
            sheet["atr-mod-b"].x = 0; sheet["atr-mod-b"].y = 20;
            allowOnly({before, sheet, pack, unknown});
            startWriter([image = pngBytes(sheet), text = plistText(sheet)] {
                write(sheet.png(), image); sleep(90); write(sheet.plist(), text);
            });
        });
        expect("a larger image followed by its plist", [this] { return allShow(); });
        neverBroken("no frame mixed the old and new layout, sheet of another mod");
        once([this] {
            m_sprites[1].sprite->removeFromParentAndCleanup(true);
            m_sprites.erase(m_sprites.begin() + 1);
            sheet.frames.erase(sheet.frames.begin() + 1);
            save(sheet);
        });
        expect("a frame is removed from it", [this] { return allShow() && !frameOf("atr-mod-b"); });
        once([this] { sheet.frames.push_back({"atr-mod-b", 0x20F0F0, 30, 2, 9, 5}); save(sheet); });
        expect("and comes back", [] { return frameOf("atr-mod-b") != nullptr; });
        once([this] {
            addSprite(sheet, "atr-mod-b");
            check(allShow(), "the frames of the texture pack are left alone");
            removeSprites();
            unload(unknown); unload(sheet); unload(pack);
            atr::FrameTable::get().removeUnloaded();
            check(!atr::FrameTable::get().find(atr::fileKey(sheet.plist())), "the sheet of another mod can be unloaded");
            // Now the image comes first, while only the frames use the old texture.
            loadLikeAnotherMod(sheet);
            addSprite(sheet, "atr-mod-a");
            loadImageAgain(sheet);
            sheet["atr-mod-a"].color = 0x0F9F5F;
            write(sheet.png(), pngBytes(sheet));
        });
        expect("an image whose sheet was not known yet, with two textures", [this] { return allShow(); });
        once([this] {
            removeSprites();
            unload(sheet);
            loadLikeAnotherMod(sheet);
            addSprite(sheet, "atr-mod-a");
            // Cocos does this whenever a single frame is removed.
            frameCache()->m_pLoadedFileNames->clear();
            sheet["atr-mod-a"].height = 4;
            write(sheet.plist(), plistText(sheet));
        });
        expect("a sheet which Cocos has forgotten to have loaded", [this] { return allShow(); });
        once([this] { removeSprites(); unload(sheet); CCTextureCache::sharedTextureCache()->removeTextureForKey(slashes(sheet.png()).c_str()); });
    }

    void texturesWithFixedStorage() {
        static Sheet sheet{"fixed", 32, 32, {{"atr-fixed", 0x4060C0, 0, 0, 16, 12}}};
        static CCTexture2D* texture;
        static GLuint name;
        once([this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-fixed");
            texture = frameOf("atr-fixed")->getTexture();
            useFixedStorage(texture);
            name = texture->getName();
            check(allShow(), "a texture is replaced by one whose size is fixed");
            sheet["atr-fixed"].color = 0xC06040;
            save(sheet);
        });
        expect("it can be edited", [this] { return allShow() && texture->getName() == name; });
        for (int const size : {64, 24}) {
            once([this, size] {
                auto const before = sheet;
                sheet.width = sheet.height = size;
                sheet["atr-fixed"].x = size - 20; sheet["atr-fixed"].y = size - 14;
                allowOnly({before, sheet});
                save(sheet);
            });
            expect(fmt::format("and gets a new size, {}x{}", size, size), [this] { return allShow(); });
            neverBroken("no frame mixed the old and new layout, fixed storage");
            once([] {
                GLint binding = 0, filter = 0, wrap = 0;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
                glBindTexture(GL_TEXTURE_2D, texture->getName());
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &filter);
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, &wrap);
                float bias = 0, anisotropy = 0;
                glGetTexParameterfv(GL_TEXTURE_2D, kLodBias, &bias);
                glGetTexParameterfv(GL_TEXTURE_2D, kAnisotropy, &anisotropy);
                glBindTexture(GL_TEXTURE_2D, binding);
                check(filter == GL_NEAREST && wrap == GL_CLAMP_TO_EDGE && bias == -.25f && anisotropy == 4 && !glIsTexture(name), fmt::format(
                    "the replacement has the same settings and the old texture is gone ({:#x}, {:#x}, {}, {}, {})", filter, wrap, bias, anisotropy, name));
                // From here on it is an ordinary texture.
                name = 0;
            });
        }
        once([this] { removeSprites(); unload(sheet); });
    }

    void framesRemovedWhileShown() {
        static Sheet sheet{"shownlonger", 32, 32, {{"atr-dropped", 0x6699EE, 0, 0, 10, 10}, {"atr-rest", 0xEE9966, 16, 0, 8, 8}}};
        once([this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-dropped"); addSprite(sheet, "atr-rest");
            // Sprites do not keep their frame, so this deletes the object.
            frameCache()->removeSpriteFrameByName("atr-dropped");
            sheet["atr-dropped"].x = 4; sheet["atr-dropped"].y = 14; sheet["atr-dropped"].width = 13;
            save(sheet);
        });
        expect("a sprite whose frame object is gone follows an edit", [this] { return allShow(); });
        once([this] { sheet["atr-dropped"].y = 20; sheet["atr-dropped"].color = 0x2255CC; save(sheet); });
        expect("and the next one", [this] { return allShow(); });
        once([this] {
            removeSprites();
            frameCache()->removeSpriteFrameByName("atr-dropped");
            sheet["atr-rest"].y = 12; sheet["atr-dropped"].y = 0;
            save(sheet);
            addSprite(sheet, "atr-rest");
        });
        expect("an edit after nothing shows the removed frame", [this] { return allShow(); });
        once([this] {
            check(!frameOf("atr-dropped"), "a frame which the game removed stays removed");
            removeSprites();
            unload(sheet);
        });
    }

    void namesLeftByAnotherSheet() {
        static Sheet giver{"leavesname", 32, 32, {{"atr-left-rest", 0x88CC55, 0, 0, 8, 8}, {"atr-left", 0x5588CC, 16, 0, 9, 9}}};
        static Sheet taker{"takesname", 32, 32, {{"atr-left", 0xCC5588, 0, 0, 12, 7}}};
        static CCSpriteFrame* old;
        once([this] {
            save(giver); save(taker);
            load(giver);
            addSprite(giver, "atr-left-rest");
            // Like an animation does.
            old = frameOf("atr-left");
            old->retain();
            giver.frames.pop_back();
            giver["atr-left-rest"].x = 3;
            save(giver);
        });
        expect("an edit removes a frame which is still in use", [this] { return allShow() && !frameOf("atr-left"); });
        once([] {
            load(taker);
            check(frameOf("atr-left") && frameOf("atr-left") != old, "another sheet with that name is loaded");
            unload(taker);
            taker.frames.push_back({"atr-left-new", 0x55CC88, 16, 16, 6, 10});
            taker["atr-left"].y = 9;
            save(taker);
            giver["atr-left-rest"].y = 20;
            save(giver);
        });
        expect("the first sheet is edited again", [this] { return allShow(); });
        wait(150);
        once([this] {
            check(!frameOf("atr-left") && !frameOf("atr-left-new"), "an edit of the unloaded sheet adds nothing to the other one");
            load(taker);
            for (auto const& frame : taker.frames) addSprite(taker, frame.name);
            check(allShow(), "and it is right when it is loaded again");
            taker["atr-left"].x = 5; taker["atr-left-new"].color = 0xAA22DD;
            save(taker);
        });
        expect("both sheets follow their own files", [this] { return allShow(); });
        once([this] {
            check(old->getRect().size.width == 0, "the removed frame stays blank");
            old->release();
            removeSprites(); unload(giver); unload(taker);
        });
    }

    void blankSprites() {
        static Sheet sheet{"blank", 32, 32, {{"atr-blank-a", 0x99EE66, 0, 0, 10, 10}, {"atr-blank-b", 0x6699EE, 16, 0, 8, 8}}};
        static Frame const back{"atr-blank-a", 0xEE6699, 2, 14, 11, 9};
        auto const isBlank = [this] { return !frameOf("atr-blank-a") && m_sprites[0].sprite->getTextureRect().size.width == 0; };
        once([this] {
            save(sheet);
            load(sheet);
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
            sheet.frames.erase(sheet.frames.begin());
            save(sheet);
        });
        expect("a sprite whose frame is removed becomes blank", isBlank);
        once([] { sheet.frames.push_back(back); save(sheet); });
        expect("and shows the frame again when it comes back", [this] { return allShow(); });
        once([] { sheet.frames.pop_back(); save(sheet); });
        expect("the frame is removed once more", isBlank);
        once([this] {
            m_sprites[0].sprite->setDisplayFrame(frameOf("atr-blank-b"));
            m_sprites[0].frame = "atr-blank-b";
            sheet["atr-blank-b"].x = 4; sheet["atr-blank-b"].height = 12;
            save(sheet);
        });
        expect("a blank sprite which gets another frame follows that one", [this] { return allShow(); });
        once([this] { removeSprites(); unload(sheet); });
    }

    void oneImageForTwoPlists() {
        static Sheet image{"common", 48, 32, {{"atr-one", 0x1188EE, 0, 0, 8, 8}, {"atr-two", 0x88EE11, 12, 0, 8, 8}, {"atr-between", 0xEE1188, 24, 0, 8, 8}}};
        static Sheet const lists[] = {{"commonone"}, {"commontwo"}};
        // The image and both plists are saved at once, so one job applies them.
        auto const saveAll = [](int owner) {
            write(image.png(), pngBytes(image));
            for (int i : {0, 1}) {
                auto part = image;
                std::erase_if(part.frames, [&](Frame const& frame) { return frame.name == (i ? "atr-one" : "atr-two") || (frame.name == "atr-between" && i != owner); });
                write(lists[i].plist(), plistText(part));
            }
        };
        once([this, saveAll] {
            saveAll(0);
            for (auto const& list : lists) load(list);
            for (auto const& frame : image.frames) addSprite(image, frame.name);
            check(allShow(), "two plists describe one image");
        });
        for (int round = 0; round < 4; ++round) {
            once([saveAll, round] { image["atr-between"].x = 10 + round * 9; image["atr-between"].y = 12 + round; saveAll(round % 2 ? 0 : 1); });
            expect("a frame moves from one of them to the other", [this] { return allShow(); });
        }
        once([this] { removeSprites(); unload(image); });
    }

    void blendingWithAnotherImage() {
        static Sheet sheet{"blendold", 32, 16, {{"atr-glow-a", 0xF0F010, 0, 0, 8, 8}, {"atr-glow-b", 0x10F0F0, 12, 0, 8, 8}}};
        static Sheet next{"blendnew", 32, 32, {{"atr-glow-a", 0xF010F0, 4, 16, 9, 9}, {"atr-glow-b", 0xF0A050, 16, 16, 8, 8}}};
        static CCSprite *glow, *orphan;
        static bool modifies;
        constexpr ccBlendFunc kAdditive{GL_SRC_ALPHA, GL_ONE};
        auto const isAdditive = [=](ccBlendFunc const& blending) { return blending.src == kAdditive.src && blending.dst == kAdditive.dst; };
        once([=, this] {
            save(sheet);
            write(next.png(), pngBytes(next));
            load(sheet);
            auto const texture = frameOf("atr-glow-a")->getTexture();
            glow = addSprite(sheet, "atr-glow-a");
            glow->setBlendFunc(kAdditive);
            glow->setOpacityModifyRGB(!glow->isOpacityModifyRGB());
            modifies = glow->isOpacityModifyRGB();
            m_batch = CCSpriteBatchNode::createWithTexture(texture, 4);
            m_batch->setBlendFunc(kAdditive);
            addChild(m_batch);
            addSprite(sheet, "atr-glow-b", m_batch);
            check(allShow(), "sprites with additive blending");
            // Something still holds this one after its batch is gone.
            auto const batch = new CCSpriteBatchNode;
            batch->initWithTexture(texture, 4);
            orphan = CCSprite::createWithSpriteFrameName("atr-glow-b");
            orphan->retain();
            batch->addChild(orphan);
            batch->release();
            for (auto& watched : m_sprites) watched.sheet = &next;
            write(sheet.plist(), plistText(next));
        });
        expect("their sheet changes to another image", [this] { return allShow(); });
        once([=, this] {
            check(isAdditive(glow->getBlendFunc()) && isAdditive(m_batch->getBlendFunc()) && glow->isOpacityModifyRGB() == modifies,
                "the sprites keep their blending");
            auto const frame = frameOf("atr-glow-a");
            check(orphan->getTexture() != frame->getTexture() && !atr::SpriteTracker::get().prepareBatch(orphan, frame),
                "a sprite whose batch was deleted is kept away from it");
            orphan->m_pobBatchNode = nullptr;
            orphan->release();
            removeSprites();
            m_batch->removeFromParentAndCleanup(true);
            unload(sheet);
        });
    }

    void childrenInBatches() {
        static Sheet sheet{"family", 64, 32, {{"atr-parent", 0x336699, 0, 0, 12, 12}, {"atr-child", 0x996633, 16, 0, 6, 6}}};
        static CCSprite *edited, *fresh;
        static CCSpriteBatchNode* batches[2];
        auto const build = [this](int index) {
            auto& batch = batches[index];
            batch = CCSpriteBatchNode::createWithTexture(frameOf("atr-parent")->getTexture(), 4);
            addChild(batch);
            auto const parent = CCSprite::createWithSpriteFrameName("atr-parent");
            parent->setPosition(ccp(100, 100));
            batch->addChild(parent);
            auto const child = CCSprite::createWithSpriteFrameName("atr-child");
            parent->addChild(child);
            return child;
        };
        once([=] { save(sheet); load(sheet); edited = build(0); });
        wait(30);
        // The child has to move without having changed itself.
        once([] { sheet["atr-parent"].y = 2; sheet["atr-parent"].width = 14; sheet["atr-parent"].height = 28; save(sheet); });
        expect("a batched sprite with a child", [] { return shows(static_cast<CCSprite*>(edited->getParent()), sheet["atr-parent"]); });
        once([=] { fresh = build(1); });
        wait(30);
        once([this] {
            auto const &a = edited->m_sQuad.bl.vertices, &b = fresh->m_sQuad.bl.vertices;
            check(std::abs(a.x - b.x) < .01f && std::abs(a.y - b.y) < .01f, fmt::format(
                "the child moves along when the size of its parent changes ({},{} and {},{})", a.x, a.y, b.x, b.y));
            for (auto const batch : batches) batch->removeFromParentAndCleanup(true);
            unload(sheet);
        });
    }

    void batchesWithASecondTexture() {
        static Sheet sheet{"robot", 64, 32, {{"atr-robot-a", 0x5588BB, 0, 0, 12, 12}, {"atr-robot-b", 0xBB8855, 16, 0, 10, 10}}};
        once([this] {
            save(sheet);
            load(sheet);
            // Like the robot of a player whose icon was unloaded and loaded again.
            auto const texture = loadImageAgain(sheet);
            m_batch = CCSpriteBatchNode::createWithTexture(texture, 8);
            addChild(m_batch);
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name, m_batch);
            auto const whole = CCSprite::createWithTexture(texture);
            whole->setVisible(false);
            m_batch->addChild(whole);
            check(allShow() && m_batch->getTexture() != m_sprites[0].sprite->getTexture(), "a batch and its sprites have two textures of one image");
            sheet["atr-robot-a"].x = 30; sheet["atr-robot-a"].y = 14;
            sheet["atr-robot-b"].x = 2; sheet["atr-robot-b"].height = 7;
            save(sheet);
        });
        expect("the sprites follow an edit", [this] { return allShow(); });
        once([this] {
            check(pixelsOf(m_batch->getTexture()) == pixelsOf(m_sprites[0].sprite->getTexture()), "both textures have the new pixels");
            removeSprites();
            m_batch->removeFromParentAndCleanup(true);
            unload(sheet);
            CCTextureCache::sharedTextureCache()->removeTextureForKey(slashes(sheet.png()).c_str());
        });
    }

    void particlesFromASheet() {
        static Sheet sheet{"particles", 32, 32, {{"atr-particle", 0x77CC44, 0, 0, 8, 8}, {"atr-dust", 0xCC4477, 16, 0, 8, 8}}};
        static CCParticleSystemQuad* system;
        static std::vector<float> before;
        once([this] {
            save(sheet);
            load(sheet);
            system = particlesWith("atr-particle");
            system->setBlendFunc({GL_SRC_ALPHA, GL_ONE});
            addChild(system);
            before = coordinatesOf(system);
            sheet["atr-particle"].x = 6; sheet["atr-particle"].y = 18; sheet["atr-particle"].width = 12;
            save(sheet);
        });
        expect("particles follow the frame which they use", [] { return coordinatesOf(system) != before && showParticles(system, "atr-particle"); });
        once([] { sheet.width = 64; sheet.height = 128; before = {}; save(sheet); });
        expect("and stay on it in an image with another size", [] {
            return system->getTexture()->getPixelsHigh() == 128 && showParticles(system, "atr-particle"); });
        once([] {
            check(system->getBlendFunc().src == GL_SRC_ALPHA && system->getBlendFunc().dst == GL_ONE, "their blending stays the same");
            system->removeFromParentAndCleanup(true);
            unload(sheet);
        });
    }

    void imagesLoadedInTheBackground() {
        static Sheet sheet{"background", 32, 16, {{"atr-background", 0x446688, 0, 0, 32, 16}}};
        static CCTexture2D* texture;
        once([] { save(sheet); });
        wait(100);
        once([] {
            // Another thread has read the old file, but its texture appears after the save.
            auto const image = new CCImage;
            image->initWithImageFile(slashes(sheet.png()).c_str());
            texture = new CCTexture2D;
            texture->initWithImage(image);
            image->release();
            sheet["atr-background"].color = 0x886644;
            write(sheet.png(), pngBytes(sheet));
        });
        wait(300);
        once([] {
            CCTextureCache::sharedTextureCache()->m_pTextures->setObject(texture, slashes(sheet.png()));
            texture->release();
            check((pixelsOf(texture).at(0) & 0xFFFFFF) == 0x446688, "an image which was read before a save is used after it");
        });
        expect("it is brought up to date all the same", [] { return (pixelsOf(texture).at(0) & 0xFFFFFF) == 0x886644; }, 3000);
        once([] {
            CCTextureCache::sharedTextureCache()->removeTexture(texture);
            // The same again, but the game stops for longer than the mod usually waits.
            auto const image = new CCImage;
            image->initWithImageFile(slashes(sheet.png()).c_str());
            texture = new CCTexture2D;
            texture->initWithImage(image);
            image->release();
            sheet["atr-background"].color = 0x668844;
            write(sheet.png(), pngBytes(sheet));
            sleep(1700);
        });
        wait(50);
        once([] {
            CCTextureCache::sharedTextureCache()->m_pTextures->setObject(texture, slashes(sheet.png()));
            texture->release();
            check((pixelsOf(texture).at(0) & 0xFFFFFF) == 0x886644, "an image which was read before a long pause is used after it");
        });
        expect("it is brought up to date as well", [] { return (pixelsOf(texture).at(0) & 0xFFFFFF) == 0x668844; }, 3000);
        once([] { CCTextureCache::sharedTextureCache()->removeTexture(texture); });
    }

    void halvesWhichWaitForEachOther() {
        static Sheet sheet{"halves", 32, 32, {{"atr-half-a", 0x5511CC, 0, 0, 12, 12}, {"atr-half-b", 0x11CC55, 16, 0, 12, 12}}};
        once([this] {
            save(sheet);
            load(sheet);
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
            auto const before = sheet;
            std::swap(sheet["atr-half-a"].x, sheet["atr-half-b"].x);
            allowOnly({before, sheet});
            startWriter([image = pngBytes(sheet), text = plistText(sheet)] {
                write(sheet.png(), image);
                std::ofstream file(sheet.plist(), std::ios::binary | std::ios::trunc);
                file << text.substr(0, text.size() / 2) << std::flush;
                sleep(150);
                file << text.substr(text.size() / 2);
            });
        });
        expect("an image with the same size and a plist which is written slowly", [this] { return allShow(); });
        neverBroken("the image waits for its plist");
        once([this] {
            auto const before = sheet;
            std::swap(sheet["atr-half-a"].x, sheet["atr-half-b"].x);
            allowOnly({before, sheet});
            // The end is there, but some of the pixels are not right.
            auto bytes = pngBytes(sheet);
            bytes[bytes.size() / 2] ^= 0x55;
            write(sheet.png(), bytes);
            write(sheet.plist(), plistText(sheet));
        });
        wait(400);
        once([this] { check(!allShow(), "a damaged image keeps its plist waiting"); save(sheet); });
        expect("both are applied when the image is repaired", [this] { return allShow(); });
        neverBroken("the plist waits for its image");
        once([this] {
            auto const before = sheet;
            sheet.width = 64;
            sheet["atr-half-a"].x = 40; sheet["atr-half-a"].y = 10;
            allowOnly({before, sheet});
            write(sheet.png(), pngBytes(sheet));
            write(sheet.plist(), "<plist><dict><key>frames</key></nonsense>");
        });
        wait(700);
        once([this] { check(!allShow(), "a larger image waits for a broken plist"); write(sheet.plist(), plistText(sheet)); });
        expect("both are applied when the plist is repaired", [this] { return allShow(); });
        neverBroken("a broken plist never leaves the new image with the old layout");
        once([this] { removeSprites(); unload(sheet); });
    }

    void sheetsUnloadedDuringAnEdit() {
        static Sheet sheet{"leaving", 32, 32, {{"atr-leaving", 0x99AA33, 0, 0, 12, 12}}};
        once([] {
            save(sheet);
            load(sheet);
            sheet["atr-leaving"].x = 8;
            sheet.frames.push_back({"atr-leaving-new", 0x33AA99, 0, 16, 9, 9});
            write(sheet.plist(), plistText(sheet));
        });
        wait(20);
        once([] { check(isCached(sheet), "a sheet is unloaded during an edit"); unload(sheet); });
        wait(200);
        once([] {
            check(!frameOf("atr-leaving") && !frameOf("atr-leaving-new") && !isCached(sheet),
                "a sheet which the game unloads during an edit stays unloaded");
            unload(sheet);
        });
    }

    void imagesOnOtherComputers() {
        static Sheet sheet{"remote", 32, 32, {{"atr-remote", 0x7755AA, 0, 0, 10, 10}}};
        static HANDLE pipe;
        static auto const file = fmt::format("atr-remote-{}.png", GetCurrentProcessId());
        // Another computer would have to be reached over the network, and Windows
        // would sign in to it. A pipe has the same kind of path and notices visitors.
        auto const name = [](std::string const& image) {
            auto text = plistText(sheet);
            auto const own = "atr-scenarios/" + sheet.png().filename().string();
            return text.replace(text.find(own), own.size(), image);
        };
        auto const visited = [] {
            ConnectNamedPipe(pipe, nullptr);
            return GetLastError() != ERROR_PIPE_LISTENING;
        };
        once([=, this] {
            save(sheet);
            load(sheet);
            addSprite(sheet, "atr-remote");
            pipe = CreateNamedPipeA(("\\\\.\\pipe\\" + file).c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_NOWAIT, 1, 0, 0, 0, nullptr);
            check(pipe != INVALID_HANDLE_VALUE && !visited(), "a pipe which notices visitors");
            write(sheet.plist(), name("\\\\.\\pipe\\" + file));
        });
        wait(250);
        once([=] {
            check(!visited(), "an image name in a plist never leads to another computer");
            // An image with a new size compares the name in another place.
            auto larger = sheet;
            larger.width = 64;
            write(sheet.png(), pngBytes(larger));
            write(sheet.plist(), name("//./pipe/" + file));
        });
        wait(250);
        once([=] {
            check(!visited(), "nor when its image gets another size");
            sheet.width = 64;
            sheet["atr-remote"].x = 40;
            write(sheet.png(), pngBytes(sheet));
            write(sheet.plist(), name(slashes(sheet.png())));
        });
        expect("a complete path inside of Resources is fine", [this] { return allShow(); });
        once([this] {
            CloseHandle(pipe);
            removeSprites();
            unload(sheet);
        });
    }

    void framesBeyondTheirImage() {
        static Sheet sheet{"beyond", 32, 32, {{"atr-inside", 0xBBDD22, 0, 0, 10, 10}}};
        // Some texture packs have such frames, and the game does not mind.
        static Frame const beyond{"atr-beyond", 0, 20, 28, 8, 12};
        auto const saveBoth = [] { auto all = sheet; all.frames.push_back(beyond); write(sheet.png(), pngBytes(sheet)); write(sheet.plist(), plistText(all)); };
        once([=, this] {
            saveBoth();
            load(sheet);
            addSprite(sheet, "atr-inside");
            sheet["atr-inside"].x = 5;
            saveBoth();
        });
        expect("a sheet with a frame beyond its image can be edited", [this] { return allShow(); });
        once([=] { sheet.width = 40; sheet["atr-inside"].y = 12; saveBoth(); });
        expect("and gets a larger image", [this] { return allShow(); });
        once([] {
            auto all = sheet;
            sheet["atr-inside"].x = all["atr-inside"].x = 9;
            all.frames.push_back(beyond);
            write(root() / ("beyond-renamed" + qualitySuffix() + ".png"), pngBytes(sheet));
            write(sheet.plist(), plistText(all, "beyond-renamed"));
        });
        expect("and moves to an image with another name", [this] { return allShow(); });
        once([this] {
            removeSprites();
            unload(sheet);
            frameCache()->removeSpriteFrameByName("atr-beyond");
        });
    }

    void savesInUnusualOrder() {
        static Sheet sheet{"order", 32, 32, {{"atr-order-a", 0x3355EE, 0, 0, 12, 12}, {"atr-order-b", 0xEE5533, 16, 0, 12, 12}}};
        static std::atomic<double> gap;
        // Nothing about an image with the same size says that a plist will follow.
        auto const swap = [this](std::function<void(std::string const&, std::string const&)> writer) {
            once([=, this] {
                auto const before = sheet;
                std::swap(sheet["atr-order-a"].x, sheet["atr-order-b"].x);
                allowOnly({before, sheet});
                startWriter([=, image = pngBytes(sheet), text = plistText(sheet)] { writer(image, text); });
            });
            expect("two frames change places", [this] { return allShow(); });
        };
        once([this] {
            save(sheet);
            load(sheet);
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
        });
        wait(60);
        for (int round = 0; round < 4; ++round) {
            swap([](std::string const& image, std::string const& text) {
                auto const start = Clock::now();
                write(sheet.png(), image);
                while (elapsedMs(start) < 17) std::this_thread::yield();
                write(sheet.plist(), text);
                gap = elapsedMs(start);
            });
            // Windows can have let something else run in between.
            once([this] { if (gap > 25) m_broken.clear(); });
            neverBroken("a plist which is saved right after its image is applied together with it");
        }
        // Something which could not be used is still waiting when both are saved again.
        for (bool const imageFirst : {true, false}) for (int round = 0; round < 3; ++round) {
            once([=] {
                auto waiting = sheet;
                if (!imageFirst) { waiting.width ^= 96; write(sheet.png(), pngBytes(waiting)); }
                sheet.width = waiting.width;
                write(sheet.plist(), "<plist><dict><key>frames</key></nonsense>");
            });
            wait(500);
            swap([=](std::string const& image, std::string const& text) {
                auto const start = Clock::now();
                auto saved = start;
                gap = 0;
                auto const next = [&](fs::path const& path, std::string const& bytes) {
                    write(path, bytes);
                    gap = std::max(gap.load(), elapsedMs(saved));
                    saved = Clock::now();
                };
                imageFirst ? next(sheet.png(), image) : next(sheet.plist(), text);
                // Other files of the same export come in between.
                while (elapsedMs(start) < 80) { sleep(4); next(root() / "never-loaded.plist", "<plist>"); }
                imageFirst ? next(sheet.plist(), text) : next(sheet.png(), image);
            });
            once([this] { if (gap > 25) m_broken.clear(); });
            neverBroken(imageFirst ? "an image does not take a broken plist for its own" : "a plist does not take a waiting image for its own");
        }
        once([this] {
            auto const before = sheet;
            sheet.width ^= 96;
            std::swap(sheet["atr-order-a"].x, sheet["atr-order-b"].x);
            allowOnly({before, sheet});
            startWriter([old = plistText(before), image = pngBytes(sheet), text = plistText(sheet)] {
                auto start = Clock::now();
                write(sheet.plist(), old);
                while (elapsedMs(start) < 5) std::this_thread::yield();
                start = Clock::now();
                write(sheet.png(), image);
                while (elapsedMs(start) < 80) sleep(1);
                write(sheet.plist(), text);
                gap = elapsedMs(start);
            });
        });
        expect("two frames change places in a larger image", [this] { return allShow(); });
        once([this] { if (gap > 110) m_broken.clear(); });
        neverBroken("a larger image does not take an unchanged plist from just before for its own");
        swap([](std::string const& image, std::string const& text) {
            std::error_code error;
            fs::remove(sheet.plist(), error);
            write(sheet.png(), image);
            sleep(120);
            write(sheet.plist(), text);
        });
        neverBroken("an image waits for a plist which is deleted and written again");
        once([] {
            std::error_code error;
            fs::remove(sheet.plist(), error);
            sheet.width = 48;
            sheet["atr-order-a"].color = 0x33EE55;
            write(sheet.png(), pngBytes(sheet));
        });
        expect("but not for one which stays away", [this] { return allShow(); });
        once([this] {
            write(sheet.plist(), plistText(sheet));
            sheet["atr-order-b"].color = 0x9922AA;
            sheet["atr-order-b"].y = 14;
            save(sheet);
            startWriter([] { for (auto const start = Clock::now(); elapsedMs(start) < 1100; sleep(4)) write(root() / "never-loaded.plist", "<plist>"); });
        });
        expect("a sheet with both files saved does not wait for other files", [this] { return allShow(); }, 300);
        m_steps.push_back([this] { return m_written.load(); });
        once([this] { removeSprites(); unload(sheet); });
    }

    void copiesOfOneImage() {
        static Sheet sheet{"copies", 192, 64, {{"atr-copy-a", 0x226688, 0, 0, 60, 60}, {"atr-copy-b", 0x882266, 64, 0, 60, 60}, {"atr-copy-c", 0x668822, 128, 0, 60, 60}}};
        static CCTexture2D *first, *second;
        auto const both = [] { auto const wanted = pixelsFor(sheet); return pixelsOf(first) == wanted && pixelsOf(second) == wanted; };
        once([] {
            save(sheet);
            load(sheet);
            first = second = frameOf("atr-copy-a")->getTexture();
            sheet["atr-copy-a"].color = 0x44AACC;
            write(sheet.png(), pngBytes(sheet));
        });
        expect("an image with three areas is edited", both);
        once([] {
            auto const shown = sheet;
            sheet["atr-copy-b"].color = 0xCC44AA;
            write(sheet.png(), pngBytes(sheet));
            second = loadImageAgain(sheet);
            sheet = shown;
            sheet["atr-copy-c"].color = 0xAACC44;
            write(sheet.png(), pngBytes(sheet));
        });
        expect("a copy which the game loaded between two saves", both);
        once([] {
            check(first != second, "there are two copies");
            auto const shown = sheet;
            sheet["atr-copy-b"].color = 0xEE66CC;
            write(sheet.png(), pngBytes(sheet));
            auto const image = new CCImage;
            image->initWithImageFile(slashes(sheet.png()).c_str());
            // Without this, the game would use the same name again.
            auto const old = std::exchange(second->m_uName, 0);
            second->initWithImage(image);
            image->release();
            ccGLDeleteTexture(old);
            sheet = shown;
            sheet["atr-copy-c"].color = 0xCCEE66;
            write(sheet.png(), pngBytes(sheet));
        });
        expect("a texture which another mod filled again between two saves", both);
        once([] { unload(sheet); CCTextureCache::sharedTextureCache()->removeTexture(second); });
    }

    void imagesChosenByTheCaller() {
        static Sheet sheet{"caller", 32, 32, {{"atr-caller-a", 0xCC8800, 0, 0, 12, 12}, {"atr-caller-b", 0x0088CC, 16, 0, 12, 12}}};
        static auto const image = root() / ("a-caller" + qualitySuffix() + ".png");
        static bool byTexture;
        auto const loadBoth = [] {
            constexpr auto name = "atr-scenarios/a-caller.png";
            if (byTexture) frameCache()->addSpriteFramesWithFile(sheet.resource().c_str(), CCTextureCache::sharedTextureCache()->addImage(name, false));
            else frameCache()->addSpriteFramesWithFile(sheet.resource().c_str(), name);
        };
        for (bool const texture : {false, true}) {
            once([=, this] {
                byTexture = texture;
                // The plist names an image with other colors.
                write(sheet.png(), pngBytes({"", 32, 32, {}}));
                write(sheet.plist(), plistText(sheet));
                write(image, pngBytes(sheet));
                loadBoth();
                for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
                check(allShow(), byTexture ? "a sheet is loaded with a texture of its own" : "a sheet is loaded with another image than its plist names");
            });
            wait(60);
            once([this] {
                auto const before = sheet;
                std::swap(sheet["atr-caller-a"].x, sheet["atr-caller-b"].x);
                allowOnly({before, sheet});
                write(image, pngBytes(sheet));
                write(sheet.plist(), plistText(sheet));
            });
            expect("both files are edited", [this] { return allShow(); });
            neverBroken("the plist is applied together with the image on screen");
            once([=, this] {
                removeSprites();
                unload(sheet);
                loadBoth();
                for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
                check(allShow(), "the game loads the new version afterwards");
                removeSprites();
                unload(sheet);
            });
        }
    }

    void sheetsWhichGetAnotherImage() {
        static Sheet sheet{"mover", 32, 32, {{"atr-mover-a", 0x7711BB, 0, 0, 12, 12}, {"atr-mover-b", 0x11BB77, 16, 16, 12, 12}}};
        static Sheet other{"mover-other", 64, 64, {{"atr-mover-other", 0xBB7711, 0, 0, 10, 10}}};
        static auto const target = root() / ("mover-target" + qualitySuffix() + ".png");
        once([this] {
            save(sheet); save(other);
            load(sheet); load(other);
            for (auto const& frame : sheet.frames) addSprite(sheet, frame.name);
            addSprite(other, "atr-mover-other");
        });
        wait(60);
        once([this] {
            auto const before = sheet;
            sheet.width = sheet.height = 48;
            sheet["atr-mover-a"].x = 30; sheet["atr-mover-b"].y = 34;
            allowOnly({before, sheet, other});
            write(target, pngBytes(sheet));
            write(sheet.png(), pngBytes({"", 16, 16, {}}));
            write(sheet.plist(), plistText(sheet, "mover-target"));
        });
        expect("a sheet moves to another image while the old one becomes too small for it", [this] { return allShow(); });
        neverBroken("no frame mixed the two images");
        once([this] {
            auto const before = sheet;
            sheet.width = sheet.height = 24;
            sheet["atr-mover-a"].x = 0; sheet["atr-mover-b"].x = 12; sheet["atr-mover-b"].y = 12;
            allowOnly({before, sheet, other});
            write(target, pngBytes(sheet));
            write(sheet.plist(), plistText(sheet, "mover-missing"));
        });
        wait(300);
        once([this] {
            check(!allShow(), "a plist which names a missing image keeps the old one waiting");
            write(sheet.plist(), plistText(sheet, "mover-target"));
        });
        expect("both are applied once it names the right one", [this] { return allShow(); });
        neverBroken("the smaller image was not shown with the old layout");
        once([this] {
            auto const before = sheet;
            sheet["atr-mover-a"].x = 20; sheet["atr-mover-a"].y = 20; sheet["atr-mover-b"].x = 40; sheet["atr-mover-b"].y = 40;
            allowOnly({before, sheet, other});
            auto together = other;
            together.frames.append_range(sheet.frames);
            startWriter([image = pngBytes(together), text = plistText(sheet, other.name)] {
                write(other.png(), image.substr(0, image.size() / 2));
                write(sheet.plist(), text);
                sleep(150);
                write(other.png(), image);
            });
        });
        expect("a sheet moves to an image which is being saved", [this] { return allShow(); });
        neverBroken("it waits for the new version of that image");
        once([this] { removeSprites(); unload(sheet); unload(other); });
    }

    void namesOfNewFiles() {
        if (qualitySuffix().empty()) return;
        auto const lookUp = [] { return std::string(CCFileUtils::sharedFileUtils()->fullPathForFilename("atr-scenarios/quality.png", false)); };
        once([=] {
            write(root() / "quality.png", "x");
            check(lookUp().ends_with("quality.png"), "a file which only exists in low quality: "
                + std::filesystem::path(lookUp()).filename().string());
            write(root() / ("quality" + qualitySuffix() + ".png"), "x");
        });
        expect("the game finds a better version which is added later", [=] { return lookUp().ends_with(qualitySuffix() + ".png"); });
    }

    void editsWhichWereGivenUp() {
        static Sheet damaged{"late-image", 32, 32, {{"atr-late-a", 0x5599DD, 0, 0, 12, 12}, {"atr-late-b", 0xDD9955, 16, 0, 12, 12}}};
        static Sheet half{"late-plist", 32, 32, {{"atr-late-c", 0x99DD55, 0, 0, 12, 12}, {"atr-late-d", 0x9955DD, 16, 0, 12, 12}}};
        static Sheet moving{"late-move", 32, 32, {{"atr-late-e", 0x55DD99, 0, 0, 12, 12}, {"atr-late-f", 0xDD5599, 16, 0, 12, 12}}};
        // This one wants the image of the next, which is on screen, but damaged. It is tried first.
        static Sheet asking{"late-ask", 32, 32, {{"atr-late-g", 0x3B8F6D, 0, 0, 12, 12}}};
        static Sheet asked{"late-asked", 32, 32, {{"atr-late-h", 0x8F6D3B, 0, 0, 12, 12}}};
        static Sheet both;
        once([this] {
            for (auto const sheet : {&damaged, &half, &moving, &asking, &asked}) {
                save(*sheet);
                load(*sheet);
                for (auto const& frame : sheet->frames) addSprite(*sheet, frame.name);
            }
        });
        wait(60);
        once([this] {
            std::vector<Sheet> versions{damaged, half, moving};
            for (auto const sheet : {&damaged, &half, &moving}) std::swap(sheet->frames[0].x, sheet->frames[1].x);
            half.width = 64;
            versions.insert(versions.end(), {damaged, half, moving});
            allowOnly(versions);
            auto bytes = pngBytes(damaged);
            bytes[bytes.size() / 2] ^= 0x55;
            write(damaged.png(), bytes);
            write(damaged.plist(), plistText(damaged));
            write(half.png(), pngBytes(half));
            write(half.plist(), plistText(half).substr(0, 200));
            write(moving.plist(), plistText(moving, "late-target"));
            asking["atr-late-g"].x = 4; asking["atr-late-g"].y = 18;
            both = asked;
            both.frames.push_back(asking["atr-late-g"]);
            m_allowed.push_back(both);
            m_allowed.push_back(asking); // its old version
            m_allowed.back()["atr-late-g"].x = m_allowed.back()["atr-late-g"].y = 0;
            bytes = pngBytes(both);
            bytes[bytes.size() / 2] ^= 0x55;
            write(asked.png(), bytes);
            write(asking.plist(), plistText(asking, "late-asked"));
        });
        // After eight seconds, nothing is tried anymore until another file is saved.
        wait(8700);
        once([] {
            check(!shownNow(damaged) && !shownNow(half) && !shownNow(moving) && !shownNow(asking), "edits which cannot be applied stay away");
            // The first of these saves, because any other one would give all edits another chance.
            write(root() / ("late-target" + qualitySuffix() + ".png"), pngBytes(moving));
        });
        expect("a missing image appears after a long time", [] { return shownNow(moving); });
        once([] { write(damaged.png(), pngBytes(damaged)); });
        expect("a damaged image is repaired after a long time", [] { return shownNow(damaged); });
        once([] { write(half.plist(), plistText(half)); });
        expect("a plist is completed after a long time", [] { return shownNow(half); });
        once([] { write(asked.png(), pngBytes(both)); });
        expect("an image is repaired which another sheet has been waiting for", [this] { return allShow(); });
        neverBroken("no frame mixed the old and new layout in all that time");
        once([this] { removeSprites(); for (auto const sheet : {&damaged, &half, &moving, &asking, &asked}) unload(*sheet); });
    }

    void doubledResolution() {
        // The real mod answers for itself, and does not know this image.
        if (Loader::get()->isModLoaded("snix.extra_high_quality")) return;
        static Sheet sheet{"doubled", 64, 32, {{"atr-doubled", 0x8822BB, 0, 0, 20, 12, false, 2, -4}}, "-xuhd"};
        once([this] {
            save(sheet);
            load(sheet);
            auto const frame = frameOf("atr-doubled");
            g_doubled = frame->getTexture();
            // Extra High Quality also halves what the plist says while the sheet is loaded.
            frame->setRectInPixels(CCRect(0, 0, 10, 6));
            frame->setOffsetInPixels(CCPoint(1, -2));
            frame->setOriginalSizeInPixels(CCSize(10, 6));
            sheet["atr-doubled"].x = 40; sheet["atr-doubled"].height = 14;
            save(sheet);
        });
        expect("a sheet with doubled resolution is edited", [] { return frameOf("atr-doubled")->getRectInPixels().origin.x != 0; });
        once([] {
            auto const frame = frameOf("atr-doubled");
            check(frame->getRectInPixels().equals(CCRect(20, 0, 10, 7)) && frame->getOffsetInPixels().equals(CCPoint(1, -2))
                && frame->getOriginalSizeInPixels().equals(CCSize(10, 7)), "its frames get half the numbers of the plist");
            auto const& table = atr::FrameTable::get();
            auto const extent = table.extentOf(*atr::FrameTable::get().find(atr::fileKey(sheet.plist())));
            check(extent.equals(CCSize(60, 14)), fmt::format("they take up {}x{} pixels of the image", extent.width, extent.height));
            g_doubled = nullptr;
            unload(sheet);
        });
        // A texture pack can also double the image alone. Then the plist keeps its numbers.
        static Sheet single{"doubledimage", 64, 32, {{"atr-single", 0xBB2288, 0, 0, 20, 12, false, 2, -4}}};
        once([this] {
            write(single.png(), pngBytes({"", 128, 64, {}}));
            write(single.plist(), plistText(single));
            load(single);
            g_doubled = frameOf("atr-single")->getTexture();
            single["atr-single"].x = 40; single["atr-single"].height = 14;
            write(single.plist(), plistText(single));
        });
        expect("a sheet of which only the image has doubled resolution is edited", [] {
            auto const frame = frameOf("atr-single");
            return frame->getRectInPixels().equals(CCRect(40, 0, 20, 14)) && frame->getOffsetInPixels().equals(CCPoint(2, -4)); });
        once([] {
            single["atr-single"].x = 50;
            write(single.plist(), plistText(single));
        });
        wait(150);
        once([] {
            check(frameOf("atr-single")->getRectInPixels().origin.x == 40, "a frame beyond the doubled image is not applied");
            g_doubled = nullptr;
            unload(single);
        });
    }

    void batchesWhichKeepTheirImage() {
        static Sheet sheet{"keeper", 32, 16, {{"atr-keeper", 0x33AA66, 0, 0, 8, 8}}};
        static Sheet next{"keepernew", 32, 32, {{"atr-keeper", 0xAA3366, 4, 16, 9, 9}}};
        static CCSprite* other;
        auto const keepsOld = [this] { return allShow() && m_sprites[0].sprite->getTexture() == m_batch->getTexture(); };
        once([=, this] {
            save(sheet);
            write(next.png(), pngBytes(next));
            load(sheet);
            auto const texture = frameOf("atr-keeper")->getTexture();
            m_batch = CCSpriteBatchNode::createWithTexture(texture, 4);
            addChild(m_batch);
            addSprite(sheet, "atr-keeper", m_batch);
            // This one has nothing to do with the sheet, so the batch cannot get another image.
            other = CCSprite::createWithTexture(texture);
            m_batch->addChild(other);
            write(sheet.plist(), plistText(next));
        });
        expect("a sheet changes to another image", [] { return frameOf("atr-keeper")->getTexture()->getPixelsHigh() == 32; });
        once([=] {
            check(keepsOld(), "a sprite keeps the old picture if its batch must");
            next["atr-keeper"].x = 12;
            write(next.png(), pngBytes(next));
            write(sheet.plist(), plistText(next));
        });
        expect("the sheet is edited again", [] { return frameOf("atr-keeper")->getRectInPixels().origin.x == 12; });
        once([=, this] {
            check(keepsOld(), "the sprite still has the old picture");
            other->removeFromParentAndCleanup(true);
            m_sprites[0].sheet = &next;
            next["atr-keeper"].y = 20;
            write(next.png(), pngBytes(next));
            write(sheet.plist(), plistText(next));
        });
        expect("it changes as soon as the batch can", keepsOld);
        once([this] { removeSprites(); m_batch->removeFromParentAndCleanup(true); unload(sheet); });
    }

    void batchesWithBlankSprites() {
        static Sheet sheet{"vanish", 32, 16, {{"atr-vanish-a", 0xD35F9B, 0, 0, 8, 8}, {"atr-vanish-b", 0x9BD35F, 12, 0, 8, 8}}};
        static Sheet next{"vanishnew", 32, 32, {{"atr-vanish-b", 0x5F9BD3, 4, 16, 9, 9}}};
        static CCSprite *blank, *last;
        once([this] {
            save(sheet);
            write(next.png(), pngBytes(next));
            load(sheet);
            auto const texture = frameOf("atr-vanish-a")->getTexture();
            CCSprite* sprites[2];
            for (auto& sprite : sprites) {
                auto const batch = CCSpriteBatchNode::createWithTexture(texture, 4);
                addChild(batch);
                sprite = CCSprite::createWithSpriteFrameName("atr-vanish-a");
                batch->addChild(sprite);
            }
            blank = sprites[0];
            last = sprites[1];
            m_batch = blank->m_pobBatchNode;
            addSprite(sheet, "atr-vanish-b", m_batch);
            sheet.frames.erase(sheet.frames.begin());
            save(sheet);
        });
        expect("a frame is removed from two batches", [] { return isEmpty(blank) && isEmpty(last); });
        once([this] { m_sprites[0].sheet = &next; write(sheet.plist(), plistText(next)); });
        expect("a blank sprite does not keep its batch from getting another image", [this] {
            return allShow() && m_batch->getTexture() == frameOf("atr-vanish-b")->getTexture(); });
        once([this] {
            auto const batch = last->m_pobBatchNode;
            check(batch->getTexture() != m_batch->getTexture(), "a batch with nothing but a blank sprite has no use for it yet");
            last->setDisplayFrame(frameOf("atr-vanish-b"));
            check(batch->getTexture() == m_batch->getTexture() && shows(last, next["atr-vanish-b"]), "it gets it when the game shows a frame again");
            removeSprites();
            batch->removeFromParentAndCleanup(true);
            m_batch->removeFromParentAndCleanup(true);
            unload(next);
        });
    }

    void packsWithPartOfASheet() {
        static auto const folder = gameDirectory() / "atr-pack";
        static Sheet pack{"layers", 32, 32, {{"atr-layer-a", 0x66CC33, 0, 0, 10, 10}}, "", folder / "atr-scenarios"};
        static Sheet game{"layers", 32, 32, {{"atr-layer-a", 0x222266, 0, 0, 8, 8}, {"atr-layer-b", 0xCC3366, 12, 0, 10, 10}}};
        static decltype(CCFileUtils::m_searchPathArray) paths;
        once([this] {
            fs::create_directories(pack.folder);
            save(pack); save(game);
            auto const files = CCFileUtils::sharedFileUtils();
            paths = files->m_searchPathArray;
            files->addPriorityPath(slashes(folder).c_str());
            files->purgeCachedEntries();
            g_stack = {&pack, &game};
            g_stackByDictionary = false;
            load(game);
            g_stack.clear();
            addSprite(pack, "atr-layer-a"); addSprite(game, "atr-layer-b");
            check(allShow() && atr::resolveResource(game.resource(), false) == pack.plist().lexically_normal(), "a texture pack replaces part of a sheet");
            game["atr-layer-b"].x = 14; game["atr-layer-b"].width = 6;
            write(game.plist(), plistText(game));
        });
        expect("the plist of the rest is edited", [this] { return allShow(); });
        once([this] {
            auto const before = game;
            game.width = 48;
            game["atr-layer-b"].x = 34; game["atr-layer-b"].y = 14;
            allowOnly({pack, before, game});
            m_allowed[1].frames.erase(m_allowed[1].frames.begin());
            m_allowed[2].frames.erase(m_allowed[2].frames.begin());
            save(game);
        });
        expect("its image gets a new size", [this] { return allShow(); });
        neverBroken("no frame mixed the old and new layout below a texture pack");
        once([this] {
            removeSprites();
            unload(pack); unload(game);
            auto const files = CCFileUtils::sharedFileUtils();
            // removeSearchPath() damages the memory if it does not find the path.
            files->m_searchPathArray = paths;
            files->purgeCachedEntries();
            check(atr::resolveResource(game.resource(), false) == game.plist().lexically_normal(), "the texture pack is removed");
            std::error_code error;
            fs::remove_all(folder, error);
        });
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
        spritesChangedByTheGame();
        framesWhichOutliveTheirSheet();
        namesInTwoPlistsOfAnImage();
        sheetsWithoutFrames();
        sheetsLoadedWhileSwitchedOff();
        framesAddedByEdits();
        framesWhichChangeSheets();
        namesReplacedInTheCache();
        twoKindsOfAlpha();
        deathsOnOtherThreads();
        aliases();
        aliasesOfOtherMods();
        sheetsThroughALink();
        sheetsLoadedInTwoParts();
        sheetsOfOtherMods();
        texturesWithFixedStorage();
        unusualTextures();
        imagesWithAWrongName();
        framesRemovedWhileShown();
        namesLeftByAnotherSheet();
        blankSprites();
        oneImageForTwoPlists();
        blendingWithAnotherImage();
        childrenInBatches();
        batchesWithASecondTexture();
        batchesWhichKeepTheirImage();
        batchesWithBlankSprites();
        packsWithPartOfASheet();
        particlesFromASheet();
        imagesLoadedInTheBackground();
        halvesWhichWaitForEachOther();
        sheetsUnloadedDuringAnEdit();
        imagesOnOtherComputers();
        framesBeyondTheirImage();
        savesInUnusualOrder();
        copiesOfOneImage();
        imagesChosenByTheCaller();
        sheetsWhichGetAnotherImage();
        namesOfNewFiles();
        doubledResolution();
        translucentPixels();
        savesDuringReloads();
        largeImages();
        manySprites();
        imagesWhichKeepChanging();
        editsWhichWereGivenUp();
        largeImagesAfterAPause();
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
