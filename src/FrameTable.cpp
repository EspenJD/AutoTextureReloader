#include "FrameTable.hpp"

#include "ExtraHigh.hpp"
#include "Paths.hpp"
#include "SpriteTracker.hpp"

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

/** What the game's frames contain for a plist whose numbers have another scale. */
FrameGeometry scaled(FrameGeometry geometry, float scale) {
    if (scale != 1) for (auto const value : {&geometry.x, &geometry.y, &geometry.width, &geometry.height,
        &geometry.offsetX, &geometry.offsetY, &geometry.sourceWidth, &geometry.sourceHeight}) *value /= scale;
    return geometry;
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

FrameId FrameTable::takeSlot() {
    if (m_free.empty()) {
        m_free.push_back(static_cast<FrameId>(m_slots.size()));
        m_slots.emplace_back();
    }
    auto const id = m_free.back();
    m_free.pop_back();
    m_slots[id].taken = true;
    return id;
}

/** The slot of a name. A frame that already has one without a name brings it along. */
FrameId FrameTable::slotFor(std::string_view name, CCSpriteFrame* frame) {
    auto const known = frame ? idOf(frame) : 0;
    auto const nameless = known && !m_slots[known].name ? known : 0;
    auto const [entry, added] = m_names.try_emplace(std::string(name), 0);
    if (added) {
        entry->second = nameless ? nameless : takeSlot();
        m_slots[entry->second].name = &entry->first;
    } else if (nameless && m_slots[nameless].uses) {
        // Something still uses the slot of an older frame with this name.
        m_replaced.emplace_back(nameless, entry->second);
    }
    return entry->second;
}

void FrameTable::freeIfUnused(FrameId id) {
    auto& slot = m_slots[id];
    if (!slot.taken || slot.uses || slot.owner || slot.frame) return;
    if (slot.name) m_names.erase(m_names.find(*slot.name));
    slot = {};
    m_free.push_back(id);
}

void FrameTable::bind(FrameId id, CCSpriteFrame* frame) {
    // This also catches up with other threads. One of them can have deleted
    // the previous object at this address.
    auto const known = idOf(frame);
    if (known == id) return;
    if (known) forgetFrame(frame);
    *m_objects.insert(frame).first = id;
    auto& slot = m_slots[id];
    if (slot.frame) slot.older.push_back(slot.frame);
    slot.frame = frame;
    slot.last.reset();
}

void FrameTable::frameDeleted(CCSpriteFrame* frame) {
    if (GetCurrentThreadId() == m_mainThread) return forgetFrame(frame);
    std::lock_guard lock(m_lateMutex);
    m_lateDeaths.emplace_back(frame, FrameLook::of(frame));
    m_hasLateDeaths.store(true, std::memory_order_release);
}

void FrameTable::forgetLateDeaths() {
    std::lock_guard lock(m_lateMutex);
    m_hasLateDeaths.store(false, std::memory_order_relaxed);
    for (auto const& [frame, look] : std::exchange(m_lateDeaths, {})) forgetFrame(frame, &look);
}

/** Without a look given, the object must still be readable. */
void FrameTable::forgetFrame(CCSpriteFrame* frame, FrameLook const* look) {
    FrameId id = 0;
    if (!m_objects.erase(frame, [&id](FrameId value) { id = value; })) return;
    auto& slot = m_slots[id];
    if (slot.frame != frame) {
        std::erase(slot.older, frame);
    } else if (!slot.older.empty()) {
        slot.frame = slot.older.back();
        slot.older.pop_back();
    } else {
        // Sprites do not keep their frame alive.
        if (slot.uses) slot.last = std::make_unique<FrameLook>(look ? *look : FrameLook::of(frame));
        slot.frame = nullptr;
        if (slot.owner) slot.owner->incomplete = true;
        m_framesDied = true;
        freeIfUnused(id);
    }
}

void FrameTable::setAlias(FrameId id, FrameId target, bool loading) {
    use(target);
    clearAlias(id);
    m_slots[id].alias = true;
    m_slots[id].target = target;
    if (!std::exchange(m_hasAliases, true) && m_onFirstAlias) m_onFirstAlias(loading);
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

FrameLook FrameTable::look(FrameId id) const {
    auto const& slot = m_slots[m_slots[id].alias ? m_slots[id].target : id];
    return slot.frame ? FrameLook::of(slot.frame) : slot.last ? *slot.last : FrameLook{};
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
    auto const scale = imageScale(textureOf(atlas));
    return {extent.width * scale, extent.height * scale};
}

CCSize FrameTable::extentOf(Atlas const& atlas, AtlasDocument const& document, CCTexture2D* texture) {
    auto const scale = plistScale(atlas.path, texture);
    return {document.requiredWidth() * scale, document.requiredHeight() * scale};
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
        // Cocos only removes the frames. An alias left behind would look as
        // if it belonged to somebody else when the sheet is loaded again.
        auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
        for (auto const id : atlas.aliases) {
            auto const& name = *m_slots[id].name;
            if (cachedAlias(cache, name) == *m_slots[m_slots[id].target].name)
                cache->m_pSpriteFramesAliases->removeObjectForKey(name);
        }
        disown(atlas);
        entry = m_atlases.erase(entry);
    }
}

/** Record that the frame cache now has this sheet's frame under a name. */
void FrameTable::claim(Atlas& atlas, std::string_view name, CCSpriteFrame* frame, std::vector<Atlas*>& losers) {
    auto const id = slotFor(name, frame);
    auto& slot = m_slots[id];
    if (slot.alias) {
        // Cocos looks for a frame first, so the alias no longer has an effect.
        if (slot.owner) std::erase(slot.owner->aliases, id);
        slot.owner = nullptr;
        clearAlias(id);
    }
    if (slot.owner == &atlas) return bind(id, frame);
    auto const other = slot.owner;
    // Two plists can describe the same image and share its frames.
    if (other && idOf(frame) == id) return;
    if (other && std::ranges::find(losers, other) == losers.end()) losers.push_back(other);
    slot.owner = &atlas;
    atlas.frames.push_back(id);
    // The frame of another sheet has left the cache, or an edit has removed it.
    // Whatever still uses it must not follow this sheet, which has something
    // else under the name. Nor may this sheet seem to be on the other's image.
    auto objects = slot.older;
    if (slot.frame) objects.push_back(slot.frame);
    for (auto const object : objects)
        if (object != frame && (other || object->m_pobTexture != frame->m_pobTexture)) forgetFrame(object);
    bind(id, frame);
}

/** Finish claiming names: update their users, and sheets which have lost them to another one. */
void FrameTable::finishClaims(std::vector<Atlas*> const& losers) {
    if (!m_replaced.empty()) SpriteTracker::get().replace(std::exchange(m_replaced, {}));
    for (auto const other : losers) {
        std::erase_if(other->frames, [&](FrameId id) { return m_slots[id].owner != other; });
        if (!other->frames.empty()) continue;
        disown(*other);
        m_atlases.erase(FileKey(other->key));
    }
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

    // Reserving slots as well would move all of them for every new sheet.
    if (atlas.frames.empty()) atlas.frames.reserve(frames->count());
    // Other sheets whose names now belong to this one.
    std::vector<Atlas*> losers;
    for (auto element = frames->m_pElements; element; element = static_cast<CCDictElement*>(element->hh.next)) {
        std::string_view const name = element->getStrKey();
        auto const frame = cachedFrame(cache, name);
        // Cocos keeps the first frame loaded under a name, so it can belong to
        // a different sheet.
        if (!frame || frame->m_pobTexture != texture) continue;
        claim(atlas, name, frame, losers);
    }
    atlas.incomplete = false;
    finishClaims(losers);
    if (cache->m_pSpriteFramesAliases && cache->m_pSpriteFramesAliases->count()) captureAliases(atlas, frames);
}

std::string FrameTable::newestName() {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    auto const first = cache && cache->m_pSpriteFrames ? cache->m_pSpriteFrames->m_pElements : nullptr;
    if (!first) return {};
    // The hash table keeps its elements in the order in which they were added.
    return static_cast<CCDictElement*>(ELMT_FROM_HH(first->hh.tbl, first->hh.tbl->tail))->getStrKey();
}

void FrameTable::captureAdded(std::string const& newest, char const* plist) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    if (!cache || !cache->m_pSpriteFrames) return;
    auto element = cache->m_pSpriteFrames->m_pElements;
    if (!newest.empty()) {
        HASH_FIND(hh, cache->m_pSpriteFrames->m_pElements, newest.data(), static_cast<unsigned>(newest.size()), element);
        // Without it, the frames are found when the plist is edited.
        if (element) element = static_cast<CCDictElement*>(element->hh.next);
    }
    if (!element) return;
    removeUnloaded();

    Atlas* atlas = nullptr;
    CCTexture2D* texture = nullptr;
    std::vector<Atlas*> losers;
    for (; element; element = static_cast<CCDictElement*>(element->hh.next)) {
        auto const frame = static_cast<CCSpriteFrame*>(element->getObject());
        if (!frame->m_pobTexture || m_slots[idOf(frame)].owner) continue;
        if (!atlas) {
            auto path = resolveResource(plist, false);
            auto key = fileKey(path);
            atlas = &m_atlases[key];
            atlas->path = std::move(path);
            atlas->key = std::move(key);
            atlas->applied.reset();
            // Frames of a texture pack come first. Others can follow, which
            // belong to the game's own version of the plist.
            texture = frame->m_pobTexture;
        }
        if (frame->m_pobTexture == texture) claim(*atlas, element->getStrKey(), frame, losers);
    }
    if (!atlas) return;
    atlas->incomplete = true;
    finishClaims(losers);
    if (auto const aliases = cache->m_pSpriteFramesAliases) {
        for (auto alias = aliases->m_pElements; alias; alias = static_cast<CCDictElement*>(alias->hh.next)) {
            auto const target = geode::cast::typeinfo_cast<CCString*>(alias->getObject());
            if (target && m_slots[findName(target->getCString())].owner == atlas)
                captureAlias(*atlas, alias->getStrKey(), target->getCString(), true);
        }
    }
}

void FrameTable::captureAliases(Atlas& atlas, CCDictionary* frames) {
    for (auto element = frames->m_pElements; element; element = static_cast<CCDictElement*>(element->hh.next)) {
        auto const frame = geode::cast::typeinfo_cast<CCDictionary*>(element->getObject());
        auto const names = frame ? geode::cast::typeinfo_cast<CCArray*>(frame->objectForKey("aliases")) : nullptr;
        for (unsigned i = 0; names && i < names->count(); ++i)
            if (auto const name = geode::cast::typeinfo_cast<CCString*>(names->objectAtIndex(i)))
                captureAlias(atlas, name->getCString(), element->getStrKey(), true);
    }
}

/** Record an alias if the cache really has it. The game itself never adds any, but some mods do. */
void FrameTable::captureAlias(Atlas& atlas, std::string_view name, std::string_view targetName, bool loading) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    auto const target = findName(targetName);
    // Cocos looks for a frame first, so an alias cannot replace one.
    if (!target || cachedAlias(cache, name) != targetName || cachedFrame(cache, name)) return;
    auto const id = slotFor(name);
    if (m_slots[id].owner && m_slots[id].owner != &atlas) return;
    if (!m_slots[id].owner) atlas.aliases.push_back(id);
    m_slots[id].owner = &atlas;
    setAlias(id, target, loading);
}

bool FrameTable::adopt(std::filesystem::path const& path, FileKey const& key, AtlasDocument const& document,
    std::function<bool(CCTexture2D*)> const& isOwn) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    if (!cache || !cache->m_pSpriteFrames) return false;
    auto atlas = find(key);
    // Nearly always just one texture.
    std::vector<std::pair<CCTexture2D*, bool>> textures;
    auto const isOwnTexture = [&](CCTexture2D* texture) {
        auto known = std::ranges::find(textures, texture, &std::pair<CCTexture2D*, bool>::first);
        if (known == textures.end()) known = textures.insert(known, {texture, isOwn(texture)});
        return known->second;
    };
    bool found = false;
    std::vector<Atlas*> losers;
    for (auto const& wanted : document.frames()) {
        auto const name = document.name(wanted);
        auto const frame = cachedFrame(cache, name);
        // A texture pack can have replaced single frames.
        if (!frame || !frame->m_pobTexture || m_slots[idOf(frame)].owner || !isOwnTexture(frame->m_pobTexture)) continue;
        if (!atlas) {
            atlas = &m_atlases[key];
            atlas->path = path;
            atlas->key = key;
        }
        claim(*atlas, name, frame, losers);
        found = true;
    }
    if (atlas) atlas->incomplete = false;
    if (!found) return false;
    finishClaims(losers);
    atlas->applied.reset();
    for (auto const& alias : document.aliases())
        captureAlias(*atlas, document.name(alias), document.name(document.frames()[alias.frame]), false);
    geode::log::debug("Found {} frames of {}", atlas->frames.size(), toUtf8(path));
    return true;
}

void FrameTable::apply(Atlas& atlas, std::shared_ptr<AtlasDocument const> document, AtlasChanges const* changes,
    CCTexture2D* texture, std::vector<FrameChange>& result) {
    auto const cache = CCSpriteFrameCache::sharedSpriteFrameCache();
    auto const& next = *document;
    if (m_hasLateDeaths.load(std::memory_order_acquire)) forgetLateDeaths();
    if (auto const image = textureOf(atlas); image && image != texture) m_changedImage = true;
    // Frames are about to change under the aliases which point at them, and
    // those can come from other sheets.
    std::vector<FrameChange> aliasesBefore;
    if (m_hasAliases) for (auto const& [key, other] : m_atlases)
        for (auto const id : other.aliases) aliasesBefore.push_back({id, look(id), nullptr});

    std::vector<std::string> dropped;
    auto const remove = [&](FrameId id) {
        if (!id || m_slots[id].owner != &atlas || m_slots[id].alias) return;
        // Copied, because removing the last reference changes the slot.
        auto objects = m_slots[id].older;
        if (m_slots[id].frame) objects.push_back(m_slots[id].frame);
        auto const name = *m_slots[id].name;
        dropped.push_back(name);
        result.push_back({id, look(id), nullptr});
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
    auto const scale = imageScale(texture) / plistScale(atlas.path, texture);
    auto const update = [&](AtlasDocument::Frame const& wanted) {
        if (!place(atlas, next.name(wanted), scaled(wanted.geometry, scale), texture, result)) ++foreign;
    };
    if (changes) for (auto const index : changes->changed) update(next.frames()[index]);
    else for (auto const& wanted : next.frames()) update(wanted);

    // Another sheet can have been waiting for a name that this one has given up.
    for (auto const& name : dropped) {
        for (auto& [key, other] : m_atlases) {
            auto const wanted = &other != &atlas && other.applied ? other.applied->find(name) : nullptr;
            auto const image = wanted ? textureOf(other) : nullptr;
            if (!image || !place(other, name, scaled(wanted->geometry, imageScale(image) / plistScale(other.path, image)), image, result)) continue;
            m_changedImage = m_changedImage || image != texture;
            break;
        }
    }

    if (!aliasesBefore.empty() || !next.aliases().empty()) applyAliases(atlas, next, aliasesBefore, result);
    for (auto const& [id, before, now] : aliasesBefore)
        if (auto const owner = m_slots[id].owner; owner && owner != &atlas && m_slots[id].alias && look(id) != before)
            result.push_back({id, before, frame(id)});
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
    if (auto const owner = m_slots[id].owner; owner && owner != &atlas) return false;
    if (cached && (idOf(cached) != id || m_slots[id].owner != &atlas)) {
        // When another mod had loaded the sheet, its plist may not have had
        // this frame at the time of adopt().
        if (m_slots[idOf(cached)].owner || cached->m_pobTexture != texture) return false;
        std::vector<Atlas*> none;
        claim(atlas, name, cached, none);
        finishClaims(none);
        id = idOf(cached);
    }
    if (!id) id = slotFor(name);
    // The game removed this frame and nothing shows it. If the frame is needed
    // again, the game loads the new version.
    if (m_slots[id].owner == &atlas && !m_slots[id].alias && !m_slots[id].frame && !m_slots[id].uses) return true;
    auto const before = look(id);
    if (m_slots[id].alias) {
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

        auto const now = m_slots[target].frame;
        if (auto const before = lookBefore(id); before != FrameLook::of(now)) result.push_back({id, before, now});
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
