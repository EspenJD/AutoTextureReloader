#pragma once

#include <Geode/Geode.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace atr {

/**
 * Main-thread bookkeeping for sprites which refer to a mutable texture or
 * sprite frame.
 *
 * The texture loader changes a CCTexture2D in place. Cocos2d does not revisit
 * the quads which were calculated before that change, so a sprite with a full
 * texture rect must have its rect recalculated and a sprite with a frame must
 * have its frame applied again. The registry is fed by the CCSprite hooks in
 * SpriteRefresh.cpp. Sprites and textures are weakly referenced; a displayed
 * frame is retained for the lifetime of its sprite registration because
 * CCSprite itself stores only the frame's geometry, not the frame object.
 */
namespace sprite_refresh {

using Texture = cocos2d::CCTexture2D;
using Sprite = cocos2d::CCSprite;
using Frame = cocos2d::CCSpriteFrame;
using Batch = cocos2d::CCSpriteBatchNode;

struct RefreshStats {
    std::size_t pruneVisited = 0;
    std::size_t pruneRemoved = 0;
    std::size_t actionCandidates = 0;
    std::size_t actionsApplied = 0;
};

/**
 * Suspend sprite bookkeeping around a native graphics/resource-cache reload.
 *
 * This clears all retained frame identities before Cocos2d tears down its
 * caches. The calls are main-thread only; beginReload must run before the
 * native reload starts and endReload must run before the next scene/menu is
 * constructed so newly created sprites are registered again.
 */
void beginReload();
void endReload();
bool isReloading();

/**
 * Save the texture dimensions before a loader mutates the texture object.
 * This is optional when changeTexture is passed both dimensions, but allows
 * callers to use the same path for a texture whose metadata is updated in a
 * separate step.
 */
void captureBefore(Texture* texture);

/**
 * Notify the registry that texture metadata and the GL allocation have been
 * changed in place. oldSize and newSize are texture content sizes in points
 * (the units used by CCSprite::setTextureRect). Zero dimensions are accepted
 * and cause the current CCTexture2D metadata to be used instead.
 */
void changeTexture(Texture* texture, cocos2d::CCSize oldSize = {}, cocos2d::CCSize newSize = {});

/**
 * Reapply all tracked display frames which use texture. Pass nullptr to
 * refresh every tracked frame. Atlas code should call this after it has
 * committed new CCSpriteFrame metadata in place. A batch node is migrated
 * only when all of its tracked descendants can use the same new texture;
 * mixed or untracked batches are left on their current texture and reported
 * once per update because Cocos2d cannot render different child textures in
 * one batch.
 */
void applyAtlas(Texture* texture = nullptr);

/**
 * Apply an atlas commit when the caller already has the changed frame and
 * cache-key identities. This keeps filename migration, removed frames, and
 * alias retargets on the affected-sprite path without scanning the registry.
 * The ordinary applyAtlas(Texture*) overload remains the compatibility path
 * for callers which only know the affected texture.
 */
void applyAtlasChanges(Texture* texture,
                       std::vector<Frame*> const& changedFrames,
                       std::vector<std::string> const& changedNames = {});

/**
 * Prune expired weak references. Call this once from the main-thread game
 * tick; it only visits the registry and never walks the scene graph.
 */
void refresh();

/** Read or reset cumulative maintenance counters used by runtime tests. */
RefreshStats stats();
void resetStats();

/**
 * Register a sprite after CCSprite::setDisplayFrame or
 * CCSprite::initWithSpriteFrame has completed. requestedName is the cache key
 * the caller used, when known; retaining it is necessary for aliases to
 * follow a later plist alias retarget.
 */
void captureDisplayFrame(Sprite* sprite, Frame* frame,
                         char const* requestedName = nullptr);

/**
 * Record the batch node assigned by CCSprite::setBatchNode. The argument is
 * captured only from that native call while it is known to be live; refresh
 * code never adopts a raw value returned by getBatchNode().
 */
void captureBatch(Sprite* sprite, Batch* batch);

/**
 * Register a sprite created from a texture. fullTexture identifies the
 * designated initWithTexture(CCTexture2D*) path; the explicit-rect overloads
 * are preserved exactly and are never expanded if the texture is resized.
 */
void captureTexture(Sprite* sprite, Texture* texture, bool fullTexture);
void captureTextureRect(Sprite* sprite, Texture* texture, cocos2d::CCRect const& rect,
                        bool rotated, cocos2d::CCSize const& untrimmedSize,
                        bool manual = true);

/**
 * Convenience aliases used by hooks and callers which prefer the word
 * "track" for the event side of the API.
 */
inline void trackDisplayFrame(Sprite* sprite, Frame* frame,
                              char const* requestedName = nullptr) {
    captureDisplayFrame(sprite, frame, requestedName);
}
inline void trackTexture(Sprite* sprite, Texture* texture, bool fullTexture) {
    captureTexture(sprite, texture, fullTexture);
}
inline void trackTextureRect(Sprite* sprite, Texture* texture, cocos2d::CCRect const& rect,
                             bool rotated, cocos2d::CCSize const& untrimmedSize,
                             bool manual = true) {
    captureTextureRect(sprite, texture, rect, rotated, untrimmedSize, manual);
}

} // namespace sprite_refresh

// Short top-level aliases make the integration point independent of the
// internal registry namespace. They are deliberately thin and main-thread
// only; the file watcher must never call these from its worker.
inline void captureBefore(cocos2d::CCTexture2D* texture) {
    sprite_refresh::captureBefore(texture);
}
inline void beginReload() {
    sprite_refresh::beginReload();
}
inline void endReload() {
    sprite_refresh::endReload();
}
inline bool isReloading() {
    return sprite_refresh::isReloading();
}
inline void changeTexture(cocos2d::CCTexture2D* texture,
                          cocos2d::CCSize oldSize = {}, cocos2d::CCSize newSize = {}) {
    sprite_refresh::changeTexture(texture, oldSize, newSize);
}
inline void applyAtlas(cocos2d::CCTexture2D* texture = nullptr) {
    sprite_refresh::applyAtlas(texture);
}
inline void applyAtlasChanges(
    cocos2d::CCTexture2D* texture,
    std::vector<cocos2d::CCSpriteFrame*> const& changedFrames,
    std::vector<std::string> const& changedNames = {}
) {
    sprite_refresh::applyAtlasChanges(texture, changedFrames, changedNames);
}
inline void captureDisplayFrame(cocos2d::CCSprite* sprite,
                                cocos2d::CCSpriteFrame* frame,
                                char const* requestedName = nullptr) {
    sprite_refresh::captureDisplayFrame(sprite, frame, requestedName);
}
inline void captureBatch(cocos2d::CCSprite* sprite,
                         cocos2d::CCSpriteBatchNode* batch) {
    sprite_refresh::captureBatch(sprite, batch);
}
inline void captureTexture(cocos2d::CCSprite* sprite,
                            cocos2d::CCTexture2D* texture, bool fullTexture) {
    sprite_refresh::captureTexture(sprite, texture, fullTexture);
}
inline void captureTextureRect(cocos2d::CCSprite* sprite,
                               cocos2d::CCTexture2D* texture,
                               cocos2d::CCRect const& rect, bool rotated,
                               cocos2d::CCSize const& untrimmedSize,
                               bool manual = true) {
    sprite_refresh::captureTextureRect(
        sprite, texture, rect, rotated, untrimmedSize, manual);
}
inline void refreshSprites() {
    sprite_refresh::refresh();
}
inline void refresh() {
    sprite_refresh::refresh();
}
inline atr::sprite_refresh::RefreshStats refreshStats() {
    return sprite_refresh::stats();
}
inline void resetRefreshStats() {
    sprite_refresh::resetStats();
}

} // namespace atr
