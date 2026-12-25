#pragma once

#include "DirectoryWatcher.hpp"
#include "FrameTable.hpp"
#include "ReloadWorker.hpp"
#include "SpriteTracker.hpp"
#include "TextureUpload.hpp"

#include <Geode/Geode.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace atr {

/**
 * Applies saved images and plists to the running game.
 *
 * The watcher reports changed files, the worker loads them and works out what
 * is different, and this object applies the differences between two frames.
 * An image and the plists describing it are always applied together.
 */
class LiveReload final : public cocos2d::CCObject {
public:
    /** Begin watching. Called when the mod loads, before any resource is. */
    static void watch();
    /** Begin applying changes. Called once the game's scheduler runs. */
    static void start();
    /** The game is about to throw away and reload all of its textures. */
    static void nativeReloadStarting();
    /** Stop using OpenGL objects, because the context may be about to go. */
    static void releaseGraphics();

    static void setEnabled(bool enabled);
    static void setDeferred(bool deferred);

private:
    using Clock = std::chrono::steady_clock;

    /** A file which was saved but is not on screen yet. */
    struct Edit {
        std::filesystem::path path;
        std::uint64_t serial = 0;
        // When the file was last saved, and when the game's thread learned of it.
        Clock::time_point last;
        Clock::time_point noticed;
        // When to try (again).
        Clock::time_point due;
        unsigned attempts = 0;
        // When the first of them failed.
        Clock::time_point failing{};
        // Nothing more can be done until something else is saved.
        bool blocked = false;
        // The contents of the file itself are to blame.
        bool broken = false;
        bool warned = false;
        // A file can be loaded twice, with and without premultiplied alpha.
        unsigned finishedVariants = 0;
    };
    using Edits = std::map<FileKey, Edit>;

    /** The job which the worker is doing, or whose result is being held. */
    struct ActiveJob {
        std::uint64_t id = 0;
        FileKey imageKey;
        bool premultiplied = false;
        // Every file which matters to the result and the serial of its edit,
        // or zero, to notice files which are saved (again) meanwhile.
        std::vector<std::pair<FileKey, std::uint64_t>> files;
        // One of them was saved a moment ago and may not be complete.
        Clock::time_point notBefore{};
        bool searchedSheets = false;
        bool stagingRequested = false;
        unsigned stagingWaits = 0;
    };

    /** Identifies a texture's current contents. */
    struct TextureContents {
        unsigned objectId = 0, name = 0;
        std::shared_ptr<TileGrid const> grid;
    };

    ~LiveReload() override;
    void tick(float);
    void update();
    void note(std::vector<FileEvent> events, Clock::time_point now);
    bool mayApply();

    void submitNext(Clock::time_point now);
    std::optional<ReloadJob> plan(FileKey const& key, Edit const& edit);
    void planImage(Edit const& edit, std::vector<cocos2d::CCTexture2D*> const& textures, ReloadJob& job);
    std::uint64_t cover(FileKey const& key);

    void finish(ReloadResult result, Clock::time_point now);
    bool isLatest(Edits::value_type const& edit) const;
    bool isOutdated() const;
    bool hasNewPartner() const;
    bool findSheets(ReloadResult const& result);
    enum class Outcome { Done, Hold };
    Outcome apply(ReloadResult& result, Clock::time_point now);
    void applyAtlas(AtlasResult& result, std::vector<FrameChange>& changes, Clock::time_point now);
    void fail(FileKey const& key, LoadStatus status, std::string const& message, Clock::time_point now);
    void waitFor(FileKey const& failed);
    void drop();

    std::vector<cocos2d::CCTexture2D*> texturesFrom(FileKey const& image);
    std::filesystem::path imageOf(Atlas const& atlas, cocos2d::CCTexture2D* texture) const;
    std::shared_ptr<TileGrid const> contentsOf(cocos2d::CCTexture2D* texture);
    static std::filesystem::path resolveImage(std::filesystem::path const& plist, std::string const& name);
    static void forgetContent(FileKey const& plist);

    static LiveReload* s_instance;
    // Never destroyed: joining its thread while the process exits can hang.
    static DirectoryWatcher* s_watcher;
    static FileKey s_root;
    static bool s_enabled, s_deferred;

    Edits m_edits;
    std::optional<ActiveJob> m_active;
    // A finished job waiting for the rest of a group of saves, or for its
    // pixels to be staged.
    std::optional<ReloadResult> m_held;
    // Since when, even if it was replaced by the result of a newer save.
    std::optional<Clock::time_point> m_waiting;
    unsigned m_restarts = 0;
    // During a native reload, the scene which was running when it began.
    std::optional<unsigned> m_reloadedScene;
    std::uint64_t m_nextSerial = 1, m_nextJob = 1;
    Clock::time_point m_lastEvent{};
    std::unordered_map<cocos2d::CCTexture2D*, TextureContents> m_contents;
    StagingBuffer m_staging;
    // Last: its thread writes to the staging memory.
    ReloadWorker m_worker;
};

}
