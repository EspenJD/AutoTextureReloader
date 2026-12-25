#include "LiveReload.hpp"

#include "Paths.hpp"
#include "ReloadDiagnostics.hpp"

#include <Geode/binding/GraphicsReloadLayer.hpp>
#include <Geode/binding/LoadingLayer.hpp>
#include <Geode/binding/PlayLayer.hpp>

#include <algorithm>
#include <exception>
#include <system_error>

using namespace cocos2d;

namespace atr {
namespace {
using namespace std::chrono_literals;

// A save often consists of several writes. Do not even look at the file yet.
constexpr auto kSettle = 8ms;
// Tools save an image and its plist one after the other; apply them together.
constexpr auto kQuiet = 35ms;
// Files which are saved continuously must still show up now and then.
constexpr auto kLongestQuiet = 400ms;
// An image with a new size almost always comes with a new plist.
constexpr auto kPlistExpected = 120ms;
// Do not mention problems which are likely to be over in a moment.
constexpr auto kWarnAfter = 500ms;
constexpr auto kGiveUpAfter = 8s;
// The game may be reading the old version of a file in the background.
constexpr auto kLookAgainAfter = 1500ms;
// Skipping files that are not loaded must not take a noticeable part of a frame.
constexpr auto kPlanningBudget = 1ms;
constexpr unsigned kMaxRestarts = 3;
// Uploading while the GPU still reads the previous image would take longer.
constexpr unsigned kMaxStagingWaits = 10;
constexpr std::size_t kStageFrom = 512 * 1024;
// Lent to the worker before it is known how much has changed. Asking for more
// afterwards takes another frame.
constexpr std::size_t kUsualChange = 4 * 1024 * 1024;

std::string_view lastComponent(std::string_view path) {
    auto const slash = path.find_last_of("/\\");
    return slash == path.npos ? path : path.substr(slash + 1);
}

/** A file name without its extension and quality suffix. */
template <class Char>
std::basic_string_view<Char> stem(std::basic_string_view<Char> name) {
    if (auto const dot = name.rfind(Char('.')); dot != name.npos) name = name.substr(0, dot);
    for (std::string_view const suffix : {"-xuhd", "-uhd", "-hd"}) {
        if (name.size() < suffix.size()) continue;
        auto const rest = name.size() - suffix.size();
        if (std::ranges::equal(name.substr(rest), suffix, [](Char a, char b) { return (a | 32) == b; }))
            return name.substr(0, rest);
    }
    return name;
}

/**
 * Whether a resource name could refer to a file. This cheaply rules out nearly
 * all cached resources before the few candidates are resolved to real paths.
 */
bool mayReferTo(std::string_view name, FileKey const& file) {
    auto const candidate = stem(lastComponent(name));
    auto const wanted = stem(std::wstring_view(file).substr(file.rfind(L'\\') + 1));
    if (std::ranges::any_of(candidate, [](char c) { return c < 0; })) return true;
    return std::ranges::equal(candidate, wanted, [](char a, wchar_t b) {
        return static_cast<wchar_t>(a >= 'A' && a <= 'Z' ? a + 32 : a) == b;
    });
}

template <class Visit>
void forEachEntry(CCDictionary* dictionary, Visit&& visit) {
    if (!dictionary) return;
    for (auto element = dictionary->m_pElements; element; element = static_cast<CCDictElement*>(element->hh.next))
        visit(std::string_view(element->getStrKey()), element->getObject());
}

CCDictionary* cachedTextures() {
    auto const cache = CCTextureCache::sharedTextureCache();
    return cache ? cache->m_pTextures : nullptr;
}

/** Whether the game or another mod has loaded a plist, no matter how. */
bool isLoadedSheet(FileKey const& plist) {
    auto const names = CCSpriteFrameCache::sharedSpriteFrameCache()->m_pLoadedFileNames;
    return names && std::ranges::any_of(*names, [&](std::string const& name) {
        return mayReferTo(name, plist) && (fileKey(resolveResource(name, false)) == plist
            || fileKey(resolveResource(name, true)) == plist);
    });
}

/** Whether a complete path ends with an image name from a plist, in any quality. */
bool isNamed(FileKey const& image, std::string const& name) {
    auto const path = stem(std::wstring_view(image));
    auto const key = fileKey(decodePath(name));
    auto const end = stem(std::wstring_view(key));
    return !end.empty() && path.size() > end.size() && path.ends_with(end) && path[path.size() - end.size() - 1] == L'\\';
}

/** How far the frames of a sheet reach beyond its image. */
CCSize overhang(CCSize const& needed, unsigned width, unsigned height) {
    return {std::max(0.f, needed.width - width), std::max(0.f, needed.height - height)};
}

bool contains(auto const& range, auto const& value) { return std::ranges::find(range, value) != range.end(); }
unsigned variant(bool premultiplied) { return premultiplied ? 2 : 1; }

/** Whether the game is in the middle of loading all of its resources. */
bool isGameLoading() {
    auto const scene = CCDirector::sharedDirector()->getRunningScene();
    auto const children = scene ? scene->getChildren() : nullptr;
    // It reloads resources behind an empty scene.
    if (!children || !children->count()) return true;
    for (unsigned i = 0; i < children->count(); ++i) {
        auto const child = children->objectAtIndex(i);
        if (geode::cast::typeinfo_cast<LoadingLayer*>(child)
            || geode::cast::typeinfo_cast<GraphicsReloadLayer*>(child)) return true;
    }
    return false;
}

} // namespace

LiveReload* LiveReload::s_instance = nullptr;
DirectoryWatcher* LiveReload::s_watcher = nullptr;
FileKey LiveReload::s_root;
bool LiveReload::s_enabled = true;
bool LiveReload::s_deferred = false;

void LiveReload::watch() {
    if (s_watcher) return;
    auto const root = std::filesystem::absolute(resourcesDirectory());
    s_root = fileKey(root);
    s_watcher = new DirectoryWatcher(root);
    geode::log::info("Watching {}", toUtf8(root));
}

void LiveReload::start() {
    if (s_instance) return;
    try {
        watch();
        s_instance = new LiveReload;
        CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
            schedule_selector(LiveReload::tick), s_instance, 0.f, false);
        // The scheduler keeps it alive.
        s_instance->release();
    } catch (std::exception const& error) {
        geode::log::error("Live texture reload could not start: {}", error.what());
    }
}

LiveReload::~LiveReload() { s_instance = nullptr; }

void LiveReload::setEnabled(bool enabled) { s_enabled = enabled; }
void LiveReload::setDeferred(bool deferred) { s_deferred = deferred; }

void LiveReload::nativeReloadStarting() {
    if (!s_instance) return;
    // Edits stay queued and are applied to whatever is loaded afterwards.
    releaseGraphics();
    // The current scene stays until the next frame.
    auto const scene = CCDirector::sharedDirector()->getRunningScene();
    s_instance->m_reloadedScene = scene ? scene->m_uID : 0;
}

void LiveReload::releaseGraphics() {
    if (!s_instance) return;
    s_instance->drop();
    s_instance->m_contents.clear();
    s_instance->m_staging.release();
}

void LiveReload::tick(float) {
#ifdef ATR_RUNTIME_TESTS
    diagnostics::TickTimer const timer;
#endif
    // Almost every frame ends here.
    if (m_edits.empty() && !s_watcher->hasChanges() && !m_staging.held()) return;
    try {
        update();
    } catch (std::exception const& error) {
        // Try the same edits again rather than losing them.
        geode::log::error("Applying a resource change failed: {}", error.what());
        auto const now = Clock::now();
        if (m_active) for (auto const& [key, serial] : m_active->files)
            if (serial) fail(key, LoadStatus::Retry, error.what(), now);
        drop();
    }
}

void LiveReload::update() {
    auto const now = Clock::now();
    if (s_watcher->hasChanges()) note(s_watcher->takeChanges(), now);
    if (!m_active) m_staging.releaseIfIdle(now);
    // Most frames with something left to do are waiting for another save.
    if (std::ranges::all_of(m_edits, [](auto const& entry) { return entry.second.blocked; })) return;
    if (!mayApply()) {
        // This can take long, for example until a level ends. The edits stay,
        // but do not keep hundreds of megabytes for them.
        if (m_active) drop();
        return;
    }

    if (m_worker.hasResult()) {
        auto result = m_worker.takeResult();
        if (result && m_active && result->id == m_active->id) {
            if (m_held) m_held->image = std::move(result->image);
            else m_held = std::move(result);
            m_active->id = 0;
        }
    }
    // A job without an id has finished and its result is being held.
    if (m_active && !m_active->id) finish(*std::exchange(m_held, std::nullopt), now);
    if (!m_active) submitNext(now);
}

void LiveReload::drop() {
    m_worker.cancel();
    m_active.reset();
    m_held.reset();
    m_waiting.reset();
}

void LiveReload::note(std::vector<FileEvent> events, Clock::time_point now) {
    // Something that could not be applied may have been waiting for this.
    for (auto& [key, edit] : m_edits) {
        if (!edit.blocked) continue;
        edit.blocked = false;
        edit.attempts = 0;
        edit.due = now + kSettle;
    }
    bool structural = false;
    for (auto& event : events) {
        structural = structural || event.structural;
        auto& edit = m_edits[std::move(event.key)];
        edit = {};
        edit.path = std::move(event.path);
        edit.serial = m_nextSerial++;
        edit.last = m_lastEvent = event.time;
        edit.noticed = now;
        edit.due = event.time + kSettle;
    }
    // Cocos remembers which file each resource name led to.
    if (structural) CCFileUtils::sharedFileUtils()->purgeCachedEntries();
}

bool LiveReload::mayApply() {
    if (!s_enabled) return false;
    if (s_deferred) if (auto const play = PlayLayer::get(); play && !play->m_isPaused) return false;
    if (isGameLoading()) return false;
    if (m_reloadedScene) {
        if (CCDirector::sharedDirector()->getRunningScene()->m_uID == *m_reloadedScene) return false;
        m_reloadedScene.reset();
    }
    return true;
}

void LiveReload::submitNext(Clock::time_point now) {
    // A replaced job may still be writing to the staging memory.
    m_worker.cancel();
    for (auto edit = m_edits.begin(); edit != m_edits.end() && Clock::now() - now < kPlanningBudget;) {
        if (edit->second.blocked || now < edit->second.due) { ++edit; continue; }
        std::optional<ReloadJob> job;
        try {
            job = plan(edit->first, edit->second);
        } catch (...) {
            // tick() postpones the files which the job covers.
            if (m_active->files.empty()) cover(edit->first);
            throw;
        }
        if (!job) {
            // Not loaded, so the game will read the new version when it needs
            // it, unless it is doing so right now. This frame may have taken
            // long, so do not count from when the file was saved.
            if (auto const again = edit->second.noticed + kLookAgainAfter; now < again) {
                edit->second.due = again;
                edit->second.attempts = 0;
                ++edit;
            } else edit = m_edits.erase(edit);
            continue;
        }
        if (now < m_active->notBefore) { ++edit; continue; }
        m_active->id = job->id = m_nextJob++;
        if (job->image) ++diagnostics::counters().imageRequests;
        m_worker.submit(std::move(*job));
        return;
    }
    m_active.reset();
}

/** Make the active job depend on a file; returns the serial of its edit, if any. */
std::uint64_t LiveReload::cover(FileKey const& key) {
    auto const edit = m_edits.find(key);
    auto const serial = edit != m_edits.end() ? edit->second.serial : 0;
    m_active->files.emplace_back(key, serial);
    if (!serial) return 0;
    // Its own time to try again can be much later, for example after a failure.
    m_active->notBefore = std::max(m_active->notBefore, edit->second.last + kSettle);
    return serial;
}

/** Collect everything that has to change together with an edited file. */
std::optional<ReloadJob> LiveReload::plan(FileKey const& key, Edit const& edit) {
    auto& frames = FrameTable::get();
    frames.removeUnloaded();
    m_active.emplace();
    ReloadJob job;
    auto const unfinished = [this](FileKey const& image, Edit const& saved) {
        auto textures = texturesFrom(image);
        std::erase_if(textures, [&](CCTexture2D* texture) {
            return saved.finishedVariants & variant(texture->hasPremultipliedAlpha());
        });
        return textures;
    };
    if (isImageKey(key)) {
        auto const textures = unfinished(key, edit);
        if (textures.empty()) return std::nullopt;
        m_active->imageKey = key;
        planImage(edit, textures, job);
        return job;
    }

    // The game also caches parsed plists, loaded or not.
    forgetContent(key);
    auto const atlas = frames.find(key);
    auto const texture = atlas ? frames.textureOf(*atlas) : nullptr;
    m_active->imageKey = fileKey(atlas ? imageOf(*atlas, texture) : resolveImage(edit.path, {}));
    // Another mod can have loaded it without the game's own function. What it
    // contains is only known once it has been read; see findSheets(). Cocos
    // sometimes forgets which plists it has loaded, but not their images.
    if (!atlas && !isLoadedSheet(key) && texturesFrom(m_active->imageKey).empty()) return std::nullopt;
    // As long as the image cannot be used, the plist has to wait as well.
    if (auto const image = m_edits.find(m_active->imageKey); image != m_edits.end()) {
        auto const textures = unfinished(image->first, image->second);
        if (atlas ? contains(textures, texture) : !textures.empty()) {
            if (image->second.attempts) m_active->notBefore = image->second.due;
            planImage(image->second, textures, job);
            return job;
        }
    }
    cover(key);
    cover(m_active->imageKey);
    job.atlases.push_back({edit.path, key, atlas ? atlas->applied : nullptr, true, !atlas});
    return job;
}

void LiveReload::planImage(Edit const& edit, std::vector<CCTexture2D*> const& textures, ReloadJob& job) {
    cover(m_active->imageKey);
    ImageRequest request;
    request.path = edit.path;
    request.save = edit.serial;
    request.maxSize = maxTextureSize();
    CCTexture2D* first = nullptr;
    for (auto const texture : textures) {
        if (!first) {
            first = texture;
            request.premultiplied = texture->hasPremultipliedAlpha();
            request.currentWidth = texture->getPixelsWide();
            request.currentHeight = texture->getPixelsHigh();
            request.applied = contentsOf(texture);
        } else if (texture->hasPremultipliedAlpha() == request.premultiplied
            && contentsOf(texture) != request.applied) request.applied.reset();
    }
    m_active->premultiplied = request.premultiplied;
    // Without a version to compare with, the whole image will be uploaded.
    if (auto const size = std::size_t(request.currentWidth) * request.currentHeight * 4; size >= kStageFrom)
        job.staging = m_staging.acquire(request.applied ? std::min(size, kUsualChange) : size);

    auto& frames = FrameTable::get();
    auto const add = [&](std::filesystem::path const& path, FileKey const& key, Atlas const* atlas) {
        auto const edited = cover(key) != 0;
        if (edited) forgetContent(key);
        job.atlases.push_back({path, key, atlas ? atlas->applied : nullptr, edited, !atlas});
    };
    for (auto const& [key, atlas] : frames.atlases()) {
        auto const texture = frames.textureOf(atlas);
        if (contains(textures, texture) && texture->hasPremultipliedAlpha() == request.premultiplied)
            add(atlas.path, key, &atlas);
    }
    // The sheet of another mod, which nearly always has the name of its image.
    auto const plist = std::filesystem::path(edit.path).replace_extension(L".plist");
    std::error_code error;
    if (auto const key = fileKey(plist); !frames.find(key)
        && (m_edits.contains(key) || std::filesystem::is_regular_file(plist, error))) add(plist, key, nullptr);
    job.image = std::move(request);
}

/** Whether the active job has loaded an edit's newest version of the file. */
bool LiveReload::isLatest(Edits::value_type const& edit) const {
    return std::ranges::contains(m_active->files, std::pair(edit.first, edit.second.serial));
}

bool LiveReload::isOutdated() const {
    return std::ranges::any_of(m_active->files, [this](auto const& file) {
        auto const edit = m_edits.find(file.first);
        return (edit != m_edits.end() ? edit->second.serial : 0) != file.second;
    });
}

/** Whether a related file which had not been saved when the job began has been saved since. */
bool LiveReload::hasNewPartner() const {
    return std::ranges::any_of(m_active->files, [this](auto const& file) {
        return !file.second && m_edits.contains(file.first);
    });
}

void LiveReload::finish(ReloadResult result, Clock::time_point now) {
    // A new job always covers a new partner, so only the other case can go on forever.
    if (hasNewPartner() || (m_restarts < kMaxRestarts && isOutdated())) {
        ++m_restarts;
        m_active.reset();
        return;
    }
    // The game may have unloaded some of these sheets in the meantime.
    FrameTable::get().removeUnloaded();
    if (!std::exchange(m_active->searchedSheets, true) && findSheets(result)) {
        // Now it is known which other files these belong to.
        m_active.reset();
        return;
    }
    // An image which belongs to no sheet has no other files to wait for.
    auto const alone = result.image && m_active->files.size() == 1;
    // Once an image and all of its plists have been saved, no other file
    // matters. Until then, a tool may be writing all images before the plists.
    // What is left from an earlier save may be about to be replaced as well.
    auto last = m_lastEvent;
    if (auto const image = result.image ? m_edits.find(m_active->imageKey) : m_edits.end(); image != m_edits.end()) {
        auto const saved = image->second.last;
        auto newest = saved;
        if (std::ranges::all_of(m_active->files, [&](auto const& file) {
                auto const edit = m_edits.find(file.first);
                if (edit == m_edits.end()) return false;
                newest = std::max(newest, edit->second.last);
                return edit->second.last + kQuiet >= saved && edit->second.last <= saved + kLongestQuiet;
            })) last = newest;
    }
    if (!alone && now - last < kQuiet) {
        if (!m_waiting) m_waiting = now;
        if (now - *m_waiting < kLongestQuiet) {
            m_held = std::move(result);
            return;
        }
    }
    if (apply(result, now) == Outcome::Hold) {
        m_held = std::move(result);
        return;
    }
    m_active.reset();
    m_waiting.reset();
    m_restarts = 0;
}

/**
 * Get to know sheets which another mod loaded, now that their plists have been
 * read. Returns whether there were any new ones.
 */
bool LiveReload::findSheets(ReloadResult const& result) {
    auto& frames = FrameTable::get();
    bool found = false;
    for (auto const& loaded : result.atlases) {
        auto const known = frames.find(loaded.key);
        if (!loaded.document || (known && !known->incomplete)) continue;
        // The plist may have been changed to use another image than the one on screen.
        auto textures = texturesFrom(m_active->imageKey);
        if (auto const image = fileKey(resolveImage(loaded.path, loaded.document->textureName())); image != m_active->imageKey)
            for (auto const texture : texturesFrom(image)) textures.push_back(texture);
        found = frames.adopt(loaded.path, loaded.key, *loaded.document, [&](CCTexture2D* texture) {
            if (contains(textures, texture)) return true;
            // The game removes an icon's texture from its cache and keeps the frames.
            bool cached = false;
            forEachEntry(cachedTextures(), [&](std::string_view, CCObject* object) { cached = cached || object == texture; });
            return !cached;
        }) || found;
        // With texture packs, one name stands for several images, and the game
        // would find the first of them. The mod may have chosen another one.
        if (auto const atlas = frames.find(loaded.key); atlas && atlas->textureName.empty()
            && isNamed(fileKey(imageOf(*atlas, frames.textureOf(*atlas))), loaded.document->textureName()))
            atlas->textureName = loaded.document->textureName();
    }
    return found;
}

LiveReload::Outcome LiveReload::apply(ReloadResult& result, Clock::time_point now) {
    auto& frames = FrameTable::get();
    auto const& active = *m_active;
    auto image = result.image ? &*result.image : nullptr;
    if (!image && result.atlases.empty()) {
        for (auto const& [key, serial] : active.files) if (serial) fail(key, LoadStatus::Retry, "out of memory", now);
        return Outcome::Done;
    }
    if (image && image->status != LoadStatus::Ok) {
        fail(active.imageKey, image->status, image->message, now);
        // The plists describe the new image. Without it, keep what is on screen.
        if (m_edits.contains(active.imageKey)) {
            waitFor(active.imageKey);
            return Outcome::Done;
        }
        image = nullptr;
    }
    auto const pixels = image ? image->image.get() : nullptr;

    std::vector<CCTexture2D*> textures;
    bool resized = false;
    if (image) {
        textures = texturesFrom(active.imageKey);
        std::erase_if(textures, [&](CCTexture2D* texture) {
            return texture->hasPremultipliedAlpha() != active.premultiplied;
        });
        resized = std::ranges::any_of(textures, [&](CCTexture2D* texture) {
            return texture->getPixelsWide() != pixels->width || texture->getPixelsHigh() != pixels->height;
        });
    }

    bool plistArrived = false;
    FileKey const* missingPlist = nullptr;
    auto const imageEdit = m_edits.find(active.imageKey);
    for (auto const& atlas : result.atlases) {
        if (!atlas.edited) continue;
        if (atlas.status == LoadStatus::Ok) {
            // One saved before the image may belong to the image's old version.
            auto const edit = m_edits.find(atlas.key);
            plistArrived = plistArrived || atlas.notAtlas || (atlas.previous && !atlas.changes.empty())
                || (edit != m_edits.end() && imageEdit != m_edits.end() && edit->second.last >= imageEdit->second.last);
            continue;
        }
        fail(atlas.key, atlas.status, atlas.message, now);
        // An image with a new size needs its plist. One with the same size may
        // have another layout too, but probably does not if this takes longer.
        auto const edit = m_edits.find(atlas.key);
        if (image && edit != m_edits.end()
            && (resized || (!edit->second.blocked && now - edit->second.failing < kWarnAfter))) missingPlist = &atlas.key;
    }
    if (missingPlist) {
        waitFor(*missingPlist);
        return Outcome::Done;
    }

    if (resized) {
        bool describesSheet = false;
        for (auto const& [key, atlas] : frames.atlases()) {
            if (!contains(textures, frames.textureOf(atlas))) continue;
            describesSheet = true;
            auto const loaded = std::ranges::find_if(result.atlases, [&key](AtlasResult const& candidate) {
                return candidate.key == key && candidate.status == LoadStatus::Ok;
            });
            auto const fresh = loaded != result.atlases.end() ? &*loaded : nullptr;
            auto document = fresh ? fresh->document : atlas.applied;
            if (fresh && fresh->edited) {
                if (fresh->notAtlas) continue;
                if (document->textureName() != atlas.textureName) {
                    auto const next = resolveImage(atlas.path, document->textureName());
                    std::error_code error;
                    if (auto const other = fileKey(next); other != active.imageKey) {
                        // This plist is moving on, unless its other image cannot be used.
                        if (isInside(other, s_root) && std::filesystem::is_regular_file(next, error)) continue;
                        document = atlas.applied;
                    }
                }
            }
            auto const extent = frames.extentOf(atlas);
            auto const texture = frames.textureOf(atlas);
            auto const needed = document ? frames.extentOf(atlas, *document, texture) : extent;
            // Some texture packs have frames which reach beyond their image.
            auto const before = overhang(extent, texture->getPixelsWide(), texture->getPixelsHigh());
            auto const after = overhang(needed, pixels->width, pixels->height);
            if (after.width <= before.width + .01f && after.height <= before.height + .01f) continue;
            fail(active.imageKey, LoadStatus::Retry, fmt::format("its new size {}x{} is too small for the frames in {}",
                pixels->width, pixels->height, toUtf8(atlas.path.filename())), now);
            waitFor(active.imageKey);
            return Outcome::Done;
        }
        // fail() can have dropped the edit, so do not reuse imageEdit.
        auto const edit = m_edits.find(active.imageKey);
        if (describesSheet && !plistArrived && edit != m_edits.end() && now - edit->second.last < kPlistExpected) {
            if (isLatest(*edit)) return Outcome::Hold;
            // It has been saved again. Waiting with the old version for the end
            // of a series of saves would keep every other edit waiting as well.
            edit->second.due = std::max(edit->second.due, edit->second.last + kPlistExpected);
            return Outcome::Done;
        }
    }

    if (image && !image->staged && !m_active->stagingRequested && areaBytes(image->areas) >= kStageFrom) {
        if (m_staging.isBusy() && m_active->stagingWaits++ < kMaxStagingWaits) return Outcome::Hold;
        m_active->stagingRequested = true;
        if (auto const memory = m_staging.acquire(areaBytes(image->areas)); !memory.empty()) {
            m_active->id = m_nextJob++;
            ++diagnostics::counters().stagingRequests;
            m_worker.stage(m_active->id, image->image, image->areas, memory);
            return Outcome::Hold;
        }
    }

    auto& counters = diagnostics::counters();
    std::vector<ResizedTexture> resizedTextures;
    std::string problem;
    if (image) {
        for (auto const texture : textures) {
            auto const oldSize = texture->getContentSize();
            auto const changesSize = texture->getPixelsWide() != pixels->width || texture->getPixelsHigh() != pixels->height;
            m_contents.erase(texture);
            problem = uploadTexture(texture, {*pixels, image->areas, image->staged ? m_staging.name() : 0});
            if (!problem.empty()) break;
            m_contents[texture] = {texture->m_uID, texture->getName(), pixels->grid};
            if (changesSize) resizedTextures.push_back({texture, oldSize});
            ++counters.imageUploads;
            counters.stagedUploads += image->staged;
            counters.uploadedBytes += areaBytes(image->areas);
        }
        if (image->staged) m_staging.uploaded();
        if (!problem.empty()) {
            // The textures before it have changed all the same.
            SpriteTracker::get().refresh({}, resizedTextures);
            fail(active.imageKey, LoadStatus::Retry, problem, now);
            waitFor(active.imageKey);
            // The GPU has probably run out of memory.
            m_staging.release();
            return Outcome::Done;
        }

        // Another version of the texture with different alpha may be left.
        if (auto const edit = m_edits.find(active.imageKey); edit != m_edits.end() && isLatest(*edit)) {
            edit->second.finishedVariants |= variant(active.premultiplied);
            auto const left = texturesFrom(active.imageKey);
            auto const finished = std::ranges::all_of(left, [&](CCTexture2D* texture) {
                return edit->second.finishedVariants & variant(texture->hasPremultipliedAlpha());
            });
            if (finished) m_edits.erase(edit);
        }
    }

    std::vector<FrameChange> changes;
    auto const commitsBefore = counters.atlasCommits;
    for (auto& atlas : result.atlases)
        if (atlas.edited && atlas.status == LoadStatus::Ok) applyAtlas(atlas, changes, now);
    counters.framesChanged += changes.size();
    SpriteTracker::get().refresh(changes, resizedTextures);

    auto const committed = counters.atlasCommits != commitsBefore;
    if (image && !resized && !committed) ++counters.pixelOnlyUpdates;
    if (!image && committed) ++counters.metadataOnlyUpdates;
    if (image || committed) {
        geode::log::debug("Applied {}", geode::utils::string::wideToUtf8(active.files.front().first));
        // An edit which did not fit before may do so now.
        for (auto& [key, edit] : m_edits) edit.blocked = edit.blocked && edit.broken;
    }
    return Outcome::Done;
}

void LiveReload::applyAtlas(AtlasResult& result, std::vector<FrameChange>& changes, Clock::time_point now) {
    auto& frames = FrameTable::get();
    auto const atlas = frames.find(result.key);
    auto const finished = [&] {
        if (auto const edit = m_edits.find(result.key); edit != m_edits.end() && isLatest(*edit)) m_edits.erase(edit);
    };
    if (!atlas) return finished();

    auto document = result.notAtlas ? std::make_shared<AtlasDocument const>() : result.document;
    // The differences only hold if the version they refer to is still current.
    auto differences = atlas->applied && atlas->applied == result.previous && !result.notAtlas ? &result.changes : nullptr;
    auto const before = frames.textureOf(*atlas);
    auto texture = before;
    if (!result.notAtlas && (!texture || document->textureName() != atlas->textureName)) {
        auto const& imageName = document->textureName();
        auto const path = resolveImage(atlas->path, imageName);
        auto const key = fileKey(path);
        if (!texture || key != fileKey(imageOf(*atlas, texture))) {
            if (!isInside(key, s_root))
                return fail(result.key, LoadStatus::Invalid, "its image must be inside the Resources folder", now);
            auto const loaded = texturesFrom(key);
            if (!loaded.empty() && m_edits.contains(key)) return fail(result.key, LoadStatus::Retry,
                "the new version of its image " + toUtf8(path.filename()) + " is not on screen yet", now);
            auto const name = encodePath(path);
            if (loaded.empty() && name.empty()) return fail(result.key, LoadStatus::Invalid,
                "the game cannot open its image " + toUtf8(path) + " because of the letters in its path", now);
            auto const next = loaded.empty()
                ? CCTextureCache::sharedTextureCache()->addImage(name.c_str(), true) : loaded.front();
            if (!next) return fail(result.key, LoadStatus::Retry,
                "its image " + toUtf8(path.filename()) + " cannot be loaded", now);
            texture = next;
            differences = nullptr;
        }
        if (!imageName.empty() && (decodePath(imageName).has_root_path() || fileKey(resolveResource(imageName, false)) != key))
            geode::log::warn("{} names the image \"{}\". The game will not find that after a restart, because names are relative to Resources",
                toUtf8(atlas->path), imageName);
    }
    if (!result.notAtlas) {
        auto const missing = overhang(frames.extentOf(*atlas, *document, texture), texture->getPixelsWide(), texture->getPixelsHigh());
        if (missing.width > .01f || missing.height > .01f) {
            // Some texture packs have frames which reach beyond their image.
            auto const allowed = before ? overhang(frames.extentOf(*atlas), before->getPixelsWide(), before->getPixelsHigh()) : CCSize();
            if (missing.width > allowed.width + .01f || missing.height > allowed.height + .01f)
                return fail(result.key, LoadStatus::Retry, fmt::format("its frames do not fit into the {}x{} image",
                    texture->getPixelsWide(), texture->getPixelsHigh()), now);
        }
    }

    frames.apply(*atlas, std::move(document), differences, texture, changes);
    ++diagnostics::counters().atlasCommits;
    finished();
}

void LiveReload::fail(FileKey const& key, LoadStatus status, std::string const& message, Clock::time_point now) {
    auto const found = m_edits.find(key);
    // A newer version of the file has not been tried yet.
    if (found == m_edits.end() || !isLatest(*found)) return;
    auto& edit = found->second;
    if (!edit.attempts) edit.failing = now;
    auto const age = now - edit.failing;
    // It may be about to be replaced. Otherwise it was deleted, which changes
    // nothing on screen.
    if (status == LoadStatus::Missing && age > kWarnAfter) { m_edits.erase(found); return; }
    edit.broken = status == LoadStatus::Invalid;
    edit.blocked = edit.broken || age > kGiveUpAfter;
    edit.due = now + 25ms * (1u << std::min(edit.attempts++, 4u));
    if (edit.warned || status == LoadStatus::Missing || (!edit.blocked && age < kWarnAfter)) return;
    edit.warned = true;
    geode::log::warn("{} is not applied yet: {}", toUtf8(edit.path), message);
}

/**
 * Keep all edits of the active job for later, because one of them has just
 * failed and the others belong to it. They are tried again and given up together.
 */
void LiveReload::waitFor(FileKey const& failed) {
    auto const reason = m_edits.find(failed);
    if (reason == m_edits.end()) return;
    for (auto const& [file, serial] : m_active->files) {
        auto const edit = m_edits.find(file);
        if (edit == m_edits.end() || edit == reason) continue;
        edit->second.due = std::max(edit->second.due, reason->second.due);
        edit->second.blocked = edit->second.blocked || reason->second.blocked;
    }
}

/** The loaded textures whose pixels come from an image file. */
std::vector<CCTexture2D*> LiveReload::texturesFrom(FileKey const& image) {
    std::vector<CCTexture2D*> textures;
    forEachEntry(cachedTextures(), [&](std::string_view name, CCObject* object) {
        auto const texture = static_cast<CCTexture2D*>(object);
        if (mayReferTo(name, image) && !contains(textures, texture)
            && fileKey(resolveResource(std::string(name), true)) == image) textures.push_back(texture);
    });
    // Frames keep a texture alive after the game drops it from its cache.
    auto& frames = FrameTable::get();
    for (auto const& [key, atlas] : frames.atlases()) {
        auto const name = atlas.textureName.empty() ? toUtf8(atlas.path.filename()) : atlas.textureName;
        if (!mayReferTo(name, image)) continue;
        auto const texture = frames.textureOf(atlas);
        if (texture && !contains(textures, texture) && fileKey(imageOf(atlas, texture)) == image) textures.push_back(texture);
    }
    return textures;
}

/** The file which a loaded sheet's texture came from. */
std::filesystem::path LiveReload::imageOf(Atlas const& atlas, CCTexture2D* texture) const {
    std::filesystem::path path;
    if (texture) forEachEntry(cachedTextures(), [&](std::string_view name, CCObject* object) {
        if (object == texture && path.empty()) path = resolveResource(std::string(name), true);
    });
    return path.empty() ? resolveImage(atlas.path, atlas.textureName) : path;
}

std::filesystem::path LiveReload::resolveImage(std::filesystem::path const& plist, std::string const& name) {
    // Without metadata Cocos uses the image next to the plist.
    if (name.empty()) return std::filesystem::path(plist).replace_extension(L".png");
    // Only compare a complete path with others; see isInside() for the rest. If
    // it names another computer, just checking for the file would contact that.
    auto const relative = decodePath(name);
    if (relative.has_root_path()) return relative;
    // The game looks for it as for any other resource, so the plists in icons/
    // name their image as "icons/...".
    std::error_code error;
    auto const path = resolveResource(name, false);
    if (std::filesystem::is_regular_file(path, error)) return path;
    // The game would not find this one, but it is obvious what was meant.
    return plist.parent_path() / relative;
}

/** The tiles of the image which a texture currently shows, if known. */
std::shared_ptr<TileGrid const> LiveReload::contentsOf(CCTexture2D* texture) {
    auto const known = m_contents.find(texture);
    if (known == m_contents.end()) return nullptr;
    // The address can belong to a newer texture, or the game reloaded this one.
    if (known->second.objectId == texture->m_uID && known->second.name == texture->getName()) return known->second.grid;
    m_contents.erase(known);
    return nullptr;
}

/** Make the game read a plist from disk the next time it loads it. */
void LiveReload::forgetContent(FileKey const& plist) {
    auto const manager = CCContentManager::sharedManager();
    if (!manager || !manager->m_pDictCache) return;
    std::vector<std::string> names;
    // Dropping another quality or folder's plist by accident is harmless.
    forEachEntry(manager->m_pDictCache, [&](std::string_view name, CCObject*) {
        if (mayReferTo(name, plist)) names.emplace_back(name);
    });
    for (auto const& name : names) manager->m_pDictCache->removeObjectForKey(name);
}

}
