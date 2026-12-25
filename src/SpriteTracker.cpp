#include "SpriteTracker.hpp"

#include <emmintrin.h>

#include <algorithm>
#include <cmath>
#include <utility>

using namespace cocos2d;

namespace atr {
namespace {

struct ProtectedSprite : CCSprite { using CCSprite::setDirtyRecursively; };

bool same(float a, float b) { return std::fabs(a - b) <= .0001f; }
bool same(CCSize const& a, CCSize const& b) { return same(a.width, b.width) && same(a.height, b.height); }
bool same(CCRect const& a, CCRect const& b) {
    return same(a.origin.x, b.origin.x) && same(a.origin.y, b.origin.y) && same(a.size, b.size);
}
bool isEmpty(CCSize const& size) { return size.width <= 0 || size.height <= 0; }

/** Whether two textures can be drawn with the same blend function. */
bool sameAlpha(CCTexture2D* a, CCTexture2D* b) {
    return a && b && a->hasPremultipliedAlpha() == b->hasPremultipliedAlpha();
}

/** Sprites are scattered over the memory, and waiting for each takes longer than changing it. */
void fetch(CCSprite* sprite) {
    for (std::size_t at = 0; at < sizeof(CCSprite); at += 64)
        _mm_prefetch(reinterpret_cast<char const*>(sprite) + at, _MM_HINT_T0);
}
constexpr std::size_t kFetchAhead = 6;

/** Change which frame something uses. */
void setFrame(FrameId& frame, FrameId id) {
    if (frame == id) return;
    auto& frames = FrameTable::get();
    frames.use(id);
    frames.unuse(std::exchange(frame, id));
}

/** A batched sprite's own texture must equal its batch's; Cocos does not update it. */
void assignTexture(CCSprite* sprite, CCTexture2D* texture) {
    if (sprite->m_pobTexture == texture) return;
    texture->retain();
    auto const old = std::exchange(sprite->m_pobTexture, texture);
    if (old) old->release();
}

} // namespace

SpriteTracker& SpriteTracker::get() {
    // Never destroyed: hooks can still run while the process shuts down.
    static auto& instance = *new SpriteTracker;
    return instance;
}

void SpriteTracker::spriteCreated(CCSprite* sprite) {
    if (!onMainThread()) return;
    forgetLateDeaths();
    auto const [record, added] = m_sprites.insert(static_cast<CCNode*>(sprite));
    if (added) return;
    FrameTable::get().unuse(record->frame);
    *record = {};
}

void SpriteTracker::frameShown(CCSprite* sprite, CCSpriteFrame* frame) {
    if (sprite == m_refreshing || !onMainThread()) return;
    forgetLateDeaths();
    auto& frames = FrameTable::get();
    auto id = frames.follow(frame);
    auto const alias = std::exchange(m_alias, 0);
    if (alias && frame == m_aliasFrame && frames.frame(alias) == frame
        && m_aliasTime == CCDirector::sharedDirector()->getTotalFrames()) id = alias;
    auto const record = m_sprites.insert(static_cast<CCNode*>(sprite)).first;
    setFrame(record->frame, id);
    record->flags = 0;
    frames.unuse(alias);
}

void SpriteTracker::particleShown(CCParticleSystemQuad* system, CCSpriteFrame* frame) {
    if (!onMainThread()) return;
    forgetLateDeaths();
    setFrame(*m_particles.insert(static_cast<CCNode*>(system)).first, FrameTable::get().follow(frame));
}

void SpriteTracker::replace(std::span<std::pair<FrameId, FrameId> const> frames) {
    std::vector<FrameId> replacements(FrameTable::get().idLimit());
    for (auto const& [from, to] : frames) replacements[from] = to;
    auto const update = [&](FrameId& frame) { if (auto const now = replacements[frame]) setFrame(frame, now); };
    m_sprites.forEach([&](void const*, Record& record) { update(record.frame); });
    m_particles.forEach([&](void const*, FrameId& frame) { update(frame); });
}

void SpriteTracker::frameLookedUp(char const* name, CCSpriteFrame* frame) {
    if (!onMainThread()) return;
    auto& frames = FrameTable::get();
    auto const alias = frame ? frames.aliasId(name) : 0;
    frames.use(alias);
    frames.unuse(std::exchange(m_alias, alias));
    m_aliasFrame = frame;
    m_aliasTime = CCDirector::sharedDirector()->getTotalFrames();
}

void SpriteTracker::batchCreated(CCSpriteBatchNode* batch) {
    if (!onMainThread()) return;
    forgetLateDeaths();
    m_batches.insert(static_cast<CCNode*>(batch));
}

void SpriteTracker::forget(void const* node) {
    if (m_sprites.erase(node, [](Record const& record) { FrameTable::get().unuse(record.frame); })
        || m_batches.erase(node)) return;
    m_particles.erase(node, [](FrameId frame) { FrameTable::get().unuse(frame); });
}

void SpriteTracker::nodeDestroyed(CCNode* node) {
    if (onMainThread()) return forget(node);
    std::lock_guard lock(m_lateMutex);
    m_lateDeaths.push_back(node);
    m_hasLateDeaths.store(true, std::memory_order_release);
}

void SpriteTracker::forgetLateDeaths() {
    if (!m_hasLateDeaths.load(std::memory_order_acquire)) return;
    std::lock_guard lock(m_lateMutex);
    // Every function which adds a node comes here first, so an address cannot
    // have been reused yet.
    for (auto const node : m_lateDeaths) forget(node);
    m_lateDeaths.clear();
    m_hasLateDeaths.store(false, std::memory_order_relaxed);
}

/** The batch drawing a sprite, or null if it is gone or being torn down. */
CCSpriteBatchNode* SpriteTracker::liveBatch(CCSprite* sprite) {
    // Cocos leaves a dangling pointer in sprites which outlive their batch, so
    // it may only be followed after finding it among the live ones.
    forgetLateDeaths();
    auto const batch = sprite->m_pobBatchNode;
    if (!batch || !m_batches.contains(static_cast<CCNode*>(batch))) return nullptr;
    // A new batch can reuse the address, but not together with its atlas.
    auto const atlas = batch->m_pobTextureAtlas;
    return atlas && atlas == sprite->m_pobTextureAtlas ? batch : nullptr;
}

/** Whether a sprite still displays the frame it was given. */
bool SpriteTracker::shows(CCSprite* sprite, Record const& record, FrameLook const& look) {
    if (record.flags & Blank) return isEmpty(sprite->m_obRect.size);
    if (record.flags & Outdated) return true;
    return sprite->m_pobTexture == look.texture && sprite->m_bRectRotated == look.rotated
        && same(sprite->m_obRect, look.rect);
}

void SpriteTracker::setFlags(CCSprite* sprite, std::uint32_t flags) {
    if (auto const record = m_sprites.find(static_cast<CCNode*>(sprite))) record->flags = flags;
}

void SpriteTracker::refresh(std::span<FrameChange> changes, std::span<ResizedTexture const> resized) {
    if (changes.empty() && resized.empty()) return;
    forgetLateDeaths();
    // Going through all records takes as long as their table is large.
    releaseMemory();
    auto& frames = FrameTable::get();
    m_decisions.assign(frames.idLimit(), 0);
    for (std::size_t i = 0; i < changes.size(); ++i) {
        auto& decision = m_decisions[changes[i].id];
        // One plist can give up a frame and another one take it over.
        if (decision) changes[decision - 1].now = changes[i].now;
        else decision = static_cast<std::uint32_t>(i + 1);
    }

    m_updates.clear();
    m_blockedBatches.clear();
    m_sprites.forEach([&](void const* key, Record const& record) {
        auto const change = m_decisions[record.frame];
        if (!change && resized.empty()) return;
        auto const sprite = static_cast<CCSprite*>(static_cast<CCNode*>(const_cast<void*>(key)));
        ResizedTexture const* storage = nullptr;
        for (auto const& candidate : resized)
            if (candidate.texture == sprite->m_pobTexture) storage = &candidate;
        if (change && shows(sprite, record, changes[change - 1].before)) m_updates.push_back({sprite, change, storage});
        else if (storage) m_updates.push_back({sprite, 0, storage});
    });

    // Setters are virtual and can run arbitrary game or mod code, which may
    // throw, or release or change sprites that are still waiting for their turn.
    struct Finish {
        SpriteTracker& tracker;
        ~Finish() {
            tracker.m_refreshing = nullptr;
            for (auto const& update : tracker.m_updates) update.sprite->release();
            tracker.m_updates.clear();
        }
    };
    for (auto const& update : m_updates) update.sprite->retain();
    Finish const finish{*this};
    for (std::size_t i = 0; i < m_updates.size(); ++i) {
        auto const& update = m_updates[i];
        auto const sprite = update.sprite;
        if (i + kFetchAhead < m_updates.size()) fetch(m_updates[i + kFetchAhead].sprite);
        m_refreshing = sprite;
        if (update.change) {
            showFrame(update, changes[update.change - 1], changes);
        } else if (sprite->m_pobTexture != update.resized->texture) {
            continue;
        } else if (!sprite->m_pobBatchNode || liveBatch(sprite)) {
            auto const record = m_sprites.find(static_cast<CCNode*>(sprite));
            auto const showsFrame = record && frames.isNamed(record->frame)
                && shows(sprite, *record, frames.look(record->frame));
            auto const& rect = sprite->m_obRect;
            if (!showsFrame && !sprite->m_bRectRotated && same(rect.origin.x, 0) && same(rect.origin.y, 0)
                && same(rect.size, update.resized->oldSize)) fillTexture(sprite, update.resized->oldSize);
            else recomputeRect(sprite);
        }
        // Cocos forgets that children move when the size of their parent changes.
        if (sprite->m_pobBatchNode && sprite->getChildrenCount()) (sprite->*&ProtectedSprite::setDirtyRecursively)(true);
    }
    if (!m_particles.empty()) refreshParticles(changes, resized);
}

void SpriteTracker::refreshParticles(std::span<FrameChange const> changes, std::span<ResizedTexture const> resized) {
    std::vector<std::pair<geode::Ref<CCParticleSystemQuad>, CCSpriteFrame*>> updates;
    m_particles.forEach([&](void const* key, FrameId id) {
        auto const system = static_cast<CCParticleSystemQuad*>(static_cast<CCNode*>(const_cast<void*>(key)));
        auto const decision = id < m_decisions.size() ? m_decisions[id] : 0;
        auto const change = decision ? &changes[decision - 1] : nullptr;
        auto const frame = change ? change->now : FrameTable::get().frame(id);
        auto const texture = change ? change->before.texture : frame ? frame->m_pobTexture : nullptr;
        // It may have been given another image since. Without a frame to show,
        // the particles stay as they are until they are created again.
        if (!frame || system->m_pTexture != texture || isEmpty(frame->m_obRect.size)) return;
        if (change || std::ranges::contains(resized, texture, &ResizedTexture::texture)) updates.emplace_back(system, frame);
    });
    for (auto const& [system, frame] : updates) system->setDisplayFrame(frame);
}

void SpriteTracker::showFrame(Update const& update, FrameChange const& change, std::span<FrameChange const> changes) {
    auto const sprite = update.sprite;
    auto const record = m_sprites.find(static_cast<CCNode*>(sprite));
    if (!record || record->frame != change.id) return;
    auto const batch = liveBatch(sprite);
    if (sprite->m_pobBatchNode && !batch) {
        record->flags = Outdated;
        return;
    }
    // Game code sometimes resizes a sprite's content after creating it.
    auto const size = sprite->m_obContentSize;
    auto const customSize = !record->flags && !same(size, change.before.size);
    auto const frame = change.now;
    auto const texture = frame ? frame->m_pobTexture : nullptr;
    if (!texture || isEmpty(frame->m_obRect.size)) {
        // Keep the texture: Cocos would replace a missing one with a white square.
        sprite->setTextureRect(CCRect(), false, CCSize());
        setFlags(sprite, Blank);
        return;
    }
    // The game itself can have loaded the image twice, once for the frames and
    // once for the batch. Leave that alone unless an edit brought a new one.
    if (batch && (texture != change.before.texture || record->flags & Outdated)
        && batch->m_pobTextureAtlas->getTexture() != texture && !moveBatch(batch, texture, sprite, changes)) {
        setFlags(sprite, Outdated);
        return;
    }
    if (batch) assignTexture(sprite, texture);
    // Cocos resets these when the texture changes, which glows would not survive.
    auto const keepsBlending = sameAlpha(sprite->m_pobTexture, texture);
    auto const blending = sprite->getBlendFunc();
    auto const modifiesColor = sprite->isOpacityModifyRGB();
    sprite->setDisplayFrame(frame);
    if (auto const now = sprite->getBlendFunc(); keepsBlending && (now.src != blending.src || now.dst != blending.dst))
        sprite->setBlendFunc(blending);
    if (keepsBlending && sprite->isOpacityModifyRGB() != modifiesColor) sprite->setOpacityModifyRGB(modifiesColor);
    if (customSize) sprite->setContentSize(size);
    setFlags(sprite, 0);
}

/** Recalculate texture coordinates after a resize, without changing the sprite's shape. */
void SpriteTracker::recomputeRect(CCSprite* sprite) {
    // setTextureRect derives the drawing offset from the untrimmed size. Work
    // out the size which gives the current offset instead of assuming that it
    // is the content size, which the game may have changed.
    auto const rect = sprite->m_obRect;
    auto const content = sprite->m_obContentSize;
    auto shift = sprite->m_obUnflippedOffsetPositionFromCenter;
    if (sprite->m_bFlipX) shift.x = -shift.x;
    if (sprite->m_bFlipY) shift.y = -shift.y;
    auto const& offset = sprite->m_obOffsetPosition;
    CCSize const untrimmed(
        (offset.x - shift.x) * 2 + rect.size.width, (offset.y - shift.y) * 2 + rect.size.height);
    sprite->setTextureRect(rect, sprite->m_bRectRotated, untrimmed);
    if (!same(content, untrimmed)) sprite->setContentSize(content);
}

/** Make a sprite which showed its whole texture do so again. */
void SpriteTracker::fillTexture(CCSprite* sprite, CCSize oldSize) {
    auto const content = sprite->m_obContentSize;
    auto const size = sprite->m_pobTexture->getContentSize();
    sprite->setTextureRect(CCRect(0, 0, size.width, size.height), false, size);
    if (!same(content, oldSize)) sprite->setContentSize(content);
}

bool SpriteTracker::prepareBatch(CCSprite* sprite, CCSpriteFrame* frame) {
    // Unless an edit caused it, a mismatch is none of our business.
    auto const texture = frame->m_pobTexture;
    if (!texture || texture == sprite->m_pobTexture || !FrameTable::get().hasChangedImage() || !onMainThread()) return true;
    auto const batch = liveBatch(sprite);
    // Cocos would ask the deleted batch for its texture.
    if (!batch) return false;
    if (batch->m_pobTextureAtlas->getTexture() != texture) {
        m_blockedBatches.clear();
        if (!moveBatch(batch, texture, sprite, {})) return false;
    }
    assignTexture(sprite, texture);
    return true;
}

/** Give a batch another texture, if all of its sprites are going to use that one. */
bool SpriteTracker::moveBatch(CCSpriteBatchNode* batch, CCTexture2D* texture,
    CCSprite* trigger, std::span<FrameChange const> changes) {
    if (std::ranges::find(m_blockedBatches, batch) != m_blockedBatches.end()) return false;
    auto const descendants = batch->getDescendants();
    auto const count = descendants ? descendants->count() : 0;
    for (unsigned i = 0; i < count; ++i) {
        auto const sprite = static_cast<CCSprite*>(static_cast<CCNode*>(descendants->objectAtIndex(i)));
        auto const record = m_sprites.find(static_cast<CCNode*>(sprite));
        if (sprite == trigger || (record && isEmpty(sprite->m_obRect.size))) continue;
        auto planned = record ? sprite->m_pobTexture : nullptr;
        if (auto const change = record && !changes.empty() && record->frame < m_decisions.size()
                ? m_decisions[record->frame] : 0;
            change && shows(sprite, *record, changes[change - 1].before)) {
            auto const frame = changes[change - 1].now;
            planned = frame && !isEmpty(frame->m_obRect.size) ? frame->m_pobTexture : texture;
        }
        if (planned == texture) continue;
        // Animations try this again with each of their frames.
        if (std::exchange(m_warnedImage, texture->m_uID) != texture->m_uID)
            geode::log::warn("A sprite batch mixes sprites from the old and new image of an edited sheet; "
                "it keeps showing the old image until it is created again");
        m_blockedBatches.push_back(batch);
        return false;
    }
    auto const keepsBlending = sameAlpha(batch->m_pobTextureAtlas->getTexture(), texture);
    auto const blending = batch->getBlendFunc();
    batch->setTexture(texture);
    if (keepsBlending) batch->setBlendFunc(blending);
    for (unsigned i = 0; descendants && i < descendants->count(); ++i)
        assignTexture(static_cast<CCSprite*>(static_cast<CCNode*>(descendants->objectAtIndex(i))), texture);
    return true;
}

}
