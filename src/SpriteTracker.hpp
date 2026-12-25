#pragma once

#include "FrameTable.hpp"
#include "PointerMap.hpp"

#include <Geode/Geode.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace atr {

/** A texture whose storage was replaced by one with other dimensions. */
struct ResizedTexture {
    cocos2d::CCTexture2D* texture = nullptr;
    // In points, like sprite rects.
    cocos2d::CCSize oldSize;
};

/**
 * Knows every live sprite and which sheet frame it was last given, so that an
 * edit reaches sprites which copied their frame's geometry.
 *
 * The hooks only maintain a small record per sprite. How a sprite is really
 * using its texture is worked out from the sprite itself when an edit arrives:
 * a sprite whose rect was changed after its frame was set is left alone.
 *
 * Sprites are never retained; the node destructor hook removes them.
 */
class SpriteTracker final {
public:
    static SpriteTracker& get() { return s_instance ? *s_instance : create(); }

    // Called by the hooks, for every sprite in the game.

    void spriteCreated(cocos2d::CCSprite* sprite);
    void frameShown(cocos2d::CCSprite* sprite, cocos2d::CCSpriteFrame* frame);
    /** Remember that a frame was just requested through an alternative name. */
    void frameLookedUp(char const* name, cocos2d::CCSpriteFrame* frame);
    /** Custom particles can be drawn from a sheet as well. */
    void particleShown(cocos2d::CCParticleSystemQuad* system, cocos2d::CCSpriteFrame* frame);
    void batchCreated(cocos2d::CCSpriteBatchNode* batch);
    void nodeDestroyed(cocos2d::CCNode* node);
    /**
     * Prepare a batched sprite for a frame from another texture. An edit can
     * move a sheet to a new image, after which animations bring frames whose
     * texture differs from the batch. Returns whether the sprite may show it.
     */
    bool prepareBatch(cocos2d::CCSprite* sprite, cocos2d::CCSpriteFrame* frame) {
        // Unless an edit caused it, a mismatch is none of our business.
        return !FrameTable::get().hasChangedImage() || prepareChangedBatch(sprite, frame);
    }

    /** Everything showing the first frame of a pair is showing the second one, with the same name. */
    void replace(std::span<std::pair<FrameId, FrameId> const> frames);

    // Called after an edit.

    /**
     * Bring sprites up to date with changed frames and resized textures. The
     * same frame can occur in several changes, from different plists.
     */
    void refresh(std::span<FrameChange> changes, std::span<ResizedTexture const> resized);

    /** Give back memory which a large level has left behind. */
    void releaseMemory() { m_sprites.shrink(); }

    std::size_t spriteCount() const { return m_sprites.size(); }
    bool isTracked(cocos2d::CCSprite* sprite) { return m_sprites.contains(sprite); }

private:
    enum Flag : std::uint32_t {
        // The frame was removed and the sprite emptied.
        Blank = 1,
        // The frame changed but the sprite could not follow yet.
        Outdated = 2,
    };
    struct Record {
        FrameId frame = 0;
        std::uint32_t flags = 0;
    };
    struct Update {
        cocos2d::CCSprite* sprite = nullptr;
        // Index + 1 of the frame change, or zero to only recompute the rect.
        std::uint32_t change = 0;
        ResizedTexture const* resized = nullptr;
    };

    static SpriteTracker& create();
    bool onMainThread() const { return GetCurrentThreadId() == m_mainThread; }
    void forget(void const* node);
    void forgetLateDeaths() {
        if (m_hasLateDeaths.load(std::memory_order_acquire)) forgetNodesOfOtherThreads();
    }
    void forgetNodesOfOtherThreads();
    cocos2d::CCSpriteBatchNode* liveBatch(cocos2d::CCSprite* sprite);
    static bool shows(cocos2d::CCSprite* sprite, Record const& record, FrameLook const& look);
    bool moveBatch(cocos2d::CCSpriteBatchNode* batch, cocos2d::CCTexture2D* texture,
        cocos2d::CCSprite* trigger, std::span<FrameChange const> changes);
    void showFrame(Update const& update, FrameChange const& change, std::span<FrameChange const> changes);
    void refreshParticles(std::span<FrameChange const> changes, std::span<ResizedTexture const> resized);
    static void recomputeRect(cocos2d::CCSprite* sprite);
    static void fillTexture(cocos2d::CCSprite* sprite, cocos2d::CCSize oldSize);
    void setFlags(cocos2d::CCSprite* sprite, std::uint32_t flags);
    bool prepareChangedBatch(cocos2d::CCSprite* sprite, cocos2d::CCSpriteFrame* frame);

    static inline SpriteTracker* s_instance = nullptr;

    DWORD const m_mainThread = GetCurrentThreadId();
    PointerMap<Record> m_sprites;
    PointerMap<bool> m_batches;
    PointerMap<FrameId> m_particles;
    // The alias used for the most recent frame lookup.
    FrameId m_alias = 0;
    cocos2d::CCSpriteFrame* m_aliasFrame = nullptr;
    unsigned m_aliasTime = 0;
    // The sprite which refresh() is updating; its record must not change.
    cocos2d::CCSprite* m_refreshing = nullptr;
    // Per frame id, index + 1 into the changes being applied.
    std::vector<std::uint32_t> m_decisions;
    std::vector<Update> m_updates;
    std::vector<cocos2d::CCSpriteBatchNode*> m_blockedBatches;
    // The id of the image which the last warning about such a batch was for.
    unsigned m_warnedImage = 0;

    // Nodes destroyed by other threads, which Cocos does not really allow.
    std::mutex m_lateMutex;
    std::vector<void const*> m_lateDeaths;
    std::atomic_bool m_hasLateDeaths = false;
};

}
