#include "SpriteRefresh.hpp"

#include <Geode/modify/CCSprite.hpp>
#include <Geode/modify/CCSpriteFrameCache.hpp>
#include <Geode/loader/Priority.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace cocos2d;

namespace {

constexpr float kSizeEpsilon = 0.0001f;

bool validSize(CCSize const& size) {
    return std::isfinite(size.width) && std::isfinite(size.height)
        && size.width > 0.f && size.height > 0.f;
}

bool sameSize(CCSize const& lhs, CCSize const& rhs) {
    return std::fabs(lhs.width - rhs.width) <= kSizeEpsilon
        && std::fabs(lhs.height - rhs.height) <= kSizeEpsilon;
}

CCSize textureSize(CCTexture2D* texture) {
    if (!texture) return {};

    // CCSprite rects are expressed in points. getContentSize is the texture
    // content size in those same units; getContentSizeInPixels is only the
    // fallback for partially initialized textures.
    auto size = texture->getContentSize();
    if (validSize(size)) return size;
    return texture->getContentSizeInPixels();
}

bool samePoint(CCPoint const& lhs, CCPoint const& rhs) {
    return std::fabs(lhs.x - rhs.x) <= kSizeEpsilon
        && std::fabs(lhs.y - rhs.y) <= kSizeEpsilon;
}

bool sameRect(CCRect const& lhs, CCRect const& rhs) {
    return samePoint(lhs.origin, rhs.origin) && sameSize(lhs.size, rhs.size);
}

// CCSpriteFrameCache::spriteFrameByName has a useful game-facing fallback,
// but it also logs when a name is absent. The registry asks this function once
// per retained sprite every refresh, so use the cache dictionaries directly;
// this also lets a removed name remain associated with its retained old frame
// long enough for the atlas commit to blank it.
CCSpriteFrame* directFrameByName(char const* name) {
    if (!name || !*name) return nullptr;
    auto* cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    if (!cache || !cache->m_pSpriteFrames) return nullptr;

    if (auto* frame = static_cast<CCSpriteFrame*>(
            cache->m_pSpriteFrames->objectForKey(name))) {
        return frame;
    }
    if (!cache->m_pSpriteFramesAliases) return nullptr;
    auto* alias = static_cast<CCString*>(
        cache->m_pSpriteFramesAliases->objectForKey(name));
    if (!alias) return nullptr;
    return static_cast<CCSpriteFrame*>(
        cache->m_pSpriteFrames->objectForKey(alias->getCString()));
}

bool isFullTextureRect(CCTexture2D* texture, CCRect const& rect, bool rotated) {
    if (rotated || !texture || !samePoint(rect.origin, CCPointZero)) {
        return false;
    }
    auto size = textureSize(texture);
    return validSize(size) && sameSize(rect.size, size);
}

// The Geode 5.x WeakRef implementation exposes swap(T*) for convenience,
// but its controller remains registered in WeakRefPool under the old pointer
// when the target changes. That is unsafe for texture replacement: a frame or
// sprite can then be looked up through a controller which names a different
// object, and the pool can release the wrong allocation. Build a fresh weak
// reference first, move the old one into a temporary so its destructor can
// perform the normal pool cleanup, and only then install the replacement.
template <class T>
void replaceWeakRef(geode::WeakRef<T>& slot, T* object) {
    geode::WeakRef<T> replacement(object);
    auto previous = std::move(slot);
    slot = std::move(replacement);
}

template <class T>
void replaceWeakRefIfChanged(geode::WeakRef<T>& slot, T* object) {
    // Locking first both validates a possibly-expired controller and avoids
    // rebuilding the pool controller on every CCSprite hook callback when
    // the association is unchanged.
    auto current = slot.lock();
    if (current.data() == object) return;
    replaceWeakRef(slot, object);
}

// A Geode WeakRef owns a temporary pool retain. That is useful for sprites
// and textures which already participate in the cache lifecycle, but it is
// the wrong lifetime primitive for a CCSpriteBatchNode: the pool retain can
// keep a batch alive while its children are being torn down, and the later
// pool check can re-enter Cocos during the batch destructor. Attach a tiny
// keyed object to the batch instead. Its shared state is invalidated by the
// keyed object's destructor without retaining the batch itself.
constexpr auto kBatchLifetimeKey =
    "snix.auto_texture_reloader.batch-lifetime-v1";

struct BatchLifetimeState {
    CCSpriteBatchNode* batch = nullptr;
};

class BatchLifetimeMarker final : public CCObject {
public:
    explicit BatchLifetimeMarker(std::shared_ptr<BatchLifetimeState> state)
      : m_state(std::move(state)) {}

    ~BatchLifetimeMarker() override {
        if (m_state) m_state->batch = nullptr;
    }

    std::shared_ptr<BatchLifetimeState> state() const {
        return m_state;
    }

private:
    std::shared_ptr<BatchLifetimeState> m_state;
};

} // namespace

namespace atr::sprite_refresh {

namespace {

enum class SpriteMode : std::uint8_t {
    TextureRect,
    FullTexture,
    DisplayFrame,
};

struct Entry {
    CCSprite* key = nullptr;
    geode::WeakRef<CCSprite> sprite;
    geode::WeakRef<CCTexture2D> texture;
    // CCSprite's native batch pointer is weak and can outlive the batch's
    // allocation when a retained sprite survives batch teardown. Keep only a
    // non-retaining lifetime token captured by setBatchNode; never rediscover
    // an arbitrary batch through getBatchNode during refresh.
    std::weak_ptr<BatchLifetimeState> batchLifetime;
    bool hasBatch = false;
    // CCSprite does not retain the frame passed to setDisplayFrame. Keep the
    // displayed frame alive with the sprite registration so a removed plist
    // entry can still be blanked safely before its cache reference disappears.
    geode::Ref<CCSpriteFrame> frame;
    SpriteMode mode = SpriteMode::TextureRect;
    CCRect rect{};
    CCSize untrimmedSize{};
    bool rotated = false;
    // A sprite created from an explicit rect remains tied to that rect even
    // when its backing texture is resized. This is what preserves sliced and
    // tiled sprites instead of silently making them full-texture sprites.
    bool manualRect = false;
    CCTexture2D* textureKey = nullptr;
    std::string frameName;
};

struct BeforeTexture {
    geode::WeakRef<CCTexture2D> texture;
    CCSize size{};
};

struct TextureAction {
    geode::Ref<CCSprite> sprite;
    geode::Ref<CCSpriteFrame> frame;
    SpriteMode mode = SpriteMode::TextureRect;
    CCRect rect{};
    CCSize untrimmedSize{};
    bool rotated = false;
    bool manualRect = false;
    std::string frameName;
    bool blank = false;
};

using SpriteSet = std::unordered_set<CCSprite*>;
using EntryList = std::list<Entry>;
using EntryIterator = EntryList::iterator;

class Registry final {
public:
    void beginReload() {
        // Flip the guard before releasing any retained frame or weak-ref
        // state. Destructors and cache hooks can re-enter this translation
        // unit while the old registry objects are being destroyed; they must
        // observe the suspended state and leave the half-reloaded caches
        // alone.
        m_suspended = true;

        // Swap with empty containers so the live registry is empty before the
        // old entries are destroyed. Entry::frame is a strong reference and
        // can release a cache object whose destructor re-enters Cocos2d.
        // Keeping destruction after the swap makes those callbacks harmless.
        EntryList oldEntries;
        oldEntries.swap(m_entries);
        std::list<BeforeTexture> oldBefore;
        oldBefore.swap(m_before);
        std::unordered_set<CCSpriteBatchNode*> oldFailures;
        oldFailures.swap(m_reportedBatchFailures);

        auto oldSpriteIndex = std::move(m_spriteIndex);
        auto oldTextureIndex = std::move(m_textureIndex);
        auto oldFrameIndex = std::move(m_frameIndex);
        auto oldNameIndex = std::move(m_nameIndex);
        m_pruneCursorReady = false;
        m_beforeCursorReady = false;

        oldFailures.clear();
        oldSpriteIndex.clear();
        oldTextureIndex.clear();
        oldFrameIndex.clear();
        oldNameIndex.clear();
        oldBefore.clear();
        oldEntries.clear();
    }

    void endReload() {
        // Clear this before the caller constructs the replacement scene. All
        // CCSprite hooks in that construction path should register normally.
        m_suspended = false;
    }

    bool suspended() const {
        return m_suspended;
    }

    RefreshStats stats() const {
        return m_stats;
    }

    void resetStats() {
        m_stats = {};
    }

    void captureBefore(CCTexture2D* texture) {
        if (m_suspended || !texture) return;

        auto current = textureSize(texture);
        for (auto& before : m_before) {
            auto tracked = before.texture.lock();
            if (tracked && tracked.data() == texture) {
                before.size = current;
                return;
            }
        }

        BeforeTexture before;
        replaceWeakRef(before.texture, texture);
        before.size = current;
        m_before.push_back(std::move(before));
        if (!m_beforeCursorReady) {
            m_beforeCursor = m_before.begin();
            m_beforeCursorReady = true;
        }
    }

    void captureDisplayFrame(CCSprite* sprite, CCSpriteFrame* frame,
                             char const* requestedName) {
        if (m_suspended || !sprite) return;
        auto* entry = find(sprite);
        if (!frame) {
            // setDisplayFrame(nullptr) is used by a few Cocos helpers while
            // changing modes. Keep a texture registration if one exists, but
            // never retain a stale frame association.
            if (entry) {
                setEntryFrame(*entry, nullptr);
                setEntryFrameName(*entry, std::string{});
                if (auto* texture = sprite->getTexture()) {
                    setEntryTexture(*entry, texture);
                    entry->mode = SpriteMode::TextureRect;
                    entry->rect = sprite->getTextureRect();
                    entry->untrimmedSize = entry->rect.size;
                    entry->rotated = sprite->isTextureRectRotated();
                    entry->manualRect = true;
                }
            }
            return;
        }

        auto* texture = frame->getTexture();
        if (!entry) entry = &newEntry(sprite);
        replaceWeakRefIfChanged(entry->sprite, sprite);
        setEntryFrame(*entry, frame);
        setEntryTexture(*entry, texture);
        entry->mode = SpriteMode::DisplayFrame;
        entry->rect = frame->getRect();
        entry->untrimmedSize = frame->getOriginalSize();
        entry->rotated = frame->isRotated();
        entry->manualRect = false;
        auto const& frameName = frame->getFrameName();
        setEntryFrameName(*entry, requestedName && *requestedName
            ? std::string(requestedName) : std::string(frameName.c_str()));
    }

    void captureBatch(CCSprite* sprite, CCSpriteBatchNode* batch) {
        if (m_suspended || !sprite) return;

        auto* entry = find(sprite);
        if (!entry) entry = &newEntry(sprite);

        if (!batch) {
            entry->batchLifetime.reset();
            entry->hasBatch = false;
            return;
        }

        std::shared_ptr<BatchLifetimeState> state;
        auto* existing = batch->getUserObject(kBatchLifetimeKey);
        if (auto* marker = geode::cast::typeinfo_cast<BatchLifetimeMarker*>(existing)) {
            state = marker->state();
        } else if (existing) {
            // Never overwrite another mod's keyed user object. Marking this
            // association as tracked but unresolvable makes all refresh
            // paths skip it safely until the native setter reports a new
            // batch identity.
            entry->batchLifetime.reset();
            entry->hasBatch = true;
            geode::log::warn(
                "AutoTextureReloader: batch lifetime key is already in use; "
                "skipping refresh for this batch"
            );
            return;
        } else {
            state = std::make_shared<BatchLifetimeState>();
            state->batch = batch;

            // setUserObject retains the marker. Release the construction
            // reference after installation so the marker is owned only by
            // the batch and its shared state is non-retaining here.
            auto* marker = new BatchLifetimeMarker(state);
            batch->setUserObject(kBatchLifetimeKey, marker);
            marker->release();
        }

        if (!state || state->batch != batch) {
            entry->batchLifetime.reset();
            entry->hasBatch = true;
            return;
        }
        entry->batchLifetime = state;
        entry->hasBatch = true;
    }

    bool prepareDisplayFrame(CCSprite* sprite, CCSpriteFrame* frame) {
        if (m_suspended) return true;
        if (!sprite) return true;

        // A tracked batch must be locked before native Cocos is entered. An
        // expired token means the sprite survived its batch; letting the
        // native method inspect CCSprite's stale raw batch pointer would
        // recreate the crash this registry is meant to avoid. Sprites which
        // have never received setBatchNode remain ordinary standalone
        // sprites and keep the game's normal behavior.
        auto batch = batchAccess(sprite);
        if (!batch.tracked) return true;
        if (!batch.value) return false;
        if (!frame) return true;

        // A batched sprite cannot accept a frame without a texture. Leave its
        // current quad untouched rather than entering Cocos with a sheet
        // mismatch; atlas removal is handled by applyFrame's explicit blank
        // path before this hook is reached.
        if (!frame->getTexture()) return false;
        // CCSpriteBatchNode::getTexture() immediately dereferences its
        // m_pobTextureAtlas. During batch teardown the keyed lifetime marker
        // is still alive while the atlas field has already been cleared, so
        // reject that half-destroyed state before calling getTexture().
        if (!batch.value->m_pobTextureAtlas) return false;
        if (batch.value->getTexture() == frame->getTexture()) return true;

        // CCSprite::setDisplayFrame rejects a frame from a different sheet
        // once the sprite is batched. Preflight the migration before calling
        // into Cocos so an animation callback cannot leave a mismatched quad
        // or trip the native batch assertion.
        return prepareBatchTexture(
            sprite, batch.value.data(), frame->getTexture(), frame);
    }

    void captureTexture(CCSprite* sprite, CCTexture2D* texture, bool fullTexture) {
        if (m_suspended || !sprite) return;
        if (!texture) texture = sprite->getTexture();
        if (!texture) return;

        auto* entry = find(sprite);
        if (!entry) entry = &newEntry(sprite);
        replaceWeakRefIfChanged(entry->sprite, sprite);
        setEntryTexture(*entry, texture);
        setEntryFrame(*entry, nullptr);
        setEntryFrameName(*entry, std::string{});
        entry->mode = fullTexture ? SpriteMode::FullTexture : SpriteMode::TextureRect;
        entry->rect = sprite->getTextureRect();
        entry->untrimmedSize = entry->rect.size;
        entry->rotated = sprite->isTextureRectRotated();
        entry->manualRect = !fullTexture;

        // A texture may still be initializing when the hook runs. The next
        // refresh will fill this in from the live metadata, while preserving
        // the semantic full-texture flag.
        auto currentSize = textureSize(texture);
        if (fullTexture && validSize(currentSize)) {
            entry->rect = CCRectMake(0.f, 0.f,
                currentSize.width, currentSize.height);
            entry->untrimmedSize = currentSize;
            entry->rotated = false;
        }
    }

    void captureTextureRect(CCSprite* sprite, CCTexture2D* texture,
                            CCRect const& rect, bool rotated,
                            CCSize const& untrimmedSize, bool manual) {
        if (m_suspended || !sprite) return;
        if (!texture) texture = sprite->getTexture();
        if (!texture) return;

        auto* entry = find(sprite);
        if (!entry) entry = &newEntry(sprite);

        auto normalizedUntrimmed = validSize(untrimmedSize)
            ? untrimmedSize : rect.size;
        if (entry->mode == SpriteMode::DisplayFrame && entry->frame
            && entry->frame->getTexture() == texture
            && sameRect(entry->frame->getRect(), rect)
            && entry->frame->isRotated() == rotated
            && (sameSize(entry->frame->getOriginalSize(), normalizedUntrimmed)
                || !validSize(rect.size))) {
            // CCSprite's flip and refresh helpers rebuild the same quad by
            // calling setTextureRect. Keep the frame identity/name in that
            // case so a later atlas update still reaches this sprite.
            replaceWeakRefIfChanged(entry->sprite, sprite);
            setEntryTexture(*entry, texture);
            entry->rect = rect;
            entry->untrimmedSize = normalizedUntrimmed;
            entry->rotated = rotated;
            entry->manualRect = false;
            return;
        }

        if (entry->mode == SpriteMode::FullTexture && !rotated
            && samePoint(rect.origin, CCPointZero)) {
            auto size = textureSize(texture);
            if (validSize(size) && sameSize(rect.size, size)
                && sameSize(normalizedUntrimmed, rect.size)) {
                // Preserve the semantic full-texture registration when a
                // flip helper refreshes the unchanged full rect.
                replaceWeakRefIfChanged(entry->sprite, sprite);
                setEntryTexture(*entry, texture);
                entry->rect = rect;
                entry->untrimmedSize = normalizedUntrimmed;
                entry->rotated = false;
                entry->manualRect = false;
                return;
            }
        }

        replaceWeakRefIfChanged(entry->sprite, sprite);
        setEntryTexture(*entry, texture);
        setEntryFrame(*entry, nullptr);
        setEntryFrameName(*entry, std::string{});
        entry->mode = SpriteMode::TextureRect;
        entry->rect = rect;
        entry->untrimmedSize = normalizedUntrimmed;
        entry->rotated = rotated;
        entry->manualRect = manual;
    }

    void changeTexture(CCTexture2D* texture, CCSize oldSize, CCSize newSize) {
        if (m_suspended || !texture) return;
        m_reportedBatchFailures.clear();

        auto before = takeBefore(texture);
        if (!validSize(oldSize) && before.has_value()) oldSize = *before;
        if (!validSize(oldSize)) oldSize = textureSize(texture);

        auto liveSize = textureSize(texture);
        if (!validSize(newSize) || (validSize(liveSize) && !sameSize(liveSize, oldSize))) {
            newSize = validSize(liveSize) ? liveSize : newSize;
        }
        if (!validSize(newSize)) newSize = oldSize;

        SpriteSet candidates;
        collectTextureCandidates(texture, candidates);
        m_stats.actionCandidates += candidates.size();

        std::vector<TextureAction> actions;
        actions.reserve(candidates.size());
        for (auto* spriteKey : candidates) {
            auto* entry = find(spriteKey);
            if (!entry) continue;
            auto sprite = entry->sprite.lock();
            if (!sprite) continue;

            TextureAction action;
            action.sprite = std::move(sprite);
            action.frame = entry->frame;
            action.mode = entry->mode;
            action.rect = entry->rect;
            action.untrimmedSize = entry->untrimmedSize;
            action.rotated = entry->rotated;
            action.manualRect = entry->manualRect;
            action.frameName = entry->frameName;
            actions.push_back(std::move(action));
        }

        for (auto& action : actions) {
            auto* sprite = action.sprite.data();
            if (!sprite) continue;

            // Hold a valid batch for the complete native setter call. A
            // retained sprite may carry a stale native batch pointer after
            // the batch has been released; in that case leave its old quad
            // untouched instead of entering Cocos with the dangling link.
            auto batch = batchAccess(sprite);
            if (batch.unknown || (batch.tracked && !batch.value)) continue;

            if (action.mode == SpriteMode::DisplayFrame) {
                auto frame = resolveFrame(action.frame, action.frameName, texture);
                if (!frame) continue;
                ++m_stats.actionsApplied;
                applyFrame(sprite, frame, action.frameName);
                continue;
            }

            if (action.mode == SpriteMode::FullTexture) {
                if (!prepareBatchTexture(sprite, texture)) continue;
                auto rect = CCRectMake(0.f, 0.f, newSize.width, newSize.height);
                sprite->setTextureRect(rect, false, newSize);
                // The setTextureRect hook quite correctly sees an explicit
                // rect. Restore the stronger full-texture invariant afterward.
                captureTexture(sprite, texture, true);
                ++m_stats.actionsApplied;
                continue;
            }

            // Explicit/manual rects retain their exact geometry. This is
            // essential for tiled, sliced, and custom batch sprites.
            if (!prepareBatchTexture(sprite, texture)) continue;
            auto rect = action.rect;
            auto untrimmed = validSize(action.untrimmedSize)
                ? action.untrimmedSize : rect.size;
            sprite->setTextureRect(rect, action.rotated, untrimmed);
            captureTextureRect(sprite, texture, rect, action.rotated, untrimmed,
                               action.manualRect);
            ++m_stats.actionsApplied;
        }
    }

    void applyAtlas(CCTexture2D* texture) {
        if (m_suspended) return;
        applyAtlasChanges(texture, {}, {});
    }

    void applyAtlasChanges(CCTexture2D* texture,
                           std::vector<CCSpriteFrame*> const& changedFrames,
                           std::vector<std::string> const& changedNames) {
        if (m_suspended) return;
        m_reportedBatchFailures.clear();

        SpriteSet candidates;
        // A commit report carries the exact identities that changed. Keep
        // this path narrow when either list is populated so a large atlas
        // update does not fall back to scanning every tracked frame/name.
        // With no report, retain the texture-only compatibility behavior.
        if (changedFrames.empty() && changedNames.empty()) {
            collectTextureCandidates(texture, candidates);
        }
        for (auto* frame : changedFrames) addFrameCandidates(frame, candidates);
        for (auto const& name : changedNames) addNameCandidates(name, candidates);
        if (!texture && changedFrames.empty() && changedNames.empty()) {
            for (auto const& entry : m_entries) candidates.insert(entry.key);
        }
        m_stats.actionCandidates += candidates.size();

        std::vector<TextureAction> actions;
        actions.reserve(candidates.size());
        for (auto* spriteKey : candidates) {
            auto* entry = find(spriteKey);
            if (!entry || entry->mode != SpriteMode::DisplayFrame) continue;

            auto current = entry->frame;
            auto replacement = lookupFrame(entry->frameName);
            auto const requestedNameMissing = !entry->frameName.empty()
                && !replacement && current
                && validSize(current->getRect().size);
            if (replacement && (!current || replacement.data() != current.data())) {
                // A plist commit may replace the cache object while an
                // animation still retains the old frame. Prefer the cache's
                // current named identity when it belongs to this texture.
                if (texture && replacement->getTexture() != texture) {
                    replacement = nullptr;
                }
            }

            auto selected = replacement ? replacement : current;
            if (!selected) continue;
            // Atlas commits can deliberately clear a removed frame before
            // deleting its cache entry. Keep that zeroed frame eligible even
            // though its old texture no longer matches the replacement sheet;
            // reapplying it prevents the sprite from showing an unrelated
            // region at the old UV coordinates.
            auto const hasGeometry = selected->getTexture()
                && validSize(selected->getRect().size);
            if (texture && selected->getTexture() != texture && hasGeometry) continue;

            auto sprite = entry->sprite.lock();
            if (!sprite) continue;

            TextureAction action;
            action.sprite = std::move(sprite);
            action.frame = std::move(selected);
            action.mode = SpriteMode::DisplayFrame;
            action.frameName = entry->frameName;
            action.blank = requestedNameMissing;
            actions.push_back(std::move(action));
        }

        for (auto& action : actions) {
            auto* sprite = action.sprite.data();
            auto* frame = action.frame.data();
            if (!sprite || !frame) continue;
            ++m_stats.actionsApplied;
            applyFrame(sprite, frame, action.frameName, action.blank);
        }
    }

    void refresh() {
        if (m_suspended) return;
        // Resource changes are applied explicitly through changeTexture and
        // applyAtlas. The periodic tick is intentionally only a registry
        // maintenance pass; walking every retained sprite here would turn a
        // large level into a per-tick scene scan.
        prune();
    }

private:
    void addTextureCandidate(CCTexture2D* texture, CCSprite* sprite) {
        if (texture && sprite) m_textureIndex[texture].insert(sprite);
    }

    void removeTextureCandidate(CCTexture2D* texture, CCSprite* sprite) {
        if (!texture || !sprite) return;
        auto found = m_textureIndex.find(texture);
        if (found == m_textureIndex.end()) return;
        found->second.erase(sprite);
        if (found->second.empty()) m_textureIndex.erase(found);
    }

    void addFrameCandidate(CCSpriteFrame* frame, CCSprite* sprite) {
        if (frame && sprite) m_frameIndex[frame].insert(sprite);
    }

    void removeFrameCandidate(CCSpriteFrame* frame, CCSprite* sprite) {
        if (!frame || !sprite) return;
        auto found = m_frameIndex.find(frame);
        if (found == m_frameIndex.end()) return;
        found->second.erase(sprite);
        if (found->second.empty()) m_frameIndex.erase(found);
    }

    void addNameCandidate(std::string const& name, CCSprite* sprite) {
        if (!name.empty() && sprite) m_nameIndex[name].insert(sprite);
    }

    void removeNameCandidate(std::string const& name, CCSprite* sprite) {
        if (name.empty() || !sprite) return;
        auto found = m_nameIndex.find(name);
        if (found == m_nameIndex.end()) return;
        found->second.erase(sprite);
        if (found->second.empty()) m_nameIndex.erase(found);
    }

    void setEntryTexture(Entry& entry, CCTexture2D* texture) {
        auto current = entry.texture.lock();
        if (entry.textureKey == texture && current.data() == texture) return;

        removeTextureCandidate(entry.textureKey, entry.key);
        replaceWeakRefIfChanged(entry.texture, texture);
        entry.textureKey = texture;
        addTextureCandidate(texture, entry.key);
    }

    void setEntryFrame(Entry& entry, CCSpriteFrame* frame) {
        auto* current = entry.frame.data();
        if (current == frame) return;

        removeFrameCandidate(current, entry.key);
        entry.frame = frame;
        addFrameCandidate(frame, entry.key);
    }

    void setEntryFrameName(Entry& entry, std::string name) {
        if (entry.frameName == name) return;

        removeNameCandidate(entry.frameName, entry.key);
        entry.frameName = std::move(name);
        addNameCandidate(entry.frameName, entry.key);
    }

    void addIndexSet(SpriteSet& output, SpriteSet const& input) const {
        output.insert(input.begin(), input.end());
    }

    void addFrameCandidates(CCSpriteFrame* frame, SpriteSet& output) const {
        if (!frame) return;
        if (auto found = m_frameIndex.find(frame); found != m_frameIndex.end()) {
            addIndexSet(output, found->second);
        }
    }

    void addNameCandidates(std::string const& name, SpriteSet& output) const {
        if (auto found = m_nameIndex.find(name); found != m_nameIndex.end()) {
            addIndexSet(output, found->second);
        }
    }

    void collectTextureCandidates(CCTexture2D* texture, SpriteSet& output) const {
        if (!texture) return;

        if (auto found = m_textureIndex.find(texture); found != m_textureIndex.end()) {
            addIndexSet(output, found->second);
        }

        // Frames are mutated in place by the atlas transaction, so their
        // current texture can move away from Entry::textureKey before the
        // next hook callback updates the reverse index. Inspect the frame and
        // name indexes only; the expensive sprite work remains candidate-only.
        for (auto const& [frame, sprites] : m_frameIndex) {
            if (frame && frame->getTexture() == texture) {
                addIndexSet(output, sprites);
            }
        }
        for (auto const& [name, sprites] : m_nameIndex) {
            auto frame = directFrameByName(name.c_str());
            if (frame && frame->getTexture() == texture) {
                addIndexSet(output, sprites);
            }
        }
    }

    struct BatchAccess {
        bool tracked = false;
        bool unknown = false;
        geode::Ref<CCSpriteBatchNode> value;
    };

    BatchAccess batchAccess(CCSprite* sprite) {
        if (!sprite) return {};
        auto* entry = find(sprite);
        auto* observedBatch = sprite->m_pobBatchNode;
        if (!entry || !entry->hasBatch) {
            // The raw field is only compared. Never adopt or dereference an
            // untracked batch pointer; auto refresh paths use `unknown` to
            // skip it while ordinary engine calls retain their behavior.
            if (observedBatch) return {false, true, {}};
            return {};
        }

        BatchAccess result;
        result.tracked = true;

        auto state = entry->batchLifetime.lock();
        if (!state || !state->batch || observedBatch != state->batch) {
            return result;
        }

        // Read the inline atlas field before constructing a Ref. If this is a
        // re-entrant callback from the batch destructor, retaining an object
        // whose reference count is already being torn down would be unsafe.
        auto* rawBatch = state->batch;
        if (rawBatch->retainCount() == 0 || !rawBatch->m_pobTextureAtlas) {
            return result;
        }

        // The token establishes identity without retaining the batch. Once
        // it is validated, this short-lived Ref prevents destruction during
        // the native operation which follows.
        auto value = geode::Ref<CCSpriteBatchNode>(rawBatch);
        if (!value.data() || !value->m_pobTextureAtlas) return result;
        result.value = std::move(value);
        return result;
    }

    void applyFrame(CCSprite* sprite, CCSpriteFrame* frame,
                    std::string const& requestedName, bool forceBlank = false) {
        if (!sprite || !frame) return;

        // Keep the batch alive across the complete native quad update. The
        // token is deliberately non-retaining, so this Ref is the narrow
        // operation guard rather than part of registry lifetime.
        auto batch = batchAccess(sprite);
        if (batch.unknown || (batch.tracked && !batch.value)) return;

        // A removed atlas frame is intentionally kept alive by Entry while
        // the cache commit clears it. A null texture or zero-sized geometry
        // is enough to make Cocos stop drawing this sprite and avoids asking
        // setDisplayFrame to build UVs from a freed or newly packed sheet.
        // Treat a zero-sized frame as blank even when the atlas agent leaves
        // its old texture attached for retained animations.
        if (forceBlank || !frame->getTexture() || !validSize(frame->getRect().size)) {
            // A batch node must keep one texture for every child. Leave its
            // texture attached and collapse this child's quad when an atlas
            // entry is removed. Cocos replaces a null standalone texture
            // with its default white texture, so use the same zero-rect path
            // for both standalone and batched sprites.
            sprite->setTextureRect(CCRectMake(0.f, 0.f, 0.f, 0.f), false,
                                    CCSizeMake(0.f, 0.f));
            captureDisplayFrame(
                sprite, frame,
                requestedName.empty() ? nullptr : requestedName.c_str()
            );
            return;
        }

        if (!prepareBatchTexture(sprite, frame->getTexture(), frame)) return;

        sprite->setDisplayFrame(frame);
        // Keep this explicit postcondition even if another mod has a
        // CCSprite hook which short-circuits the virtual call.
        captureDisplayFrame(
            sprite, frame,
            requestedName.empty() ? nullptr : requestedName.c_str()
        );
    }

    bool prepareBatchTexture(CCSprite* sprite, CCTexture2D* texture,
                             CCSpriteFrame* overrideFrame = nullptr) {
        if (!sprite || !texture) return true;
        auto batch = batchAccess(sprite);
        if (batch.unknown) return false;
        if (!batch.tracked) return true;
        if (!batch.value) return false;
        if (!batch.value->m_pobTextureAtlas) return false;
        return prepareBatchTexture(
            sprite, batch.value.data(), texture, overrideFrame);
    }

    bool prepareBatchTexture(CCSprite* sprite, CCSpriteBatchNode* batch,
                             CCTexture2D* texture,
                             CCSpriteFrame* overrideFrame = nullptr) {
        if (!sprite || !batch || !texture) return true;
        // getTexture() is an inline call through m_pobTextureAtlas. The
        // lifetime token may still be present during CCSpriteBatchNode's
        // derived destructor, after that field has been cleared.
        if (!batch->m_pobTextureAtlas) return false;
        if (batch->getTexture() == texture) {
            return true;
        }

        // Cocos2d requires one texture for every child in a batch. Migrate a
        // batch only when every tracked child already points to the same new
        // sheet; mixed batches stay untouched and retain their valid old UVs.
        // A texture-rect child is valid too when its tracked texture already
        // matches the target. Requiring DisplayFrame mode here would reject
        // otherwise safe batches which mix atlas sprites and explicit rects.
        auto* descendants = batch->getDescendants();
        if (!descendants) {
            reportBatchFailure(batch);
            return false;
        }

        std::vector<TextureAction> children;
        children.reserve(descendants->count());
        for (unsigned int i = 0; i < descendants->count(); ++i) {
            auto* child = geode::cast::typeinfo_cast<CCSprite*>(
                descendants->objectAtIndex(i));
            if (!child) {
                reportBatchFailure(batch);
                return false;
            }
            auto* entry = find(child);
            if (!entry) {
                reportBatchFailure(batch);
                return false;
            }

            auto childBatch = batchAccess(child);
            if (!childBatch.tracked || childBatch.unknown || !childBatch.value
                || childBatch.value.data() != batch) {
                reportBatchFailure(batch);
                return false;
            }

            auto const isOverride = child == sprite && overrideFrame;
            auto const usesTarget = isOverride
                ? frameUsesTexture(overrideFrame, texture)
                : entryUsesTexture(*entry, texture);
            if (!usesTarget) {
                reportBatchFailure(batch);
                return false;
            }

            TextureAction state;
            state.sprite = child;
            state.frame = entry->frame;
            state.mode = entry->mode;
            state.rect = entry->rect;
            state.untrimmedSize = entry->untrimmedSize;
            state.rotated = entry->rotated;
            state.manualRect = entry->manualRect;
            state.frameName = entry->frameName;
            if (isOverride) {
                state.frame = overrideFrame;
                state.mode = SpriteMode::DisplayFrame;
                state.rect = overrideFrame->getRect();
                state.untrimmedSize = overrideFrame->getOriginalSize();
                state.rotated = overrideFrame->isRotated();
                state.manualRect = false;
            }
            children.push_back(std::move(state));
        }

        // CCSpriteBatchNode::setTexture updates the atlas but Cocos2d 2.x
        // leaves each child's m_pobTexture pointing at the old sheet. Update
        // those retained pointers before rebuilding any child quads.
        batch->setTexture(texture);
        for (auto const& child : children) {
            auto* spriteChild = child.sprite.data();
            if (!spriteChild) continue;
            assignBatchTexture(spriteChild, texture);
        }
        for (auto const& child : children) {
            reapplyBatchChild(child, texture, batch);
        }
        return true;
    }

    bool frameUsesTexture(CCSpriteFrame* frame, CCTexture2D* texture) const {
        if (!frame || !texture) return false;
        // A zeroed frame is deliberately texture-neutral. Atlas removal keeps
        // its old texture alive for retained animations, but it has no UVs
        // and can safely share the migrated batch with the live children.
        return !validSize(frame->getRect().size)
            || frame->getTexture() == texture;
    }

    bool entryUsesTexture(Entry const& entry, CCTexture2D* texture) const {
        if (!texture) return false;
        if (entry.mode == SpriteMode::DisplayFrame) {
            return frameUsesTexture(entry.frame.data(), texture);
        }
        return entry.textureKey == texture;
    }

    void assignBatchTexture(CCSprite* sprite, CCTexture2D* texture) {
        if (!sprite || sprite->m_pobTexture == texture) return;
        if (texture) texture->retain();
        auto* oldTexture = sprite->m_pobTexture;
        sprite->m_pobTexture = texture;
        if (oldTexture) oldTexture->release();
    }

    void reapplyBatchChild(TextureAction const& state, CCTexture2D* texture,
                           CCSpriteBatchNode* expectedBatch) {
        auto* sprite = state.sprite.data();
        if (!sprite) return;

        // Re-check the token after the batch setter and before each child
        // setter. Other hooks can remove a child synchronously; never trust
        // the sprite's raw m_pobBatchNode after that transition.
        auto batch = batchAccess(sprite);
        if (!batch.tracked || batch.unknown || !batch.value
            || batch.value.data() != expectedBatch) return;

        if (state.mode == SpriteMode::DisplayFrame && state.frame) {
            auto* frame = state.frame.data();
            if (frameUsesTexture(frame, texture) && frame->getTexture() == texture
                && validSize(frame->getRect().size)) {
                // Use the native frame path after every child's texture
                // pointer has been migrated. It rebuilds the quad and also
                // restores trim offset/original-size state which a raw
                // setTextureRect call cannot represent.
                sprite->setDisplayFrame(frame);
            } else {
                sprite->setTextureRect(
                    CCRectMake(0.f, 0.f, 0.f, 0.f), false, CCSizeMake(0.f, 0.f)
                );
            }
            captureDisplayFrame(
                sprite, frame,
                state.frameName.empty() ? nullptr : state.frameName.c_str()
            );
            return;
        }

        auto rect = state.rect;
        auto untrimmed = validSize(state.untrimmedSize)
            ? state.untrimmedSize : rect.size;
        if (state.mode == SpriteMode::FullTexture) {
            auto size = textureSize(texture);
            if (validSize(size)) {
                rect = CCRectMake(0.f, 0.f, size.width, size.height);
                untrimmed = size;
            }
        }
        sprite->setTextureRect(rect, state.rotated, untrimmed);
        if (state.mode == SpriteMode::FullTexture) {
            captureTexture(sprite, texture, true);
        } else {
            captureTextureRect(sprite, texture, rect, state.rotated, untrimmed,
                               state.manualRect);
        }
    }

    void reportBatchFailure(CCSpriteBatchNode* batch) {
        if (!batch || !m_reportedBatchFailures.insert(batch).second) return;
        geode::log::warn(
            "AutoTextureReloader: skipped a sprite refresh in a mixed or "
            "untracked CCSpriteBatchNode; batch children must use one texture"
        );
    }

    Entry* find(CCSprite* sprite) {
        auto found = m_spriteIndex.find(sprite);
        if (found == m_spriteIndex.end()) return nullptr;
        auto entry = found->second;
        // A Cocos allocation can reuse an address before the periodic prune
        // pass runs. Never let a new sprite inherit the old object's frame or
        // texture association through the raw-pointer index.
        if (!entry->sprite.valid()) {
            removeEntry(entry);
            return nullptr;
        }
        return std::addressof(*entry);
    }

    Entry& newEntry(CCSprite* sprite) {
        auto found = m_spriteIndex.find(sprite);
        if (found != m_spriteIndex.end()) return *found->second;

        m_entries.emplace_back();
        auto entry = std::prev(m_entries.end());
        entry->key = sprite;
        replaceWeakRefIfChanged(entry->sprite, sprite);
        m_spriteIndex.emplace(sprite, entry);
        if (!m_pruneCursorReady || m_pruneCursor == m_entries.end()) {
            m_pruneCursor = m_entries.begin();
            m_pruneCursorReady = true;
        }
        return *entry;
    }

    geode::Ref<CCSpriteFrame> lookupFrame(std::string const& name) const {
        if (name.empty()) return nullptr;
        return directFrameByName(name.c_str());
    }

    geode::Ref<CCSpriteFrame> resolveFrame(geode::Ref<CCSpriteFrame> frame,
                                           std::string const& name,
                                           CCTexture2D* texture) const {
        auto replacement = lookupFrame(name);
        if (replacement && (!texture || replacement->getTexture() == texture)) {
            return replacement;
        }
        if (frame && (!texture || frame->getTexture() == texture)) return frame;
        return nullptr;
    }

    std::optional<CCSize> takeBefore(CCTexture2D* texture) {
        for (auto found = m_before.begin(); found != m_before.end();) {
            auto current = found->texture.lock();
            if (!current) {
                auto next = std::next(found);
                removeBefore(found);
                found = next;
                continue;
            }
            if (current.data() != texture) {
                ++found;
                continue;
            }
            auto size = found->size;
            removeBefore(found);
            return size;
        }
        return std::nullopt;
    }

    void removeBefore(std::list<BeforeTexture>::iterator found) {
        auto next = std::next(found);
        if (m_beforeCursorReady && m_beforeCursor == found) {
            m_beforeCursor = next;
        }
        m_before.erase(found);
        if (m_before.empty()) {
            m_beforeCursorReady = false;
        } else if (m_beforeCursor == m_before.end()) {
            m_beforeCursor = m_before.begin();
            m_beforeCursorReady = true;
        }
    }

    void removeEntry(EntryIterator found) {
        if (found == m_entries.end()) return;
        auto next = std::next(found);
        auto* sprite = found->key;
        removeTextureCandidate(found->textureKey, sprite);
        removeFrameCandidate(found->frame.data(), sprite);
        removeNameCandidate(found->frameName, sprite);
        m_spriteIndex.erase(sprite);
        if (m_pruneCursorReady && m_pruneCursor == found) {
            m_pruneCursor = next;
        }
        m_entries.erase(found);
        if (m_entries.empty()) {
            m_pruneCursorReady = false;
        } else if (m_pruneCursor == m_entries.end()) {
            m_pruneCursor = m_entries.begin();
            m_pruneCursorReady = true;
        }
        ++m_stats.pruneRemoved;
    }

    void prune() {
        // Keep both queues making progress. A level can retain many live
        // sprites while a failed/replaced texture stream accumulates short
        // lived BeforeTexture records; one queue must not starve the other.
        constexpr std::size_t kEntryBudget = 28;
        constexpr std::size_t kBeforeBudget = 4;
        auto entryBudget = std::min<std::size_t>(kEntryBudget, m_entries.size());

        while (entryBudget != 0 && !m_entries.empty()) {
            if (!m_pruneCursorReady || m_pruneCursor == m_entries.end()) {
                m_pruneCursor = m_entries.begin();
                m_pruneCursorReady = true;
            }
            auto current = m_pruneCursor;
            auto next = std::next(current);
            ++m_stats.pruneVisited;
            --entryBudget;

            if (!current->sprite.valid()) {
                removeEntry(current);
            } else {
                // Locking weak references during pruning lets Geode release
                // objects from its weak pool once their strong owners vanish.
                (void)current->sprite.lock();
                (void)current->texture.lock();
                // Batch identity is a non-retaining token. Locking it drops
                // expired shared control blocks without touching the batch.
                (void)current->batchLifetime.lock();
                m_pruneCursor = next;
                if (m_pruneCursor == m_entries.end()) {
                    m_pruneCursor = m_entries.begin();
                }
            }
        }

        // BeforeTexture is short-lived and independent from the sprite list,
        // but use the same cap so a pathological stream of failed uploads
        // cannot turn refresh into an unbounded cleanup pass.
        auto beforeBudget = kBeforeBudget;
        while (beforeBudget != 0 && !m_before.empty()) {
            if (!m_beforeCursorReady || m_beforeCursor == m_before.end()) {
                m_beforeCursor = m_before.begin();
                m_beforeCursorReady = true;
            }
            auto current = m_beforeCursor;
            auto next = std::next(current);
            ++m_stats.pruneVisited;
            --beforeBudget;
            if (!current->texture.valid()) {
                removeBefore(current);
            } else {
                (void)current->texture.lock();
                m_beforeCursor = next;
                if (m_beforeCursor == m_before.end()) {
                    m_beforeCursor = m_before.begin();
                }
            }
        }
    }

    EntryList m_entries;
    std::unordered_map<CCSprite*, EntryIterator> m_spriteIndex;
    std::unordered_map<CCTexture2D*, SpriteSet> m_textureIndex;
    std::unordered_map<CCSpriteFrame*, SpriteSet> m_frameIndex;
    std::unordered_map<std::string, SpriteSet> m_nameIndex;
    EntryIterator m_pruneCursor{};
    bool m_pruneCursorReady = false;
    std::list<BeforeTexture> m_before;
    std::list<BeforeTexture>::iterator m_beforeCursor{};
    bool m_beforeCursorReady = false;
    std::unordered_set<CCSpriteBatchNode*> m_reportedBatchFailures;
    RefreshStats m_stats;
    bool m_suspended = false;
};

Registry& registry() {
    // Ref and WeakRef destructors call into Cocos/Geode. Match the weak pool's
    // process lifetime rather than relying on cross-module CRT teardown order.
    // Normal pruning and beginReload release entries while the engine is alive.
    static auto* instance = new Registry();
    return *instance;
}

} // namespace

void beginReload() {
    registry().beginReload();
}

void endReload() {
    registry().endReload();
}

bool isReloading() {
    return registry().suspended();
}

void captureBefore(CCTexture2D* texture) {
    registry().captureBefore(texture);
}

void changeTexture(CCTexture2D* texture, CCSize oldSize, CCSize newSize) {
    registry().changeTexture(texture, oldSize, newSize);
}

void applyAtlas(CCTexture2D* texture) {
    registry().applyAtlas(texture);
}

void applyAtlasChanges(CCTexture2D* texture,
                       std::vector<CCSpriteFrame*> const& changedFrames,
                       std::vector<std::string> const& changedNames) {
    registry().applyAtlasChanges(texture, changedFrames, changedNames);
}

void refresh() {
    registry().refresh();
}

RefreshStats stats() {
    return registry().stats();
}

void resetStats() {
    registry().resetStats();
}

void captureDisplayFrame(CCSprite* sprite, CCSpriteFrame* frame,
                         char const* requestedName) {
    registry().captureDisplayFrame(sprite, frame, requestedName);
}

void captureBatch(CCSprite* sprite, CCSpriteBatchNode* batch) {
    registry().captureBatch(sprite, batch);
}

bool prepareDisplayFrame(CCSprite* sprite, CCSpriteFrame* frame) {
    return registry().prepareDisplayFrame(sprite, frame);
}

void captureTexture(CCSprite* sprite, CCTexture2D* texture, bool fullTexture) {
    registry().captureTexture(sprite, texture, fullTexture);
}

void captureTextureRect(CCSprite* sprite, CCTexture2D* texture, CCRect const& rect,
                        bool rotated, CCSize const& untrimmedSize, bool manual) {
    registry().captureTextureRect(sprite, texture, rect, rotated, untrimmedSize, manual);
}

} // namespace atr::sprite_refresh

namespace {

// These hooks are loaded with the mod, so sprites created before the menu is
// opened (loading screens, cached atlas objects, and retained animations) are
// tracked as well. All registry calls are after the original Cocos method:
// this avoids interpreting setTextureRect calls made internally by
// setDisplayFrame as user-owned manual geometry.
class $modify(AutoTextureSpriteRefresh, CCSprite) {
    static void onModify(auto& self) {
        // The loader's fallback CCSprite factory replaces this implementation
        // instead of forwarding to the original. Run before that replacement
        // so the post-factory capture below can preserve the requested alias
        // key for later plist retargets.
        if (!self.setHookPriority(
                "cocos2d::CCSprite::createWithSpriteFrameName",
                geode::Priority::FirstPre
            )) {
            geode::log::error(
                "AutoTextureReloader: failed to prioritize the sprite-name factory hook"
            );
        }
    }

    static CCSprite* createWithSpriteFrameName(char const* name) {
        auto* sprite = CCSprite::createWithSpriteFrameName(name);
        if (sprite && !atr::sprite_refresh::isReloading()) {
            // The factory commonly calls createWithSpriteFrame directly,
            // bypassing initWithSpriteFrameName. Capture the original cache
            // key here so an alias remains resolvable after a plist commit.
            atr::sprite_refresh::captureDisplayFrame(
                sprite, directFrameByName(name), name
            );
        }
        return sprite;
    }

    void setBatchNode(CCSpriteBatchNode* batchNode) {
        CCSprite::setBatchNode(batchNode);
        if (!atr::sprite_refresh::isReloading()) {
            // The argument came from the native setter while the batch is
            // known to be live. Registry refreshes use the keyed lifetime
            // token installed here and never rediscover a raw batch pointer
            // through getBatchNode().
            atr::sprite_refresh::captureBatch(this, batchNode);
        }
    }

    bool initWithTexture(CCTexture2D* texture) {
        auto ok = CCSprite::initWithTexture(texture);
        if (ok && !atr::sprite_refresh::isReloading()) {
            atr::sprite_refresh::captureTexture(this, texture, true);
        }
        return ok;
    }

    bool initWithTexture(CCTexture2D* texture, CCRect const& rect) {
        auto ok = CCSprite::initWithTexture(texture, rect);
        if (ok && !atr::sprite_refresh::isReloading()) {
            // In the GD binary the one- and two-argument initializers are
            // commonly inline wrappers around this designated three-argument
            // path. Infer the semantic full-texture registration from the
            // resulting rect so createWithTexture(texture) still tracks a
            // later texture resize, while a real sub-rect stays manual.
            if (isFullTextureRect(texture, rect, false)) {
                atr::sprite_refresh::captureTexture(this, texture, true);
            } else {
                atr::sprite_refresh::captureTextureRect(
                    this, texture, rect, false, rect.size, false);
            }
        }
        return ok;
    }

    bool initWithTexture(CCTexture2D* texture, CCRect const& rect, bool rotated) {
        auto ok = CCSprite::initWithTexture(texture, rect, rotated);
        if (ok && !atr::sprite_refresh::isReloading()) {
            if (isFullTextureRect(texture, rect, rotated)) {
                atr::sprite_refresh::captureTexture(this, texture, true);
            } else {
                atr::sprite_refresh::captureTextureRect(
                    this, texture, rect, rotated, rect.size, false);
            }
        }
        return ok;
    }

    bool initWithSpriteFrame(CCSpriteFrame* frame) {
        auto ok = CCSprite::initWithSpriteFrame(frame);
        if (ok && !atr::sprite_refresh::isReloading()) {
            atr::sprite_refresh::captureDisplayFrame(this, frame);
        }
        return ok;
    }

    bool initWithSpriteFrameName(char const* name) {
        auto ok = CCSprite::initWithSpriteFrameName(name);
        if (ok && !atr::sprite_refresh::isReloading()) {
            atr::sprite_refresh::captureDisplayFrame(
                this, directFrameByName(name), name);
        }
        return ok;
    }

    void setTextureRect(CCRect const& rect) {
        CCSprite::setTextureRect(rect);
        if (!atr::sprite_refresh::isReloading()) {
            atr::sprite_refresh::captureTextureRect(
                this, this->getTexture(), rect, false, rect.size, true);
        }
    }

    void setTextureRect(CCRect const& rect, bool rotated, CCSize const& untrimmedSize) {
        CCSprite::setTextureRect(rect, rotated, untrimmedSize);
        if (!atr::sprite_refresh::isReloading()) {
            atr::sprite_refresh::captureTextureRect(
                this, this->getTexture(), rect, rotated, untrimmedSize, true);
        }
    }

    void setDisplayFrame(CCSpriteFrame* frame) {
        if (!atr::sprite_refresh::prepareDisplayFrame(this, frame)) return;
        CCSprite::setDisplayFrame(frame);
        if (!atr::sprite_refresh::isReloading()) {
            atr::sprite_refresh::captureDisplayFrame(this, frame);
        }
    }

};

// Geometry Dash's native frame-cache lookup does not consistently resolve
// alias dictionaries on every creation path. Resolve keys already present in
// the live dictionaries before delegating unknown names to the game's normal
// fallback behavior.
class $modify(AutoTextureFrameCacheAliases, CCSpriteFrameCache) {
    CCSpriteFrame* spriteFrameByName(char const* name) {
        if (!atr::sprite_refresh::isReloading()) {
            if (auto* frame = directFrameByName(name)) return frame;
        }
        return CCSpriteFrameCache::spriteFrameByName(name);
    }
};

} // namespace
