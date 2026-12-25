#ifdef ATR_RUNTIME_TESTS

// Opt-in measurements, not assertions of speed. This file deliberately depends
// on nothing but a few diagnostics counters, so that the same benchmark can be
// compiled into other revisions of the mod and compared.

#include <Windows.h>
#include <Psapi.h>

#include <Geode/Geode.hpp>
#include <Geode/cocos/platform/CCGL.h>
#include <Geode/cocos/platform/CCImage.h>
#include <Geode/modify/MenuLayer.hpp>

#include "../src/ReloadDiagnostics.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

using namespace geode::prelude;

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

bool g_started = false, g_finished = false;
int g_failures = 0;

fs::path gameDirectory() { return fs::absolute(fs::path(dirs::getGameDir().native())); }

/** Written line by line, so that a run which stops halfway shows where. */
void line(std::string const& text) {
    static std::ofstream report = [] {
        auto const output = gameDirectory().parent_path() / "runtime-results";
        std::error_code error;
        fs::create_directories(output, error);
        return std::ofstream(output / "benchmark.txt", std::ios::binary | std::ios::trunc);
    }();
    log::info("[benchmark] {}", text);
    report << text << std::endl;
}
void check(bool condition, std::string const& text) {
    if (!condition) ++g_failures;
    line((condition ? "PASS " : "FAIL ") + text);
}
double elapsedMs(Clock::time_point since) {
    return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
}
double quantile(std::vector<double> values, double at) {
    if (values.empty()) return 0;
    std::ranges::sort(values);
    return values[std::min(values.size() - 1, static_cast<std::size_t>(values.size() * at))];
}
double largest(std::vector<double> const& values) { return quantile(values, 1); }

fs::path resources() { return gameDirectory() / "Resources"; }
fs::path fixtures() { return gameDirectory() / "atr-bench"; }
std::string text(fs::path const& path) {
    auto result = utils::string::wideToUtf8(path.native());
    std::ranges::replace(result, '\\', '/');
    return result;
}
bool isIsolated() {
    auto const save = fs::path(dirs::getSaveDir().native()).filename().string();
    return gameDirectory().filename() == "runtime" && _stricmp(save.c_str(), "AutoTextureReloaderTest") == 0;
}

/** Older revisions keep discovering resources in the background for a while. */
template <class Counters>
bool isBusy(Counters const& counters) {
    if constexpr (requires { counters.inventoryBusy; }) return counters.inventoryBusy;
    else return false;
}

double privateMegabytes() {
    PROCESS_MEMORY_COUNTERS_EX memory{};
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
    return memory.PrivateUsage / 1048576.0;
}
double processAgeMs() {
    FILETIME created, unused, now;
    GetProcessTimes(GetCurrentProcess(), &created, &unused, &unused, &unused);
    GetSystemTimePreciseAsFileTime(&now);
    auto const ticks = [](FILETIME time) { return std::uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime; };
    return (ticks(now) - ticks(created)) / 1e4;
}

void finish() {
    if (std::exchange(g_finished, true)) return;
    std::error_code error;
    line(g_failures ? "RESULT FAIL" : "RESULT PASS");
    for (auto const& entry : fs::directory_iterator(resources(), error))
        if (entry.path().filename().string().starts_with("atrbench")) fs::remove(entry.path(), error);
    fs::remove_all(fixtures(), error);
    CCDirector::sharedDirector()->end();
}

// ---- Fixtures --------------------------------------------------------------

struct Pixels {
    int width = 0, height = 0;
    std::vector<unsigned char> data;
};
bool loadPixels(fs::path const& path, Pixels& output) {
    auto const image = new CCImage();
    auto const ok = image->initWithImageFile(text(path).c_str()) && image->hasAlpha();
    if (ok) {
        output.width = image->getWidth();
        output.height = image->getHeight();
        output.data.assign(image->getData(), image->getData() + std::size_t(output.width) * output.height * 4);
    }
    image->release();
    return ok;
}
bool savePixels(fs::path const& path, Pixels& pixels) {
    auto const image = new CCImage();
    auto const ok = image->initWithImageData(pixels.data.data(), static_cast<int>(pixels.data.size()),
        CCImage::kFmtRawData, pixels.width, pixels.height, 8) && image->saveToFile(text(path).c_str(), false);
    image->release();
    return ok;
}
std::string readText(fs::path const& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}
void writeText(fs::path const& path, std::string const& value) {
    std::ofstream(path, std::ios::binary | std::ios::trunc).write(value.data(), static_cast<std::streamsize>(value.size()));
}

struct Sheet {
    std::string source;       // native sheet without extension
    std::string name;         // its copy without extension
    std::string prefix;       // of the copy's frame names
    CCTexture2D* texture = nullptr;
    std::vector<std::string> frames;

    fs::path live(char const* extension) const { return resources() / (name + extension); }
    fs::path variant(std::string const& kind) const { return fixtures() / (name + "." + kind); }
};

Sheet g_large{"GJ_GameSheet03-uhd", "atrbenchA-uhd", "atrA_"};
Sheet g_dense{"PixelSheet_01-uhd", "atrbenchB-uhd", "atrB_"};

bool prepare(Sheet& sheet) {
    Pixels pixels;
    if (!loadPixels(resources() / (sheet.source + ".png"), pixels)) return false;
    auto const row = std::size_t(pixels.width) * 4;
    if (!savePixels(sheet.variant("base.png"), pixels)) return false;
    fs::copy_file(sheet.variant("base.png"), sheet.live(".png"), fs::copy_options::overwrite_existing);

    auto small = pixels;
    for (int y = 64; y < 96; ++y) for (int x = 64; x < 96; ++x) for (int c = 0; c < 4; ++c)
        small.data[y * row + x * 4 + c] = c == 3 ? 255 : 200;
    if (!savePixels(sheet.variant("small.png"), small)) return false;

    auto full = pixels;
    for (std::size_t i = 0; i < full.data.size(); i += 4) full.data[i] = 255 - full.data[i];
    if (!savePixels(sheet.variant("full.png"), full)) return false;

    if (pixels.height <= 4000) {
        Pixels resized{pixels.width, pixels.height + 128, pixels.data};
        resized.data.resize(std::size_t(resized.width) * resized.height * 4);
        if (!savePixels(sheet.variant("resized.png"), resized)) return false;
    }

    auto const plist = readText(resources() / (sheet.source + ".plist"));
    std::string base, moved;
    std::size_t at = 0;
    // Rename every frame, and make versions with one or all offsets changed.
    for (std::size_t open; (open = plist.find('<', at)) != plist.npos;) {
        auto const rest = std::string_view(plist).substr(open);
        std::size_t end;
        std::string normal, changed;
        if (rest.starts_with("<key>") && (end = rest.find("</key>")) != rest.npos && rest.substr(0, end).ends_with(".png")) {
            auto const name = sheet.prefix + std::string(rest.substr(5, end - 5));
            sheet.frames.push_back(name);
            normal = changed = "<key>" + name;
        } else if (rest.starts_with("<key>spriteOffset</key>")) {
            auto const value = rest.find("<string>{");
            end = rest.find("}</string>", value);
            normal = rest.substr(0, end);
            changed = std::string(rest.substr(0, value)) + "<string>{7,9";
        } else {
            end = 1;
            normal = changed = "<";
        }
        base.append(plist, at, open - at);
        moved.append(plist, at, open - at);
        base += normal;
        moved += changed;
        at = open + end;
    }
    base.append(plist, at);
    moved.append(plist, at);
    auto const imageName = [&](std::string& value) {
        auto const from = sheet.source + ".png", to = sheet.name + ".png";
        for (std::size_t found = 0; (found = value.find(from, found)) != value.npos; found += to.size())
            value.replace(found, from.size(), to);
    };
    // The single change: the first offset of the base version.
    auto one = base;
    auto const value = one.find("<string>{", one.find("<key>spriteOffset</key>"));
    one.replace(value, one.find("}</string>", value) - value, "<string>{7,9");
    for (auto const& [kind, contents] : {std::pair{"base.plist", &base}, {"small.plist", &one}, {"moved.plist", &moved}}) {
        imageName(*contents);
        writeText(sheet.variant(kind), *contents);
    }
    writeText(sheet.live(".plist"), base);
    line(fmt::format("NOTE fixture {}: {}x{}, {} frames", sheet.source, pixels.width, pixels.height, sheet.frames.size()));
    return !sheet.frames.empty();
}

bool load(Sheet& sheet) {
    sheet.texture = CCTextureCache::sharedTextureCache()->addImage(text(sheet.live(".png")).c_str(), false);
    if (!sheet.texture) return false;
    CCSpriteFrameCache::sharedSpriteFrameCache()->addSpriteFramesWithFile(text(sheet.live(".plist")).c_str(), sheet.texture);
    return CCSpriteFrameCache::sharedSpriteFrameCache()->spriteFrameByName(sheet.frames.front().c_str());
}

struct DestructionMarker final : CCObject {
    static inline std::size_t alive = 0;
    DestructionMarker() { ++alive; }
    ~DestructionMarker() override { --alive; }
};

// ---- Measurements ----------------------------------------------------------

class BenchmarkProbe final : public CCLayer {
public:
    static CCScene* scene() {
        // An empty scene: the menu loads icons for its moving background.
        auto const scene = CCScene::create();
        auto const probe = new BenchmarkProbe();
        probe->init();
        probe->buildSteps();
        // Selectors run in the order they were scheduled, so each sample sees
        // a finished reload tick.
        probe->schedule(schedule_selector(BenchmarkProbe::sample));
        scene->addChild(probe);
        probe->release();
        return scene;
    }

private:
    std::vector<std::function<bool()>> m_steps;
    std::size_t m_step = 0;
    Clock::time_point m_since = Clock::now(), m_lastFrame = Clock::now();
    double m_lastTotal = 0;
    std::vector<double> m_ticks, m_frames;
    std::vector<CCSprite*> m_sprites;

    void step(std::function<bool()> body) { m_steps.push_back(std::move(body)); }
    void once(std::function<void()> body) { step([body = std::move(body)] { body(); return true; }); }

    void beginWindow() {
        atr::diagnostics::resetCounters();
        m_lastTotal = 0;
        m_ticks.clear();
        m_frames.clear();
        m_since = Clock::now();
    }
    void wait(double ms) {
        step([ms, start = Clock::time_point{}]() mutable {
            if (start == Clock::time_point{}) start = Clock::now();
            return elapsedMs(start) >= ms && !isBusy(atr::diagnostics::counters());
        });
    }
    void idle(std::string label) {
        once([this] { beginWindow(); });
        step([this, label] {
            if (elapsedMs(m_since) < 4000) return false;
            double sum = 0;
            for (auto const value : m_ticks) sum += value;
            line(fmt::format("IDLE {}: ticks={}, average-us={:.3f}, median-us={:.3f}, max-us={:.1f}",
                label, m_ticks.size(), sum / std::max<std::size_t>(1, m_ticks.size()) * 1000,
                quantile(m_ticks, .5) * 1000, largest(m_ticks) * 1000));
            return true;
        });
    }

    struct Swap { fs::path variant, target; };
    /** Save files by renaming, as most editors do, and time until the new version was presented. */
    void edit(std::string label, std::vector<Swap> swaps, unsigned uploads, unsigned commits) {
        once([swaps] {
            for (auto const& swap : swaps)
                fs::copy_file(swap.variant, swap.variant.string() + ".stage", fs::copy_options::overwrite_existing);
        });
        wait(250);
        once([this, swaps] {
            beginWindow();
            for (auto const& swap : swaps)
                if (!MoveFileExW(fs::path(swap.variant.string() + ".stage").c_str(), swap.target.c_str(), MOVEFILE_REPLACE_EXISTING))
                    check(false, "replaced " + text(swap.target));
        });
        step([this, label, uploads, commits, applied = false, latency = 0.0]() mutable {
            auto const& counters = atr::diagnostics::counters();
            if (latency == 0.0) {
                // A change is on screen when the frame after it begins.
                if (applied) latency = elapsedMs(m_since);
                applied = counters.imageUploads >= uploads && counters.atlasCommits >= commits;
                if (elapsedMs(m_since) < 15000) return false;
                check(false, label + " was applied");
                return true;
            }
            if (elapsedMs(m_since) < latency + 250) return false;
            line(fmt::format("EDIT {}: latency-ms={:.1f}, worst-tick-ms={:.3f}, worst-frame-ms={:.2f}, median-frame-ms={:.2f}, "
                "uploads={}, commits={}", label, latency, largest(m_ticks), largest(m_frames), quantile(m_frames, .5),
                counters.imageUploads, counters.atlasCommits));
            return true;
        });
    }

    void measure(std::string const& label, int operations, std::function<void()> const& prepare,
        std::function<void()> const& body, std::function<void()> const& clean = {}) {
        std::vector<double> runs;
        for (int i = 0; i < 9; ++i) {
            if (prepare) prepare();
            auto const start = Clock::now();
            body();
            runs.push_back(elapsedMs(start) * 1e6 / operations);
            if (clean) clean();
        }
        line(fmt::format("HOOK {}: ns-per-op={:.1f} (best {:.1f})", label, quantile(runs, .5), quantile(runs, 0)));
    }
    static void setHooks(bool enabled) {
        for (auto* const hook : Mod::get()->getHooks()) {
            // Everything that runs per sprite, frame or node, but not the menu.
            auto const name = std::string(hook->getDisplayName());
            if (!name.contains("CCSprite") && !name.contains("CCNode")) continue;
            // A hook which the mod has not needed so far stays off.
            static std::vector<Hook*> disabled;
            if (!enabled && hook->isEnabled()) { (void)hook->disable(); disabled.push_back(hook); }
            else if (enabled && std::erase(disabled, hook)) (void)hook->enable();
        }
    }
    void microbenchmarks(std::string const& mode) {
        constexpr int kSprites = 4000, kCalls = 100'000;
        auto& sheet = g_large;
        auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
        auto const a = cache->spriteFrameByName(sheet.frames[0].c_str());
        auto const b = cache->spriteFrameByName(sheet.frames[1].c_str());
        std::vector<CCSprite*> sprites(kSprites);
        auto const create = [&] {
            for (int i = 0; i < kSprites; ++i) {
                sprites[i] = CCSprite::createWithSpriteFrameName(sheet.frames[i % sheet.frames.size()].c_str());
                sprites[i]->retain();
            }
        };
        auto const drain = [] {
            CCPoolManager::sharedPoolManager()->pop();
            CCPoolManager::sharedPoolManager()->push();
        };
        auto const destroy = [&] { for (auto const sprite : sprites) sprite->release(); };
        measure(mode + " create sprite by frame name", kSprites, {}, create, [&] { drain(); destroy(); });
        measure(mode + " destroy sprite", kSprites, [&] { create(); drain(); }, destroy);
        auto const sprite = CCSprite::createWithSpriteFrame(a);
        sprite->retain();
        measure(mode + " setDisplayFrame", kCalls, {}, [&] {
            for (int i = 0; i < kCalls; ++i) sprite->setDisplayFrame(i & 1 ? a : b);
        });
        measure(mode + " setTextureRect (1 argument)", kCalls, {}, [&] {
            for (int i = 0; i < kCalls; ++i) sprite->setTextureRect(CCRectMake(0, 0, float(8 + (i & 7)), 8));
        });
        measure(mode + " spriteFrameByName", kCalls, {}, [&] {
            for (int i = 0; i < kCalls; ++i) (void)cache->spriteFrameByName(sheet.frames[i % sheet.frames.size()].c_str());
        });
        sprite->release();
        // Icons are loaded like this whenever a list of players is shown.
        auto const icon = CCTextureCache::sharedTextureCache()->addImage("icons/player_01-uhd.png", false);
        if (icon) measure(mode + " load icon sheet", 20, {}, [&] {
            for (int i = 0; i < 20; ++i) {
                cache->addSpriteFramesWithFile("icons/player_01-uhd.plist", icon);
                cache->removeSpriteFramesFromTexture(icon);
            }
        });
        drain();
    }

    /** Lists of players and the icon garage load hundreds of these, one after another. */
    void loadIconSheets(std::string const& mode) {
        auto const icon = CCTextureCache::sharedTextureCache()->addImage("icons/player_01-uhd.png", false);
        if (!icon) return;
        auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
        std::vector<std::string> sheets;
        for (auto const& entry : fs::directory_iterator(resources() / "icons")) {
            auto const name = entry.path().filename().string();
            if (sheets.size() < 1000 && name.ends_with("-uhd.plist")) sheets.push_back("icons/" + name);
        }
        for (int i = 0; i < 3; ++i) {
            auto const start = Clock::now();
            for (auto const& sheet : sheets) cache->addSpriteFramesWithFile(sheet.c_str(), icon);
            line(fmt::format("LOAD {} {} different icon sheets: main-thread-ms={:.1f}", mode, sheets.size(), elapsedMs(start)));
            cache->removeSpriteFramesFromTexture(icon);
        }
    }

    void buildSteps() {
        wait(2000);
        once([] {
            line(fmt::format("NOTE menu reached after {:.0f} ms, private memory {:.0f} MiB", processAgeMs(), privateMegabytes()));
            std::error_code error;
            fs::create_directories(fixtures(), error);
            check(prepare(g_large), "prepared the large image fixture");
            check(prepare(g_dense), "prepared the dense atlas fixture");
            line(fmt::format("NOTE renderer {} / {}", reinterpret_cast<char const*>(glGetString(GL_RENDERER)),
                reinterpret_cast<char const*>(glGetString(GL_VERSION))));
        });
        // Creating the files must not count as the first edit of a sheet.
        wait(1500);
        once([] { check(load(g_large) && load(g_dense), "loaded the fixtures"); });
        wait(1500);
        idle("empty scene");
        // Visible sprites from both sheets, half of them in batches.
        once([this] {
            for (auto const* sheet : {&g_large, &g_dense}) {
                auto const batch = CCSpriteBatchNode::createWithTexture(sheet->texture, 1000);
                addChild(batch);
                for (int i = 0; i < 2000; ++i) {
                    auto const sprite = CCSprite::createWithSpriteFrameName(sheet->frames[i % sheet->frames.size()].c_str());
                    sprite->setScale(.05f);
                    sprite->setPosition(ccp(float(i % 100) * 4, float(i / 100) * 4));
                    if (i & 1) batch->addChild(sprite);
                    else addChild(sprite);
                }
            }
        });
        wait(500);
        auto const both = [this](std::string const& label, int times, Sheet const& sheet, std::vector<std::string> const& kinds,
            unsigned uploads, unsigned commits) {
            for (int i = 0; i < times; ++i) for (bool const back : {false, true}) {
                std::vector<Swap> swaps;
                for (auto const& kind : kinds) {
                    auto const extension = kind.substr(kind.find('.'));
                    swaps.push_back({sheet.variant(back ? "base" + extension : kind), sheet.live(extension.c_str())});
                }
                edit(label, swaps, uploads, commits);
            }
        };
        // The mod knows nothing yet to compare these with.
        edit("4096x4096 image, first save", {{g_large.variant("small.png"), g_large.live(".png")}}, 1, 0);
        edit("4096x4096 image, back again", {{g_large.variant("base.png"), g_large.live(".png")}}, 1, 0);
        edit("3444 frames, first save", {{g_dense.variant("small.plist"), g_dense.live(".plist")}}, 0, 1);
        edit("3444 frames, back again", {{g_dense.variant("base.plist"), g_dense.live(".plist")}}, 0, 1);
        both("4096x4096 image, small repaint", 3, g_large, {"small.png"}, 1, 0);
        both("4096x4096 image, full repaint", 2, g_large, {"full.png"}, 1, 0);
        both("571 frames, one offset", 2, g_large, {"small.plist"}, 0, 1);
        both("3444 frames, one offset", 2, g_dense, {"small.plist"}, 0, 1);
        both("3444 frames, all offsets", 2, g_dense, {"moved.plist"}, 0, 1);
        both("3444 frames, image and all offsets", 2, g_dense, {"small.png", "moved.plist"}, 1, 1);
        both("3444 frames, resized image", 1, g_dense, {"resized.png"}, 1, 0);
        once([] { line(fmt::format("NOTE private memory after all edits {:.0f} MiB", privateMegabytes())); });
        once([this] { microbenchmarks("on "); });
        wait(1000);
        once([this] { loadIconSheets("on "); });
        wait(1000);
        once([this] {
            setHooks(false);
            microbenchmarks("off");
            loadIconSheets("off");
            setHooks(true);
        });
        wait(1000);
        once([this] {
            for (int i = 0; i < 20'000; ++i) {
                auto const sprite = CCSprite::createWithSpriteFrameName(g_dense.frames[i % g_dense.frames.size()].c_str());
                sprite->retain();
                auto const marker = new DestructionMarker;
                sprite->setUserObject(marker);
                marker->release();
                m_sprites.push_back(sprite);
            }
        });
        wait(500);
        idle("20000 more sprites");
        both("3444 frames, all offsets, 24000 sprites", 1, g_dense, {"moved.plist"}, 0, 1);
        once([] {
            // The sprites keep the old frames, and follow the new ones of the same names.
            auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
            auto const path = text(g_dense.live(".plist"));
            cache->removeSpriteFramesFromTexture(g_dense.texture);
            auto const start = Clock::now();
            cache->addSpriteFramesWithFile(path.c_str(), g_dense.texture);
            line(fmt::format("LOAD 3444 frames again while 22000 sprites use them: main-thread-ms={:.1f}", elapsedMs(start)));
        });
        once([this] {
            beginWindow();
            for (auto const sprite : m_sprites) sprite->release();
            line(fmt::format("RELEASE 20000 sprites: main-thread-ms={:.3f}, still-alive={}", elapsedMs(m_since), DestructionMarker::alive));
            m_sprites.clear();
        });
        step([this] {
            if (DestructionMarker::alive && elapsedMs(m_since) < 20000) return false;
            line(fmt::format("RELEASE drained: after-ms={:.1f}, still-alive={}", elapsedMs(m_since), DestructionMarker::alive));
            return true;
        });
        // Buffers which speed up the next edit are given back after a while.
        wait(11000);
        once([] { line(fmt::format("NOTE private memory 11 s after the last edit {:.0f} MiB", privateMegabytes())); });
        once([] { finish(); });
    }

    void sample(float) {
        if (g_finished) return;
        m_frames.push_back(elapsedMs(m_lastFrame));
        m_lastFrame = Clock::now();
        auto const total = atr::diagnostics::counters().tickTotalMs;
        m_ticks.push_back(std::max(0.0, total - m_lastTotal));
        m_lastTotal = total;
        try {
            if (m_step < m_steps.size() && m_steps[m_step]()) ++m_step;
        } catch (std::exception const& error) {
            check(false, std::string("benchmark step raised ") + error.what());
        }
        // Time spent by the benchmark itself does not belong to a frame.
        m_lastFrame = Clock::now();
        if (g_failures) finish();
    }
};

class $modify(BenchmarkMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        if (!Loader::get()->getLaunchFlag("auto-texture-benchmark") || std::exchange(g_started, true)) return true;
        check(isIsolated(), "benchmark uses isolated game and save directories");
        if (g_failures) finish();
        else scheduleOnce(schedule_selector(BenchmarkMenuLayer::openBenchmark), .5f);
        return true;
    }
    void openBenchmark(float) {
        // Waiting for the display would tie the results to its refresh rate
        // and to whether it is switched on.
        CCApplication::sharedApplication()->toggleVerticalSync(false);
        CCDirector::sharedDirector()->setAnimationInterval(1 / 240.0);
        CCDirector::sharedDirector()->replaceScene(BenchmarkProbe::scene());
    }
};

} // namespace

#endif
