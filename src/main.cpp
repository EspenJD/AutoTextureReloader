#include "FrameTable.hpp"
#include "LiveReload.hpp"
#include "SpriteTracker.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCParticleSystemQuad.hpp>
#include <Geode/modify/CCSprite.hpp>
#include <Geode/modify/CCSpriteBatchNode.hpp>
#include <Geode/modify/CCSpriteFrameCache.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/MenuLayer.hpp>

#include <exception>

namespace atr { struct NativeSheetLoad; }

// The dictionary overload is private, but the cache befriends this template.
template <>
struct geode::modifier::ModifyDerive<atr::NativeSheetLoad, cocos2d::CCSpriteFrameCache> {
    static void call(cocos2d::CCSpriteFrameCache* cache, cocos2d::CCDictionary* dictionary, cocos2d::CCTexture2D* texture) {
        cache->addSpriteFramesWithDictionary(dictionary, texture);
    }
};

using namespace geode::prelude;
using atr::FrameTable;
using atr::LiveReload;
using atr::SpriteTracker;

namespace {

// ---- Object lifetimes ------------------------------------------------------
//
// The tables only hold plain pointers, so they must hear about every death.
// Neither destructor has a binding, but libcocos2d exports what is needed.

// Tracking is unsafe without these hooks, so nothing is tracked until they work.
bool g_lifetimesHooked = false;

using NodeDestructor = void(*)(CCNode*);
using FrameDestructor = void(*)(CCSpriteFrame*);
using FrameDeleter = void*(*)(CCSpriteFrame*, unsigned);
NodeDestructor g_destroyNode = nullptr;
FrameDestructor g_destroyFrame = nullptr;
FrameDeleter g_deleteFrame = nullptr;

void onNodeDestroyed(CCNode* node) {
    SpriteTracker::get().nodeDestroyed(node);
    g_destroyNode(node);
}

void onFrameDestroyed(CCSpriteFrame* frame) {
    FrameTable::get().frameDeleted(frame);
    g_destroyFrame(frame);
}

void* onFrameDeleted(CCSpriteFrame* frame, unsigned flags) {
    FrameTable::get().frameDeleted(frame);
    return g_deleteFrame(frame, flags);
}

bool hookLifetimes() {
    auto const cocos = GetModuleHandleW(L"libcocos2d.dll");
    if (!cocos) return false;
    g_destroyNode = reinterpret_cast<NodeDestructor>(GetProcAddress(cocos, "??1CCNode@cocos2d@@UEAA@XZ"));
    // The game deletes frames through the second function in their vtable, into
    // which the compiler inlined the destructor. Frames constructed by a mod
    // have a vtable of the mod's own, which leads to the exported destructor.
    g_destroyFrame = reinterpret_cast<FrameDestructor>(GetProcAddress(cocos, "??1CCSpriteFrame@cocos2d@@UEAA@XZ"));
    auto const frameVtable = reinterpret_cast<FrameDeleter*>(GetProcAddress(cocos, "??_7CCSpriteFrame@cocos2d@@6B@"));
    if (!g_destroyNode || !g_destroyFrame || !frameVtable) return false;
    g_deleteFrame = frameVtable[1];

    auto const hooked = [](auto original, auto detour, char const* name) {
        auto const result = Mod::get()->hook(reinterpret_cast<void*>(original), detour, name, tulip::hook::TulipConvention::Default);
        if (result.isErr()) log::error("Cannot hook {}: {}", name, result.unwrapErr());
        return result.isOk();
    };
    return hooked(g_destroyNode, &onNodeDestroyed, "cocos2d::CCNode::~CCNode")
        && hooked(g_destroyFrame, &onFrameDestroyed, "cocos2d::CCSpriteFrame::~CCSpriteFrame")
        && hooked(g_deleteFrame, &onFrameDeleted, "cocos2d::CCSpriteFrame::`vector deleting destructor'");
}

// ---- Sprites ---------------------------------------------------------------
//
// These run for every sprite in a level. Cocos funnels all sprite creation
// through this initWithTexture overload, and every frame through
// setDisplayFrame, so no other sprite function needs a hook.

class $modify(TrackedSprite, CCSprite) {
    bool initWithTexture(CCTexture2D* texture, CCRect const& rect, bool rotated) {
        if (!CCSprite::initWithTexture(texture, rect, rotated)) return false;
        if (g_lifetimesHooked) SpriteTracker::get().spriteCreated(this);
        return true;
    }

    void setDisplayFrame(CCSpriteFrame* frame) {
        if (!g_lifetimesHooked) return CCSprite::setDisplayFrame(frame);
        if (m_pobBatchNode && frame && !SpriteTracker::get().prepareBatch(this, frame)) return;
        CCSprite::setDisplayFrame(frame);
        // Cocos ignores a missing frame.
        if (frame) SpriteTracker::get().frameShown(this, frame);
    }
};

class $modify(TrackedBatch, CCSpriteBatchNode) {
    bool initWithTexture(CCTexture2D* texture, unsigned int capacity) {
        if (!CCSpriteBatchNode::initWithTexture(texture, capacity)) return false;
        if (g_lifetimesHooked) SpriteTracker::get().batchCreated(this);
        return true;
    }
};

class $modify(TrackedParticles, CCParticleSystemQuad) {
    void setDisplayFrame(CCSpriteFrame* frame) {
        CCParticleSystemQuad::setDisplayFrame(frame);
        if (g_lifetimesHooked && frame) SpriteTracker::get().particleShown(this, frame);
    }
};

// Only alternative frame names need this hook. The game itself has none, so it
// stays off until a mod adds the first one.
Hook* g_aliasHook = nullptr;

class $modify(AliasLookup, CCSpriteFrameCache) {
    static void onModify(auto& self) {
        auto const hook = self.getHook("cocos2d::CCSpriteFrameCache::spriteFrameByName");
        if (hook.isErr()) return;
        g_aliasHook = hook.unwrap();
        g_aliasHook->setAutoEnable(false);
    }

    CCSpriteFrame* spriteFrameByName(char const* name) {
        auto const frame = CCSpriteFrameCache::spriteFrameByName(name);
        SpriteTracker::get().frameLookedUp(name, frame);
        return frame;
    }
};

// ---- Sprite sheets ---------------------------------------------------------

// Texture Loader and other mods replace the functions which load a plist, and
// may put frames into the cache themselves. The hooks below run before theirs,
// so in the end the new frames are known no matter where they came from.

/** A plist which the game is loading right now. */
struct LoadingPlist {
    static inline LoadingPlist* s_current = nullptr;

    char const* const name;
    LoadingPlist* const outer = std::exchange(s_current, this);
    std::string const newest = FrameTable::newestName();
    bool captured = false;

    explicit LoadingPlist(char const* plist) : name(plist) {}
    ~LoadingPlist() { s_current = outer; }

    void capture(CCDictionary* dictionary, CCTexture2D* texture) {
        // With texture packs, one name can stand for several plists. Those
        // after the first are found when they are edited.
        if (std::exchange(captured, true)) return;
        guarded([&] { FrameTable::get().capture(dictionary, texture, name); });
    }
    void finish() {
        if (!captured) guarded([&] { FrameTable::get().captureAdded(newest, name); });
    }

private:
    void guarded(auto&& action) {
        if (!g_lifetimesHooked || !name) return;
        try { action(); }
        catch (std::exception const& error) { log::error("Cannot follow changes to {}: {}", name, error.what()); }
    }
};

void runEarly(auto& self) {
    if (auto const done = self.setHookPriority("cocos2d::CCSpriteFrameCache::addSpriteFramesWithFile", Priority::VeryEarly); done.isErr())
        log::warn("Sheets which other mods load may only be recognized by their image: {}", done.unwrapErr());
}

class $modify(SheetLoad, CCSpriteFrameCache) {
    void addSpriteFramesWithDictionary(CCDictionary* dictionary, CCTexture2D* texture) {
        geode::modifier::ModifyDerive<atr::NativeSheetLoad, CCSpriteFrameCache>::call(this, dictionary, texture);
        if (auto const loading = LoadingPlist::s_current) loading->capture(dictionary, texture);
    }
};

// Geode identifies hooks by function name without the parameters, so every
// overload needs a class of its own.
class $modify(SheetFile, CCSpriteFrameCache) {
    static void onModify(auto& self) { runEarly(self); }
    void addSpriteFramesWithFile(char const* plist) {
        LoadingPlist loading(plist);
        CCSpriteFrameCache::addSpriteFramesWithFile(plist);
        loading.finish();
    }
};
class $modify(SheetFileWithImage, CCSpriteFrameCache) {
    static void onModify(auto& self) { runEarly(self); }
    void addSpriteFramesWithFile(char const* plist, char const* image) {
        LoadingPlist loading(plist);
        CCSpriteFrameCache::addSpriteFramesWithFile(plist, image);
        loading.finish();
    }
};
class $modify(SheetFileWithTexture, CCSpriteFrameCache) {
    static void onModify(auto& self) { runEarly(self); }
    void addSpriteFramesWithFile(char const* plist, CCTexture2D* texture) {
        LoadingPlist loading(plist);
        CCSpriteFrameCache::addSpriteFramesWithFile(plist, texture);
        loading.finish();
    }
};

// ---- Service ---------------------------------------------------------------

class $modify(ReloadStart, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        if (!g_lifetimesHooked) return true;
        LiveReload::start();
        SpriteTracker::get().releaseMemory();
        return true;
    }
};

class $modify(NativeReload, GameManager) {
    void reloadAll(bool switchingModes, bool toFullscreen, bool borderless, bool fix, bool unused) {
        LiveReload::nativeReloadStarting();
        GameManager::reloadAll(switchingModes, toFullscreen, borderless, fix, unused);
    }
};

class $modify(NativeWindow, CCEGLView) {
    void toggleFullScreen(bool fullscreen, bool borderless, bool fix) {
        // This can replace the OpenGL context, and with it all mapped memory.
        LiveReload::releaseGraphics();
        CCEGLView::toggleFullScreen(fullscreen, borderless, fix);
    }
};

$on_mod(Loaded) {
    // Whoever creates these decides which thread counts as the game's.
    auto& frames = FrameTable::get();
    SpriteTracker::get();
    g_lifetimesHooked = hookLifetimes();
    if (!g_lifetimesHooked) {
        log::error("This version of Geometry Dash is not supported; live texture reload is off");
        return;
    }
    frames.onFirstAlias([](bool loading) {
        auto const enable = [] {
            if (!g_aliasHook) return;
            if (auto const enabled = g_aliasHook->enable(); enabled.isErr())
                log::warn("Sprites created by alternative frame names will not be updated: {}", enabled.unwrapErr());
        };
        // A sheet can be loaded from inside another mod's hook of the same
        // function, and adding one reorders the list which is being run.
        if (loading) Loader::get()->queueInMainThread(enable);
        else enable();
    });
    LiveReload::setEnabled(Mod::get()->getSettingValue<bool>("enabled"));
    LiveReload::setDeferred(Mod::get()->getSettingValue<bool>("defer-while-playing"));
    listenForSettingChanges<bool>("enabled", [](bool value) { LiveReload::setEnabled(value); });
    listenForSettingChanges<bool>("defer-while-playing", [](bool value) { LiveReload::setDeferred(value); });
    try {
        // Resources are loaded after this, so no edit can slip through.
        LiveReload::watch();
    } catch (std::exception const& error) {
        log::error("Cannot watch the Resources folder: {}", error.what());
    }
}

}
