#pragma once

#include "AtlasDocument.hpp"
#include "FileKey.hpp"
#include "PointerMap.hpp"

#include <Geode/Geode.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace atr {

/** Identifies a named frame of a loaded sprite sheet; zero means none. */
using FrameId = std::uint32_t;

/** What a sprite's own fields contain while it shows a frame. */
struct FrameLook {
    cocos2d::CCTexture2D* texture = nullptr;
    cocos2d::CCRect rect;
    cocos2d::CCPoint offset;
    // The size before transparent borders were trimmed.
    cocos2d::CCSize size;
    bool rotated = false;

    static FrameLook of(cocos2d::CCSpriteFrame* frame);
    bool operator==(FrameLook const& other) const;
};

/** The effect of a plist edit on one frame. */
struct FrameChange {
    FrameId id = 0;
    FrameLook before;
    // The frame to show now, or null when the name no longer exists.
    cocos2d::CCSpriteFrame* now = nullptr;
};

/** A sprite sheet which the game has loaded. */
struct Atlas {
    std::filesystem::path path;
    FileKey key;
    // The image name in the plist's metadata; empty when it names none, or
    // when another mod loaded the sheet and it is not known yet.
    std::string textureName;
    std::vector<FrameId> frames, aliases;
    // The document whose contents are on screen. Unknown until the first edit.
    std::shared_ptr<AtlasDocument const> applied;
    // There can be frames in the cache which are not listed here, because
    // another mod loaded some of them; see FrameTable::adopt().
    bool incomplete = false;
};

/**
 * Knows which loaded plist every sprite frame came from.
 *
 * Frames are tracked by name, so a sprite keeps following "player_01" even
 * after the game unloaded that sheet and loaded it again. Nothing here keeps a
 * frame or texture alive: a hook on the frame destructor removes frames as
 * they die, and frame objects are only touched while they are listed.
 *
 * All members must be used from the main thread.
 */
class FrameTable final {
public:
    static FrameTable& get() { return s_instance ? *s_instance : create(); }

    // Called by the hooks.

    /** Record the frames which a native plist load has just added. */
    void capture(cocos2d::CCDictionary* dictionary, cocos2d::CCTexture2D* texture, char const* plist);
    /** The name of the frame which was added to the frame cache last. */
    static std::string newestName();
    /** Record the frames which another mod added while a plist was loaded, all of those after the newest one of before. */
    void captureAdded(std::string const& newest, char const* plist);
    /** Can be called by any thread, although Cocos only expects one. */
    void frameDeleted(cocos2d::CCSpriteFrame* frame);

    /** The id of a frame object, or zero while it has none. */
    FrameId idOf(cocos2d::CCSpriteFrame* frame) {
        if (m_hasLateDeaths.load(std::memory_order_acquire)) forgetLateDeaths();
        auto const id = m_objects.find(frame);
        return id ? *id : 0;
    }
    /**
     * The id of any frame object. One which was not captured gets an id without
     * a name, so that sprites can be found if its sheet becomes known later.
     */
    FrameId follow(cocos2d::CCSpriteFrame* frame) {
        if (auto const id = idOf(frame)) return id;
        auto const id = takeSlot();
        bind(id, frame);
        return id;
    }
    /** Whether the frame is known to come from a sheet. */
    bool isNamed(FrameId id) const { return m_slots[id].name != nullptr; }
    /** Whether an edit has ever moved a sheet's frames to another image. */
    bool hasChangedImage() const { return m_changedImage; }
    /** The id of an alternative frame name, or zero when it is not an alias. */
    FrameId aliasId(char const* name);
    /**
     * Called when the first alternative frame name appears, with whether this
     * happens while the game is loading a sheet.
     */
    void onFirstAlias(void (*handler)(bool loading)) { m_onFirstAlias = handler; }

    // An id stays valid while something uses it, even without a frame object.
    void use(FrameId id) { if (id) ++m_slots[id].uses; }
    void unuse(FrameId id) {
        if (id && !--m_slots[id].uses) freeIfUnused(id);
    }
    std::size_t idLimit() const { return m_slots.size(); }
    /** The frame object which id stands for at the moment, or null. */
    cocos2d::CCSpriteFrame* frame(FrameId id) const;
    /** What sprites which show a frame look like, even if its object is gone. */
    FrameLook look(FrameId id) const;

    // Called to apply edits.

    /** Forget sheets which the game has unloaded, and frames which died in other threads. */
    void removeUnloaded();
    /**
     * Find the frames of a sheet which another mod loaded without calling the
     * game's own function. The document only needs to have the right names, and
     * isOwn tells whether a texture shows the sheet's image. Returns whether
     * any frame was found that the table did not know yet.
     */
    bool adopt(std::filesystem::path const& path, FileKey const& key, AtlasDocument const& document,
        std::function<bool(cocos2d::CCTexture2D*)> const& isOwn);
    std::unordered_map<FileKey, Atlas>& atlases() { return m_atlases; }
    Atlas* find(FileKey const& key);
    /** The texture of a loaded sheet, or null when it has no live frames. */
    cocos2d::CCTexture2D* textureOf(Atlas const& atlas) const;
    /** The smallest image which contains every live frame, in pixels. */
    cocos2d::CCSize extentOf(Atlas const& atlas) const;
    /** The same for the frames in a document, if the sheet had this image. */
    static cocos2d::CCSize extentOf(Atlas const& atlas, AtlasDocument const& document, cocos2d::CCTexture2D* texture);

    /**
     * Make the frame cache match a new version of a plist. Existing frame
     * objects are updated in place, so sprites and animations holding them
     * stay valid. Names which belong to another sheet are left alone.
     *
     * changes limits the work to what differs from atlas.applied; without it
     * every frame is compared with its live object.
     */
    void apply(Atlas& atlas, std::shared_ptr<AtlasDocument const> document, AtlasChanges const* changes,
        cocos2d::CCTexture2D* texture, std::vector<FrameChange>& result);

private:
    struct Slot {
        // Points into m_names; null for a frame whose sheet is not known.
        std::string const* name = nullptr;
        bool taken = false;
        // The newest object, normally the one in the frame cache. The game can
        // evict it, keep it in an animation, and then load the sheet again.
        cocos2d::CCSpriteFrame* frame = nullptr;
        std::vector<cocos2d::CCSpriteFrame*> older;
        // How the last object looked, if it died while sprites were showing it.
        std::unique_ptr<FrameLook> last;
        Atlas* owner = nullptr;
        // For an alias, the frame it stands for, which it keeps in use.
        FrameId target = 0;
        bool alias = false;
        std::uint32_t uses = 0;
    };
    struct NameHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const { return std::hash<std::string_view>()(name); }
    };

    static FrameTable& create();
    FrameId findName(std::string_view name) const;
    FrameId takeSlot();
    FrameId slotFor(std::string_view name, cocos2d::CCSpriteFrame* frame = nullptr);
    void freeIfUnused(FrameId id);
    void bind(FrameId id, cocos2d::CCSpriteFrame* frame);
    void forgetFrame(cocos2d::CCSpriteFrame* frame, FrameLook const* look = nullptr);
    void forgetLateDeaths();
    void setAlias(FrameId id, FrameId target, bool loading = false);
    void clearAlias(FrameId id);
    void disown(Atlas& atlas);
    void claim(Atlas& atlas, std::string_view name, cocos2d::CCSpriteFrame* frame, std::vector<Atlas*>& losers);
    void finishClaims(std::vector<Atlas*> const& losers);
    bool place(Atlas& atlas, std::string_view name, FrameGeometry const& geometry,
        cocos2d::CCTexture2D* texture, std::vector<FrameChange>& result);
    void captureAliases(Atlas& atlas, cocos2d::CCDictionary* frames);
    void captureAlias(Atlas& atlas, std::string_view name, std::string_view target, bool loading);
    void applyAliases(Atlas& atlas, AtlasDocument const& document,
        std::vector<FrameChange> const& before, std::vector<FrameChange>& result);

    static inline FrameTable* s_instance = nullptr;

    std::unordered_map<std::string, FrameId, NameHash, std::equal_to<>> m_names;
    // Index zero is unused.
    std::vector<Slot> m_slots = std::vector<Slot>(1);
    std::vector<FrameId> m_free;
    // Slots without a name, and those of older frames with the same name, to
    // which finishClaims() moves everything that uses them.
    std::vector<std::pair<FrameId, FrameId>> m_replaced;
    PointerMap<FrameId> m_objects;
    // Slots point at these; unordered_map never moves its elements.
    std::unordered_map<FileKey, Atlas> m_atlases;
    bool m_framesDied = false;
    DWORD const m_mainThread = GetCurrentThreadId();
    // Frames deleted by other threads.
    std::mutex m_lateMutex;
    std::vector<std::pair<cocos2d::CCSpriteFrame*, FrameLook>> m_lateDeaths;
    std::atomic_bool m_hasLateDeaths = false;
    bool m_hasAliases = false;
    bool m_changedImage = false;
    void (*m_onFirstAlias)(bool) = nullptr;
};

}
