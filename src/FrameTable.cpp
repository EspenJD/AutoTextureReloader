#include "FrameTable.hpp"

#include "Paths.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

using namespace cocos2d;

namespace atr {
namespace {

/** Look up a dictionary entry without the temporary string that objectForKey needs. */
CCObject* lookup(CCDictionary* dictionary, std::string_view name) {
    // Cocos truncates longer keys; it cannot contain this one.
    if (!dictionary || !dictionary->m_pElements || name.empty() || name.size() >= 256) return nullptr;
    CCDictElement* element = nullptr;
    HASH_FIND(hh, dictionary->m_pElements, name.data(), static_cast<unsigned>(name.size()), element);
    return element ? element->getObject() : nullptr;
}

CCSpriteFrame* cachedFrame(CCSpriteFrameCache* cache, std::string_view name) {
    return static_cast<CCSpriteFrame*>(lookup(cache->m_pSpriteFrames, name));
}

std::string_view cachedAlias(CCSpriteFrameCache* cache, std::string_view name) {
    auto const target = geode::cast::typeinfo_cast<CCString*>(lookup(cache->m_pSpriteFramesAliases, name));
    return target ? std::string_view(target->getCString()) : std::string_view();
}

std::string stringIn(CCDictionary* dictionary, char const* key) {
    auto const value = dictionary ? geode::cast::typeinfo_cast<CCString*>(dictionary->objectForKey(key)) : nullptr;
    return value ? value->getCString() : "";
}

bool matches(CCSpriteFrame* frame, FrameGeometry const& geometry, CCTexture2D* texture) {
    auto const& rect = frame->m_obRectInPixels;
    auto const& offset = frame->m_obOffsetInPixels;
    auto const& size = frame->m_obOriginalSizeInPixels;
    return frame->m_pobTexture == texture && frame->m_bRotated == geometry.rotated
        && rect.origin.x == geometry.x && rect.origin.y == geometry.y
        && rect.size.width == geometry.width && rect.size.height == geometry.height
        && offset.x == geometry.offsetX && offset.y == geometry.offsetY
        && size.width == geometry.sourceWidth && size.height == geometry.sourceHeight;
}

void write(CCSpriteFrame* frame, FrameGeometry const& geometry) {
    auto const scale = CC_CONTENT_SCALE_FACTOR();
    CCSize const size(geometry.sourceWidth, geometry.sourceHeight);
    frame->setRectInPixels(CCRect(geometry.x, geometry.y, geometry.width, geometry.height));
    frame->setOffsetInPixels(CCPoint(geometry.offsetX, geometry.offsetY));
    frame->setRotated(geometry.rotated);
    // Unlike the setters above, this one does not derive the size in points.
    frame->setOriginalSizeInPixels(size);
    frame->setOriginalSize(CCSize(size.width / scale, size.height / scale));
}

} // namespace

FrameLook FrameLook::of(CCSpriteFrame* frame) {
    if (!frame) return {};
    return {frame->m_pobTexture, frame->m_obRect, frame->m_obOffset, frame->m_obOriginalSize, frame->m_bRotated};
}

bool FrameLook::operator==(FrameLook const& other) const {
    return texture == other.texture && rotated == other.rotated && rect.equals(other.rect)
        && offset.equals(other.offset) && size.equals(other.size);
}

FrameTable& FrameTable::get() {
    // Never destroyed: hooks can still run while the process shuts down.
    static auto& instance = *new FrameTable;
    return instance;
}

FrameId FrameTable::findName(std::string_view name) const {
    auto const found = m_names.find(name);
    return found == m_names.end() ? 0 : found->second;
}

FrameId FrameTable::slotFor(std::string_view name) {
    auto const [entry, added] = m_names.try_emplace(std::string(name), 0);
    if (!added) return entry->second;
    if (m_free.empty()) {
        m_free.push_back(static_cast<FrameId>(m_slots.size()));
        m_slots.emplace_back();
    }
    entry->second = m_free.back();
    m_free.pop_back();
    m_slots[entry->second].name = &entry->first;
    return entry->second;
}

void FrameTable::freeIfUnused(FrameId id) {
    auto& slot = m_slots[id];
    if (!slot.name || slot.uses || slot.owner || slot.frame) return;
    m_names.erase(m_names.find(*slot.name));
    slot = {};
    m_free.push_back(id);
}

void FrameTable::bind(FrameId id, CCSpriteFrame* frame) {
    if (auto const known = m_objects.find(frame)) {
        if (*known == id) return;
        forgetFrame(frame);
    }
    *m_objects.insert(frame).first = id;
    auto& slot = m_slots[id];
    if (slot.frame) slot.older.push_back(slot.frame);
    slot.frame = frame;
}

void FrameTable::frameDeleted(CCSpriteFrame* frame) {
    if (GetCurrentThreadId() == m_mainThread) return forgetFrame(frame);
    std::lock_guard lock(m_lateMutex);
    m_lateDeaths.push_back(frame);
    m_hasLateDeaths.store(true, std::memory_order_release);
}

void FrameTable::forgetLateDeaths() {
    std::lock_guard lock(m_lateMutex);
    m_hasLateDeaths.store(false, std::memory_order_relaxed);
    for (auto const frame : std::exchange(m_lateDeaths, {})) forgetFrame(frame);
}

void FrameTable::forgetFrame(CCSpriteFrame* frame) {
    FrameId id = 0;
    if (!m_objects.erase(frame, [&id](FrameId value) { id = value; })) return;
    auto& slot = m_slots[id];
    if (slot.frame != frame) {
        std::erase(slot.older, frame);
    } else if (!slot.older.empty()) {
        slot.frame = slot.older.back();
        slot.older.pop_back();
    } else {
        slot.frame = nullptr;
        m_framesDied = true;
        freeIfUnused(id);
    }
}

void FrameTable::aliasAdded() {
    if (!std::exchange(m_hasAliases, true) && m_onFirstAlias) m_onFirstAlias();
}

void FrameTable::setAlias(FrameId id, FrameId target) {
    use(target);
    clearAlias(id);
    m_slots[id].alias = true;
    m_slots[id].target = target;
    aliasAdded();
}

void FrameTable::clearAlias(FrameId id) {
    if (std::exchange(m_slots[id].alias, false)) unuse(std::exchange(m_slots[id].target, 0));
}

FrameId FrameTable::aliasId(char const* name) {
    if (!m_hasAliases || !name) return 0;
    auto const id = findName(name);
    return id && m_slots[id].alias ? id : 0;
}

CCSpriteFrame* FrameTable::frame(FrameId id) const {
    auto const& slot = m_slots[id];
    return slot.alias ? m_slots[slot.target].frame : slot.frame;
}

Atlas* FrameTable::find(FileKey const& key) {
    auto const found = m_atlases.find(key);
    return found == m_atlases.end() ? nullptr : &found->second;
}

CCTexture2D* FrameTable::textureOf(Atlas const& atlas) const {
    for (auto const id : atlas.frames)
        if (auto const frame = m_slots[id].frame; frame && frame->m_pobTexture) return frame->m_pobTexture;
    return nullptr;
}

CCSize FrameTable::extentOf(Atlas const& atlas) const {
    CCSize extent;
    for (auto const id : atlas.frames) {
        auto const frame = m_slots[id].frame;
        if (!frame) continue;
        auto const& rect = frame->m_obRectInPixels;
        auto const rotated = frame->m_bRotated;
        extent.width = std::max(extent.width, rect.origin.x + (rotated ? rect.size.height : rect.size.width));
        extent.height = std::max(extent.height, rect.origin.y + (rotated ? rect.size.width : rect.size.height));
    }
    return extent;
}

/** Let go of all names which a sheet defines, before it is removed. */
void FrameTable::disown(Atlas& atlas) {
    for (auto const id : atlas.aliases) clearAlias(id);
    for (auto const* ids : {&atlas.aliases, &atlas.frames}) {
        for (auto const id : *ids) {
            m_slots[id].owner = nullptr;
            freeIfUnused(id);
        }
    }
}

void FrameTable::removeUnloaded() {
    if (m_hasLateDeaths.load(std::memory_order_acquire)) forgetLateDeaths();
    if (!m_framesDied) return;
    m_framesDied = false;
    for (auto entry = m_atlases.begin(); entry != m_atlases.end();) {
        auto& atlas = entry->second;
        // A sheet without any frames was emptied by an edit rather than
        // unloaded, and a later edit may fill it again.
        if (atlas.frames.empty() || std::ranges::any_of(atlas.frames,
                [this](FrameId id) { return m_slots[id].frame != nullptr; })) {
            ++entry;
            continue;
        }
        disown(atlas);
        entry = m_atlases.erase(entry);
    }
}

/** Record that the frame cache now has this sheet's frame under a name. */
void FrameTable::claim(Atlas& atlas, FrameId id, CCSpriteFrame* frame, std::vector<Atlas*>& losers) {
    auto& slot = m_slots[id];
    if (slot.alias) {
        // Cocos looks for a frame first, so the alias no longer has an effect.
        if (slot.owner) std::erase(slot.owner->aliases, id);
        slot.owner = nullptr;
        clearAlias(id);
    }
    if (slot.owner == &atlas) return bind(id, frame);
    if (auto const other = slot.owner) {
        // Two plists can describe the same image and share its frames.
        if (idOf(frame) == id) return;
        // The other sheet's frame has left the cache. Whatever still shows it
        // must not follow this sheet, which uses the name for something else.
        if (std::ranges::find(losers, other) == losers.end()) losers.push_back(other);
        slot.owner = &atlas;
        while (slot.frame) forgetFrame(slot.frame);
    }
    slot.owner = &atlas;
    atlas.frames.push_back(id);
    bind(id, frame);
}

void FrameTable::capture(CCDictionary* dictionary, CCTexture2D* texture, char const* plist) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    if (!dictionary || !texture || !plist || !cache || !cache->m_pSpriteFrames) return;
    auto const frames = geode::cast::typeinfo_cast<CCDictionary*>(dictionary->objectForKey("frames"));
    if (!frames) return;
    removeUnloaded();

    auto path = resolveResource(plist, false);
    auto key = fileKey(path);
    auto& atlas = m_atlases[key];
    atlas.path = std::move(path);
    atlas.key = std::move(key);
    // Its frames may now come from a newer or older version of the file.
    atlas.applied.reset();
    auto const metadata = geode::cast::typeinfo_cast<CCDictionary*>(dictionary->objectForKey("metadata"));
    atlas.textureName = stringIn(metadata, "textureFileName");
    if (atlas.textureName.empty()) atlas.textureName = stringIn(metadata, "realTextureFileName");

    if (atlas.frames.empty()) {
        atlas.frames.reserve(frames->count());
        m_slots.reserve(m_slots.size() + frames->count());
    }
    // Other sheets whose names now belong to this one.
    std::vector<Atlas*> losers;
    for (auto element = frames->m_pElements; element; element = static_cast<CCDictElement*>(element->hh.next)) {
        std::string_view const name = element->getStrKey();
        auto const frame = cachedFrame(cache, name);
        // Cocos keeps the first frame loaded under a name, so it can belong to
        // a different sheet.
        if (!frame || frame->m_pobTexture != texture) continue;
        claim(atlas, slotFor(name), frame, losers);
    }
    for (auto const other : losers) {
        std::erase_if(other->frames, [&](FrameId id) { return m_slots[id].owner != other; });
        if (!other->frames.empty()) continue;
        disown(*other);
        m_atlases.erase(FileKey(other->key));
    }
    if (cache->m_pSpriteFramesAliases && cache->m_pSpriteFramesAliases->count()) captureAliases(atlas, frames);
}

void FrameTable::captureAliases(Atlas& atlas, CCDictionary* frames) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    for (auto element = frames->m_pElements; element; element = static_cast<CCDictElement*>(element->hh.next)) {
        auto const target = findName(element->getStrKey());
        auto const frame = geode::cast::typeinfo_cast<CCDictionary*>(element->getObject());
        auto const names = frame && target ? geode::cast::typeinfo_cast<CCArray*>(frame->objectForKey("aliases")) : nullptr;
        for (unsigned i = 0; names && i < names->count(); ++i) {
            auto const name = geode::cast::typeinfo_cast<CCString*>(names->objectAtIndex(i));
            // Cocos looks for a frame first, so an alias cannot replace one.
            if (!name || cachedAlias(cache, name->getCString()) != element->getStrKey()
                || cachedFrame(cache, name->getCString())) continue;
            auto const id = slotFor(name->getCString());
            if (m_slots[id].owner && m_slots[id].owner != &atlas) continue;
            if (!m_slots[id].owner) atlas.aliases.push_back(id);
            m_slots[id].owner = &atlas;
            setAlias(id, target);
        }
    }
}

void FrameTable::apply(Atlas& atlas, std::shared_ptr<AtlasDocument const> document, AtlasChanges const* changes,
    CCTexture2D* texture, std::vector<FrameChange>& result) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    auto const& next = *document;
    if (auto const image = textureOf(atlas); image && image != texture) m_changedImage = true;
    if (m_hasLateDeaths.load(std::memory_order_acquire)) forgetLateDeaths();
    // Frames are about to change under the aliases which point at them.
    std::vector<FrameChange> aliasesBefore;
    for (auto const id : atlas.aliases) aliasesBefore.push_back({id, FrameLook::of(frame(id)), nullptr});

    std::vector<std::string> dropped;
    auto const remove = [&](FrameId id) {
        if (!id || m_slots[id].owner != &atlas || m_slots[id].alias) return;
        // Copied, because removing the last reference changes the slot.
        auto objects = m_slots[id].older;
        if (m_slots[id].frame) objects.push_back(m_slots[id].frame);
        auto const name = *m_slots[id].name;
        dropped.push_back(name);
        result.push_back({id, FrameLook::of(m_slots[id].frame), nullptr});
        // Sprites and animations may still hold these. An empty rect keeps
        // them from showing whatever the new sheet has at the old position.
        for (auto const object : objects) write(object, {});
        m_slots[id].owner = nullptr;
        if (auto const cached = cachedFrame(cache, name); cached && std::ranges::find(objects, cached) != objects.end())
            cache->m_pSpriteFrames->removeObjectForKey(name);
        freeIfUnused(id);
    };
    if (changes && atlas.applied) {
        auto const& previous = *atlas.applied;
        for (auto const index : changes->removed) remove(findName(previous.name(previous.frames()[index])));
    } else {
        changes = nullptr;
        for (auto const id : atlas.frames) if (!next.find(*m_slots[id].name)) remove(id);
    }
    std::erase_if(atlas.frames, [&](FrameId id) { return m_slots[id].owner != &atlas; });

    unsigned foreign = 0;
    auto const update = [&](AtlasDocument::Frame const& wanted) {
        if (!place(atlas, next.name(wanted), wanted.geometry, texture, result)) ++foreign;
    };
    if (changes) for (auto const index : changes->changed) update(next.frames()[index]);
    else for (auto const& wanted : next.frames()) update(wanted);

    // Another sheet can have been waiting for a name that this one has given up.
    for (auto const& name : dropped) {
        for (auto& [key, other] : m_atlases) {
            auto const wanted = &other != &atlas && other.applied ? other.applied->find(name) : nullptr;
            auto const image = wanted ? textureOf(other) : nullptr;
            if (!image) continue;
            auto const added = result.size();
            if (!place(other, name, wanted->geometry, image, result)) continue;
            m_changedImage = m_changedImage || image != texture;
            // To the sprites this is one change, from the old sheet to the new.
            if (result.size() > added) {
                auto const removed = std::ranges::find(result, result.back().id, &FrameChange::id);
                if (removed != result.end() - 1) {
                    removed->now = result.back().now;
                    result.pop_back();
                }
            }
            break;
        }
    }

    if (!aliasesBefore.empty() || !next.aliases().empty()) applyAliases(atlas, next, aliasesBefore, result);
    if (foreign) geode::log::debug("{} of {} frames in {} belong to another sheet and were left alone",
        foreign, next.frames().size(), toUtf8(atlas.path));
    atlas.textureName = next.textureName();
    atlas.applied = std::move(document);
}

/** Give a frame its geometry, unless its name belongs to another loaded sheet. */
bool FrameTable::place(Atlas& atlas, std::string_view name, FrameGeometry const& geometry,
    CCTexture2D* texture, std::vector<FrameChange>& result) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    auto const cached = cachedFrame(cache, name);
    auto id = findName(name);
    if (cached ? !id || idOf(cached) != id || m_slots[id].owner != &atlas
               : id && m_slots[id].owner && m_slots[id].owner != &atlas) return false;
    if (!id) id = slotFor(name);
    FrameLook before;
    if (m_slots[id].alias) {
        before = FrameLook::of(frame(id));
        std::erase(atlas.aliases, id);
        if (cache->m_pSpriteFramesAliases) cache->m_pSpriteFramesAliases->removeObjectForKey(std::string(name));
        m_slots[id].owner = nullptr;
        clearAlias(id);
    }
    auto& slot = m_slots[id];
    if (!slot.owner) {
        slot.owner = &atlas;
        atlas.frames.push_back(id);
    }
    bool changed = false;
    if (!slot.frame) {
        // The frame cache keeps it alive from here on.
        auto const created = CCSpriteFrame::createWithTexture(texture,
            CCRect(geometry.x, geometry.y, geometry.width, geometry.height), geometry.rotated,
            CCPoint(geometry.offsetX, geometry.offsetY), CCSize(geometry.sourceWidth, geometry.sourceHeight));
        bind(id, created);
        cache->m_pSpriteFrames->setObject(created, std::string(name));
        changed = true;
    } else {
        if (!before.texture) before = FrameLook::of(slot.frame);
        auto const refresh = [&](CCSpriteFrame* object) {
            if (matches(object, geometry, texture)) return;
            write(object, geometry);
            if (object->m_pobTexture != texture) {
                object->setTexture(texture);
                m_changedImage = true;
            }
            changed = true;
        };
        refresh(slot.frame);
        for (auto const object : slot.older) refresh(object);
        // The game evicted the frame but something still shows it.
        if (!cached) cache->m_pSpriteFrames->setObject(slot.frame, std::string(name));
    }
    if (changed) result.push_back({id, before, m_slots[id].frame});
    return true;
}

void FrameTable::applyAliases(Atlas& atlas, AtlasDocument const& document,
    std::vector<FrameChange> const& before, std::vector<FrameChange>& result) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    auto const aliases = cache->m_pSpriteFramesAliases;
    if (!aliases) return;
    auto const lookBefore = [&](FrameId id) {
        auto const known = std::ranges::find(before, id, &FrameChange::id);
        return known == before.end() ? FrameLook{} : known->before;
    };

    auto old = std::exchange(atlas.aliases, {});
    for (auto const& alias : document.aliases()) {
        auto const name = document.name(alias);
        auto const targetName = document.name(document.frames()[alias.frame]);
        auto const target = findName(targetName);
        // Cocos looks for a frame first, so an alias cannot replace one.
        if (!target || !m_slots[target].frame || m_slots[target].alias || cachedFrame(cache, name)) continue;
        auto const id = slotFor(name);
        if (m_slots[id].owner ? m_slots[id].owner != &atlas : !cachedAlias(cache, name).empty()) {
            freeIfUnused(id);
            continue;
        }
        if (cachedAlias(cache, name) != targetName)
            aliases->setObject(CCString::create(std::string(targetName)), std::string(name));
        m_slots[id].owner = &atlas;
        setAlias(id, target);
        atlas.aliases.push_back(id);

        // A name can turn from a frame into an alias within one edit.
        auto const removed = std::ranges::find(result, id, &FrameChange::id);
        auto const now = m_slots[target].frame;
        if (removed != result.end()) removed->now = now;
        else if (auto const look = lookBefore(id); look != FrameLook::of(now)) result.push_back({id, look, now});
    }
    for (auto const id : old) {
        if (!m_slots[id].alias || std::ranges::find(atlas.aliases, id) != atlas.aliases.end()) continue;
        auto const name = *m_slots[id].name;
        aliases->removeObjectForKey(name);
        result.push_back({id, lookBefore(id), nullptr});
        m_slots[id].owner = nullptr;
        clearAlias(id);
        freeIfUnused(id);
    }
}

}
