#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/CCTextureCache.hpp>
#include <Geode/modify/CCSpriteFrameCache.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include "AtlasReload.hpp"
#include "AtlasInventory.hpp"
#include "NativeAtlasCatalog.hpp"
#include "DirectoryWatcher.hpp"
#include "FileWatcher.hpp"
#include "SpriteRefresh.hpp"
#include "TextureReload.hpp"
#include "TextureWorker.hpp"
#include "FileVersion.hpp"
#include "ReloadDiagnostics.hpp"
#include <algorithm>
#include <cwctype>
#include <deque>
#include <map>
#include <set>
#include <atomic>
#include <optional>
#include <unordered_map>

using namespace geode::prelude;
namespace {
using Path = std::filesystem::path;
Path normalized(Path path) {
    auto text = path.lexically_normal().native();
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) { return std::towlower(c); });
    return Path(text);
}
Path resolve(std::string const& name, bool skipSuffix = true) {
    Path path(utils::string::utf8ToWide(name));
    if (!path.is_absolute()) {
        path = Path(utils::string::utf8ToWide(std::string(
            CCFileUtils::sharedFileUtils()->fullPathForFilename(name.c_str(), skipSuffix))));
        if (!path.is_absolute()) path = dirs::getGameDir() / path;
    }
    return normalized(path);
}
bool inside(Path const& path, Path const& root) {
    auto a = path.begin();
    for (auto b = root.begin(); b != root.end(); ++b, ++a)
        if (a == path.end() || *a != *b) return false;
    return a != path.end();
}
bool isImage(Path const& path) {
    auto ext = path.extension().native();
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg";
}

class LiveReload final : public CCObject {
public:
    ~LiveReload() override { s_instance = nullptr; }
    static void start() {
        if (s_instance) return;
        auto service = new LiveReload;
        s_instance = service;
        CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
            schedule_selector(LiveReload::tick), service, 0.f, false);
        service->release();
        log::info("Live PNG/plist reload watching {}", utils::string::pathToString(dirs::getResourcesDir()));
    }
    static void beginNativeReload() {
        s_reloading = true;
        atr::sprite_refresh::beginReload();
        atr::clearNativeAtlasCatalog();
        if (!s_instance) return;
        auto& service = *s_instance;
        service.cancelInventory();
        service.m_watcher.setPaths({});
        service.m_entries.clear();
        service.m_texturePaths.clear();
        service.m_atlases.clear();
        service.m_probed.clear();
        service.m_pending.clear();
        service.m_queued.clear();
        service.m_warned.clear();
        service.m_retry.clear();
        service.m_appliedVersions.clear();
        service.m_unconfirmedImages.clear();
        service.m_unconfirmedAtlases.clear();
        service.m_inventoryRetries.clear();
        service.m_worker.clear();
        service.m_requested.reset();
        service.m_ready.reset();
        service.m_uploadPath.clear();
        service.m_uploadVersion = {};
        service.m_uploadedTargets.clear();
        ++service.m_generation;
        s_inventoryDirty = true;
    }
    static void endNativeReload() {
        atr::sprite_refresh::endReload();
        s_reloading = false;
    }
    static void inventoryChanged() { s_inventoryDirty.store(true, std::memory_order_relaxed); }
private:
    static inline LiveReload* s_instance = nullptr;
    static inline bool s_reloading = false;
    static inline std::atomic_bool s_inventoryDirty{true};
    struct Entry { std::string key; CCTexture2D* identity; };
    struct Atlas {
        Path source;
        std::string declaredSource;
        atr::AtlasOwnership ownership;
        atr::FileVersion version;
        bool needsCommit = false;
        std::uint64_t nativeRevision = 0;
    };
    Path m_root = normalized(std::filesystem::absolute(dirs::getResourcesDir()));
    // Directory notifications are primary. Slow background metadata polling
    // recovers missed events and timestamp-preserving saves without idle I/O
    // across the entire loaded resource set five times per second.
    atr::FileWatcher m_watcher{std::chrono::milliseconds(2000)};
    atr::DirectoryWatcher m_directory{m_root};
    atr::TextureWorker m_worker;
    atr::AtlasInventoryWorker m_inventoryWorker;
    std::map<Path, std::vector<Entry>> m_entries;
    std::unordered_map<CCTexture2D*, Path> m_texturePaths;
    std::map<Path, Atlas> m_atlases;
    std::set<Path> m_probed;
    std::deque<Path> m_pending;
    std::set<Path> m_queued;
    std::set<Path> m_warned;
    std::map<Path, std::pair<unsigned, std::chrono::steady_clock::time_point>> m_retry;
    std::map<Path, atr::FileVersion> m_appliedVersions;
    std::set<Path> m_unconfirmedImages;
    std::set<Path> m_unconfirmedAtlases;
    struct ImageRequest {
        Path path;
        atr::FileVersion version;
        std::uint64_t generation;
        bool premultiplied;
    };
    std::optional<ImageRequest> m_requested;
    std::optional<atr::TextureWorkResult> m_ready;
    std::uint64_t m_generation = 0;
    unsigned m_textureCount = 0;
    std::size_t m_atlasCount = 0;
    bool m_preparing = false;
    Path m_uploadPath;
    atr::FileVersion m_uploadVersion;
    std::set<CCTexture2D*> m_uploadedTargets;
    bool m_defer = false;
    float m_settingsElapsed = 1.f;
    bool m_enabled = true;
    bool m_reconcile = false;

    struct AtlasCandidate { Path path; Path hint; };
    struct Registration {
        AtlasCandidate candidate;
        std::shared_ptr<atr::InventoryDocument const> document;
        Ref<CCTexture2D> texture;
        Atlas record;
        std::size_t position = 0;
        // Fallback inventories first identify the currently loaded quality
        // variant from cached frames. Native snapshots already know it.
        bool selecting = false;
        bool mixedTextures = false;
    };
    struct OwnershipRefresh {
        Path path;
        std::map<std::string, CCSpriteFrame*, std::less<>>::iterator cursor;
        bool selected = false;
    };
    bool m_inventoryBusy = false;
    bool m_waitingVersions = false;
    std::uint64_t m_inventoryGeneration = 0;
    std::deque<AtlasCandidate> m_inventoryCandidates;
    std::deque<Path> m_refreshAtlases;
    std::optional<OwnershipRefresh> m_ownershipRefresh;
    std::optional<AtlasCandidate> m_waitingAtlas;
    std::optional<Registration> m_registration;
    std::optional<atr::InventoryWorkResult> m_inventoryResult;
    std::size_t m_versionPosition = 0;
    std::map<Path, atr::FileVersion> m_inventoryVersions;
    std::set<Path> m_inventoryChanges;
    std::map<Path, std::pair<unsigned, std::chrono::steady_clock::time_point>> m_inventoryRetries;

    void retryInventory(Path const& path) {
        auto& retry = m_inventoryRetries[path];
        if (retry.first < 6) {
            ++retry.first;
            retry.second = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        }
    }

    void queue(Path const& path, bool fresh = true) {
        if (!inside(path, m_root)) return;
        if (fresh) {
            m_retry.erase(path);
            m_inventoryRetries.erase(path);
            if (path.extension() == L".plist" && !m_atlases.contains(path)) {
                m_probed.erase(path);
                s_inventoryDirty = true;
            }
        }
        // Directory notifications are debounced and can arrive after the
        // initial inventory finishes. Its disk baseline may include an edit
        // which the native texture has never seen. Apply the first notification
        // for a newly discovered image even if those file versions match.
        if (fresh && m_unconfirmedImages.erase(path)) m_appliedVersions[path] = {};
        if (fresh && m_unconfirmedAtlases.erase(path)) {
            if (auto atlas = m_atlases.find(path); atlas != m_atlases.end()) {
                atlas->second.version = {};
                atlas->second.needsCommit = true;
            }
        }
        if (fresh && m_inventoryBusy) {
            // A baseline read may already contain this edit while Cocos still
            // displays the old version. Never swallow it as an initial state.
            m_inventoryChanges.insert(path);
            if (isImage(path)) m_appliedVersions[path] = {};
            if (auto atlas = m_atlases.find(path); atlas != m_atlases.end()) {
                atlas->second.version = {};
                atlas->second.needsCommit = true;
            }
        }
        if (m_queued.insert(path).second) m_pending.push_back(path);
    }
    atr::PreparedTexture const* preparedImage(CCTexture2D* texture, Path const& path) {
        if (m_requested && m_requested->path == path && !m_ready) {
            m_preparing = true;
            return nullptr;
        }
        auto version = atr::fileVersion(path);
        if (!version.exists) { warn(path, "image is missing or busy"); return nullptr; }
        auto premultiplied = texture->hasPremultipliedAlpha();
        if (m_requested && m_requested->path == path
            && m_requested->version == version && m_requested->premultiplied == premultiplied) {
            if (!m_ready) { m_preparing = true; return nullptr; }
            if (m_ready->result.status != atr::ReloadStatus::Updated) {
                warn(path, m_ready->result.message);
                m_ready.reset(); m_requested.reset();
                return nullptr;
            }
            if (m_ready->version != version) {
                m_ready.reset(); m_requested.reset();
                m_preparing = true;
                return nullptr;
            }
            return &m_ready->image;
        }
        GLint maxSize{};
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxSize);
        auto generation = ++m_generation;
        m_ready.reset();
        m_requested = ImageRequest{path, version, generation, premultiplied};
        if (!m_worker.request(path, generation, premultiplied, static_cast<unsigned>(maxSize))) {
            m_requested.reset();
            warn(path, "image preparation queue is busy");
            return nullptr;
        }
        ++atr::diagnostics::counters().imageRequests;
        m_preparing = true;
        return nullptr;
    }
    CCTexture2D* textureFor(Path const& path) {
        auto found = m_entries.find(path);
        if (found == m_entries.end()) return nullptr;
        auto dictionary = CCTextureCache::sharedTextureCache()->m_pTextures;
        for (auto const& entry : found->second) {
            auto texture = static_cast<CCTexture2D*>(dictionary->objectForKey(entry.key));
            if (texture && texture == entry.identity) return texture;
        }
        return nullptr;
    }
    Path pathForTexture(CCTexture2D* texture, Path const& preferred = {}) {
        if (!texture) return {};
        if (!preferred.empty()) {
            auto found = m_entries.find(preferred);
            if (found != m_entries.end() && std::any_of(
                    found->second.begin(), found->second.end(),
                    [texture](Entry const& entry) { return entry.identity == texture; })) {
                return preferred;
            }
        }
        if (auto found = m_texturePaths.find(texture); found != m_texturePaths.end()
            && textureFor(found->second) == texture) return found->second;
        return {};
    }
    CCTexture2D* textureFromOwnedFrames(Atlas const& record) {
        if (record.ownership.frames.empty()) return nullptr;
        auto frameCache = CCSpriteFrameCache::sharedSpriteFrameCache();
        if (!frameCache || !frameCache->m_pSpriteFrames) return nullptr;

        CCTexture2D* result = nullptr;
        for (auto const& [name, identity] : record.ownership.frames) {
            (void)identity;
            auto frame = static_cast<CCSpriteFrame*>(
                frameCache->m_pSpriteFrames->objectForKey(name));
            if (!frame || !frame->getTexture()) continue;

            if (!result) result = frame->getTexture();
            else if (result != frame->getTexture()) return nullptr;
        }
        // An owned name is enough to recover the active quality variant after
        // Cocos has recreated the frame object. The texture still has to be
        // present in the current cache inventory; otherwise a stale retained
        // frame must not select an unavailable source.
        return result && !pathForTexture(result).empty() ? result : nullptr;
    }
    static std::wstring qualityStem(Path const& path) {
        auto stem = path.stem().native();
        std::transform(stem.begin(), stem.end(), stem.begin(), [](wchar_t c) {
            return std::towlower(c);
        });
        for (auto suffix : {std::wstring(L"-uhd"), std::wstring(L"-hd")}) {
            if (stem.size() >= suffix.size()
                && stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) == 0) {
                stem.erase(stem.size() - suffix.size());
                break;
            }
        }
        return stem;
    }
    static bool hintMatchesDeclared(Path const& hint, std::string const& declared) {
        if (!hint.empty() && !declared.empty()) {
            auto declaredPath = Path(utils::string::utf8ToWide(declared));
            return !qualityStem(hint).empty()
                && qualityStem(hint) == qualityStem(declaredPath);
        }
        return false;
    }
    void warn(Path const& path, std::string const& message) {
        if (m_warned.insert(path).second)
            log::warn("Waiting to reload {}: {}", utils::string::pathToString(path), message);
        auto& attempt = m_retry[path];
        if (attempt.first < 12) {
            ++attempt.first;
            attempt.second = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        }
    }
    void invalidateContent(Path const& path) {
        auto cache = CCContentManager::sharedManager()->m_pDictCache;
        std::vector<std::string> keys;
        for (auto [key, value] : CCDictionaryExt<std::string, CCObject*>(cache))
            if (resolve(key, false) == path) keys.push_back(key);
        for (auto const& key : keys) cache->removeObjectForKey(key);
    }
    static void refreshCommitted(CCTexture2D* texture, std::vector<atr::AtlasCommitReport> const& reports) {
        std::vector<CCSpriteFrame*> frames;
        std::vector<std::string> names;
        for (auto const& report : reports) {
            for (auto const& change : report.frames) {
                if (change.oldFrame) frames.push_back(change.oldFrame);
                if (change.newFrame) frames.push_back(change.newFrame);
                names.push_back(change.name);
            }
            for (auto const& change : report.aliases) names.push_back(change.name);
        }
        if (!frames.empty() || !names.empty())
            atr::sprite_refresh::applyAtlasChanges(texture, frames, names);
    }
    bool retireAtlas(Path const& path) {
        auto found = m_atlases.find(path);
        if (found == m_atlases.end()) {
            invalidateContent(path);
            m_probed.insert(path);
            return true;
        }

        // A plist can legitimately change from an atlas into a particle or
        // animation description. Remove only this record's owned names, and
        // keep the old frame references alive through applyAtlas so retained
        // sprites and animations are blanked before the ownership is erased.
        atr::PreparedAtlas empty;
        empty.plistPath = path;
        atr::AtlasOwnership current;
        atr::AtlasCommitReport report;
        auto committed = atr::commitAtlas(empty, found->second.ownership, current, report);
        if (!committed.succeeded()) {
            warn(path, committed.message);
            return false;
        }

        refreshCommitted(nullptr, {std::move(report)});
        invalidateContent(path);
        m_atlases.erase(found);
        m_unconfirmedAtlases.erase(path);
        atr::forgetNativeAtlas(path);
        m_probed.insert(path);
        return true;
    }
    bool validateGroup(Path const& trigger,
        std::vector<std::pair<Path, atr::PreparedAtlas>> const& atlases) {
        std::set<std::string> names;
        for (auto const& [plist, prepared] : atlases) {
            for (auto const& [name, frame] : prepared.frames)
                if (!names.insert(name).second) {
                    warn(trigger, "multiple plists declare the same frame or alias: " + name);
                    return false;
                }
            for (auto const& [name, target] : prepared.aliases)
                if (!names.insert(name).second) {
                    warn(trigger, "multiple plists declare the same frame or alias: " + name);
                    return false;
                }
        }
        return true;
    }
    void cancelInventory() {
        m_inventoryWorker.clear();
        ++m_inventoryGeneration;
        m_inventoryBusy = false;
        m_waitingVersions = false;
        m_inventoryCandidates.clear();
        m_refreshAtlases.clear();
        m_ownershipRefresh.reset();
        m_waitingAtlas.reset();
        m_registration.reset();
        m_inventoryResult.reset();
        m_inventoryVersions.clear();
        m_inventoryChanges.clear();
        atr::diagnostics::counters().inventoryBusy = false;
    }
    void discover() {
        ++atr::diagnostics::counters().discoveries;
        m_inventoryBusy = true;
        atr::diagnostics::counters().inventoryBusy = true;
        ++m_inventoryGeneration;
        m_inventoryVersions.clear();
        m_inventoryChanges.clear();
        // The native caches are only touched on the game thread. Snapshot
        // their keys here; disk reads and atlas XML parsing belong to the
        // worker, and frame ownership is registered with a per-tick budget.
        std::map<Path, std::vector<Entry>> entries;
        auto cache = CCTextureCache::sharedTextureCache();
        m_texturePaths.clear();
        for (auto [key, texture] : CCDictionaryExt<std::string, CCTexture2D*>(cache->m_pTextures)) {
            auto path = resolve(key);
            if (inside(path, m_root) && isImage(path)) {
                entries[path].push_back({key, texture});
                m_texturePaths.try_emplace(texture, path);
            }
        }
        m_entries = std::move(entries);
        std::map<Path, Path> candidates;
        auto frameCache = CCSpriteFrameCache::sharedSpriteFrameCache();
        if (frameCache->m_pLoadedFileNames)
            for (auto const& name : *frameCache->m_pLoadedFileNames) {
                auto path = resolve(std::string(name), false);
                if (inside(path, m_root) && (!m_probed.contains(path) || atr::findNativeAtlas(path)))
                    candidates.try_emplace(path);
            }
        std::vector<Path> versions;
        for (auto const& [path, values] : m_entries) {
            if (m_reconcile || !m_appliedVersions.contains(path)) versions.push_back(path);
            if (!m_appliedVersions.contains(path)) m_unconfirmedImages.insert(path);
            auto plist = path;
            plist.replace_extension(L".plist");
            if (!m_probed.contains(plist) || atr::findNativeAtlas(plist)) candidates[plist] = path;
        }
        for (auto& [plist, record] : m_atlases) {
            auto native = atr::findNativeAtlas(plist);
            if (native && native->revision != record.nativeRevision) candidates.try_emplace(plist, record.source);
            else {
                candidates.erase(plist);
                m_refreshAtlases.push_back(plist);
            }
            if (m_reconcile) versions.push_back(plist);
        }
        for (auto const& [path, hint] : candidates) {
            m_inventoryCandidates.push_back({path, hint});
            versions.push_back(path);
        }
        m_waitingVersions = !versions.empty();
        if (m_waitingVersions && !m_inventoryWorker.requestVersions(std::move(versions), m_inventoryGeneration)) {
            cancelInventory();
            s_inventoryDirty = true;
        }
        m_textureCount = cache->m_pTextures->count();
        m_atlasCount = frameCache->m_pLoadedFileNames ? frameCache->m_pLoadedFileNames->size() : 0;
    }

    void beginRegistration(AtlasCandidate candidate,
        std::shared_ptr<atr::InventoryDocument const> document, CCTexture2D* texture = nullptr,
        std::uint64_t nativeRevision = 0) {
        if (!document || !document->succeeded()) return;
        Registration registration;
        registration.candidate = std::move(candidate);
        registration.document = std::move(document);
        registration.record.declaredSource = registration.document->textureFileName;
        registration.record.ownership.plistPath = registration.candidate.path;
        registration.record.version = registration.document->version;
        registration.record.nativeRevision = nativeRevision;
        if (texture && !pathForTexture(texture).empty()) {
            registration.texture = texture;
            registration.record.source = pathForTexture(texture);
        } else registration.selecting = true;
        m_registration.emplace(std::move(registration));
    }

    void pumpInventory() {
        if (!m_inventoryBusy) return;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
        unsigned operations = 0;
        auto frameCache = CCSpriteFrameCache::sharedSpriteFrameCache();
        while (++operations <= 256 && std::chrono::steady_clock::now() < deadline) {
            if (m_waitingVersions || m_waitingAtlas) {
                if (!m_inventoryResult) {
                    m_inventoryResult = m_inventoryWorker.takeReady();
                    m_versionPosition = 0;
                }
                if (!m_inventoryResult) return;
                if (m_inventoryResult->generation != m_inventoryGeneration) {
                    m_inventoryResult.reset();
                    continue;
                }
                if (m_waitingVersions) {
                    if (m_versionPosition < m_inventoryResult->versions.size()) {
                        auto const& [path, version] = m_inventoryResult->versions[m_versionPosition++];
                        m_inventoryVersions[path] = version;
                        if (isImage(path)) {
                            if (!m_appliedVersions.contains(path))
                                m_appliedVersions[path] = m_reconcile || m_inventoryChanges.contains(path)
                                    ? atr::FileVersion{} : version;
                            if (m_reconcile && m_appliedVersions[path] != version) queue(path, false);
                        } else if (auto record = m_atlases.find(path); record != m_atlases.end()
                            && m_reconcile && record->second.version != version) queue(path, false);
                        continue;
                    }
                    m_waitingVersions = false;
                } else {
                    auto candidate = std::move(*m_waitingAtlas);
                    m_waitingAtlas.reset();
                    if (m_inventoryResult->document.succeeded())
                        beginRegistration(std::move(candidate), std::make_shared<atr::InventoryDocument>(
                            std::move(m_inventoryResult->document)));
                    else if (m_inventoryResult->document.status == atr::InventoryStatus::NotAtlas
                        || m_inventoryResult->document.status == atr::InventoryStatus::Unsupported)
                        m_probed.insert(candidate.path);
                    else if (m_inventoryResult->document.status == atr::InventoryStatus::Retry)
                        retryInventory(candidate.path);
                }
                m_inventoryResult.reset();
                continue;
            }
            if (m_registration) {
                auto& registration = *m_registration;
                auto const& document = *registration.document;
                if (registration.selecting) {
                    if (registration.position < document.frames.size()) {
                        auto const& name = document.frames[registration.position++];
                        auto frame = static_cast<CCSpriteFrame*>(frameCache->m_pSpriteFrames->objectForKey(name));
                        if (frame && frame->getTexture() && !pathForTexture(frame->getTexture()).empty()) {
                            if (registration.texture && registration.texture.data() != frame->getTexture())
                                registration.mixedTextures = true;
                            else registration.texture = frame->getTexture();
                        }
                        continue;
                    }
                    if (registration.mixedTextures) {
                        retryInventory(registration.candidate.path);
                        m_registration.reset();
                        continue;
                    }
                    if (!registration.texture) {
                        auto source = normalized(atr::resolveAtlasTexturePath(
                            registration.candidate.path, document.textureFileName));
                        auto texture = textureFor(source);
                        if (!texture && hintMatchesDeclared(registration.candidate.hint, document.textureFileName))
                            texture = textureFor(registration.candidate.hint);
                        registration.texture = texture;
                    }
                    if (!registration.texture) {
                        retryInventory(registration.candidate.path);
                        m_registration.reset();
                        continue;
                    }
                    registration.record.source = pathForTexture(registration.texture.data());
                    registration.position = 0;
                    registration.selecting = false;
                    continue;
                }
                auto& ownership = registration.record.ownership;
                if (registration.position < document.frames.size()) {
                    auto const& name = document.frames[registration.position++];
                    auto frame = static_cast<CCSpriteFrame*>(frameCache->m_pSpriteFrames->objectForKey(name));
                    if (frame && frame->getTexture() == registration.texture.data()) {
                        ownership.frames.emplace(name, frame);
                        ownership.frameRefs.emplace(name, frame);
                        ++atr::diagnostics::counters().inventoryFramesRegistered;
                    }
                    continue;
                }
                auto aliasIndex = registration.position - document.frames.size();
                if (aliasIndex < document.aliases.size()) {
                    auto const& [name, target] = document.aliases[aliasIndex];
                    ++registration.position;
                    auto value = frameCache->m_pSpriteFramesAliases
                        ? typeinfo_cast<CCString*>(frameCache->m_pSpriteFramesAliases->objectForKey(name)) : nullptr;
                    if (value && std::string_view(value->getCString()) == target) ownership.aliases.emplace(name, target);
                    continue;
                }
                auto const& path = registration.candidate.path;
                auto& record = registration.record;
                auto native = atr::findNativeAtlas(path);
                if (native && native->revision != record.nativeRevision) {
                    // Native loading can replace a snapshot between budgeted
                    // slices. Finish ownership from that newer snapshot first.
                    s_inventoryDirty = true;
                    m_registration.reset();
                    continue;
                }
                if (textureFor(record.source) == registration.texture.data()) {
                    record.needsCommit = ownership.frames.size() != document.frames.size()
                        || ownership.aliases.size() != document.aliases.size();
                    if (m_reconcile || m_inventoryChanges.contains(path)) {
                        record.version = {};
                        record.needsCommit = true;
                    }
                    if (auto current = m_inventoryVersions.find(path); current != m_inventoryVersions.end()
                        && current->second != record.version) queue(path, false);
                    auto revision = record.nativeRevision;
                    // A worker-only baseline can already contain an edit
                    // whose debounced notification has not arrived. Native
                    // snapshots instead retain the version actually loaded.
                    if (!revision) m_unconfirmedAtlases.insert(path);
                    m_atlases.insert_or_assign(path, std::move(record));
                    if (revision) atr::forgetNativeAtlas(path, revision);
                    m_inventoryRetries.erase(path);
                    m_probed.erase(path);
                }
                m_registration.reset();
                continue;
            }
            if (!m_inventoryCandidates.empty()) {
                auto candidate = std::move(m_inventoryCandidates.front());
                m_inventoryCandidates.pop_front();
                if (auto native = atr::findNativeAtlas(candidate.path)) {
                    auto texture = native->texture.lock();
                    beginRegistration(std::move(candidate), native->document, texture.data(), native->revision);
                } else if (auto version = m_inventoryVersions.find(candidate.path);
                    version != m_inventoryVersions.end() && version->second.exists) {
                    if (m_inventoryWorker.request(candidate.path, m_inventoryGeneration))
                        m_waitingAtlas = std::move(candidate);
                    else { cancelInventory(); s_inventoryDirty = true; return; }
                } else m_probed.insert(candidate.path);
                continue;
            }
            if (!m_ownershipRefresh && !m_refreshAtlases.empty()) {
                auto path = std::move(m_refreshAtlases.front());
                m_refreshAtlases.pop_front();
                auto record = m_atlases.find(path);
                if (record != m_atlases.end()) m_ownershipRefresh.emplace(OwnershipRefresh{
                    path, record->second.ownership.frames.begin()});
                continue;
            }
            if (m_ownershipRefresh) {
                auto& refresh = *m_ownershipRefresh;
                auto& record = m_atlases.at(refresh.path);
                if (refresh.cursor == record.ownership.frames.end()) { m_ownershipRefresh.reset(); continue; }
                auto& [name, identity] = *refresh.cursor++;
                auto frame = static_cast<CCSpriteFrame*>(frameCache->m_pSpriteFrames->objectForKey(name));
                if (!refresh.selected && frame && frame->getTexture()) {
                    auto actual = pathForTexture(frame->getTexture());
                    if (!actual.empty()) { record.source = actual; refresh.selected = true; }
                }
                if (frame && frame->getTexture() == textureFor(record.source)) {
                    auto tracked = record.ownership.frameRefs.find(name);
                    if (tracked == record.ownership.frameRefs.end() || tracked->second.lock().data() != frame) {
                        record.ownership.frameRefs.erase(name);
                        record.ownership.frameRefs.emplace(name, frame);
                        record.needsCommit = true;
                    }
                    identity = frame;
                } else record.needsCommit = true;
                continue;
            }
            std::vector<Path> watched;
            for (auto const& [path, values] : m_entries) watched.push_back(path);
            for (auto const& [path, record] : m_atlases) watched.push_back(path);
            m_watcher.setPaths(std::move(watched));
            m_inventoryBusy = false;
            m_reconcile = false;
            m_inventoryChanges.clear();
            atr::diagnostics::counters().inventoryBusy = false;
            ++atr::diagnostics::counters().inventoryPassesCompleted;
            return;
        }
    }
    bool reloadImage(Path const& path) {
        auto entry = m_entries.find(path);
        if (entry == m_entries.end()) return true;
        auto version = atr::fileVersion(path);
        if (!version.exists) { warn(path, "image is missing or busy"); return false; }
        if (m_appliedVersions[path] == version) return true;
        if (m_uploadPath != path || m_uploadVersion != version) {
            m_uploadPath = path; m_uploadVersion = version; m_uploadedTargets.clear();
        }
        std::set<CCTexture2D*> done;
        for (auto const& value : entry->second) {
            auto texture = static_cast<CCTexture2D*>(CCTextureCache::sharedTextureCache()->m_pTextures->objectForKey(value.key));
            if (!texture || texture != value.identity || !done.insert(texture).second) continue;
            Ref<CCTexture2D> retainTexture(texture);
            if (m_uploadedTargets.contains(texture)) continue;
            auto ready = preparedImage(texture, path);
            if (!ready) return false;
            auto const& image = *ready;
            auto geometryChanged = image.width != texture->getPixelsWide()
                || image.height != texture->getPixelsHigh();
            std::vector<std::pair<Path, atr::PreparedAtlas>> atlases;
            std::map<Path, atr::FileVersion> versions;
            for (auto const& [plist, record] : m_atlases) {
                if (record.source != path) continue;
                // Repainting an unchanged-size image needs no frame parsing
                // or sprite quad rebuild. A simultaneous plist edit still
                // participates in the same validated transaction.
                auto plistVersion = atr::fileVersion(plist);
                if (!geometryChanged && !record.needsCommit && plistVersion == record.version) continue;
                versions[plist] = plistVersion;
                atr::PreparedAtlas prepared;
                auto parsed = atr::prepareAtlas(plist, texture, image.width, image.height, prepared);
                if (!parsed.succeeded()) { warn(path, parsed.message); return false; }
                if (prepared.textureFileName != record.declaredSource) {
                    queue(plist);
                    warn(path, "atlas image reference changed; waiting for the plist update");
                    return false;
                }
                auto valid = atr::validateAtlasCommit(prepared, record.ownership);
                if (!valid.succeeded()) { warn(path, valid.message); return false; }
                atlases.emplace_back(plist, std::move(prepared));
            }
            if (!validateGroup(path, atlases)) return false;
            for (auto const& [plist, current] : versions)
                if (atr::fileVersion(plist) != current) { m_preparing = true; return false; }
            if (atr::fileVersion(path) != version) { m_preparing = true; return false; }
            auto oldSize = texture->getContentSize();
            if (geometryChanged) atr::captureBefore(texture);
            auto uploaded = atr::uploadTexture(texture, image);
            if (uploaded.status != atr::ReloadStatus::Updated) { warn(path, uploaded.message); return false; }
            ++atr::diagnostics::counters().imageUploads;
            bool allCommitted = true;
            std::vector<atr::AtlasCommitReport> reports;
            for (auto const& [plist, prepared] : atlases) {
                auto& record = m_atlases.at(plist);
                atr::AtlasOwnership current;
                atr::AtlasCommitReport report;
                auto committed = atr::commitAtlas(prepared, record.ownership, current, report);
                if (committed.succeeded()) {
                    record.ownership = std::move(current);
                    record.version = versions.at(plist);
                    record.needsCommit = false;
                    m_unconfirmedAtlases.erase(plist);
                    atr::forgetNativeAtlas(plist);
                    ++atr::diagnostics::counters().atlasCommits;
                    m_queued.erase(plist);
                    std::erase(m_pending, plist);
                    invalidateContent(plist);
                    reports.push_back(std::move(report));
                }
                else {
                    warn(plist, committed.message);
                    allCommitted = false;
                }
            }
            if (geometryChanged) atr::changeTexture(texture, oldSize, texture->getContentSize());
            refreshCommitted(texture, reports);
            if (!geometryChanged && atlases.empty()) ++atr::diagnostics::counters().pixelOnlyUpdates;
            if (!allCommitted) return false;
            m_uploadedTargets.insert(texture);
        }
        m_appliedVersions[path] = version;
        m_unconfirmedImages.erase(path);
        return true;
    }
    bool reloadPlist(Path const& path) {
        // A watcher event is a fresh opportunity to reclassify a file that
        // was previously remembered as a non-atlas.
        m_probed.erase(path);
        Path source;
        std::string declared;
        auto probe = atr::readAtlasTexturePath(path, source, declared);
        if (probe.status == atr::AtlasStatus::NotAtlas) {
            return retireAtlas(path);
        }
        if (!probe.succeeded()) { warn(path, probe.message); return false; }
        auto found = m_atlases.find(path);
        auto metadataSource = normalized(source);
        CCTexture2D* texture = nullptr;
        if (found != m_atlases.end() && declared == found->second.declaredSource) {
            // A cached frame is the strongest evidence of the active quality
            // variant. Metadata may resolve to the unsuffixed source even
            // while the live frame objects use an -hd/-uhd texture.
            texture = textureFromOwnedFrames(found->second);
            if (texture) {
                auto actualSource = pathForTexture(texture, found->second.source);
                if (!actualSource.empty()) source = actualSource;
            }
        }
        if (!texture) {
            source = metadataSource;
            texture = textureFor(source);
        }
        source = normalized(source);
        if (!inside(source, m_root)) { warn(path, "atlas image must be inside Resources"); return false; }
        if (!texture) {
            if (found == m_atlases.end()) return true;
            auto oldTexture = textureFromOwnedFrames(found->second);
            if (!oldTexture) oldTexture = textureFor(found->second.source);
            if (!oldTexture) return true;
            texture = CCTextureCache::sharedTextureCache()->addImage(utils::string::pathToString(source).c_str(), true);
            if (!texture) { warn(path, "replacement atlas image is not ready"); return false; }
        }
        Ref<CCTexture2D> retainTexture(texture);
        auto imageVersion = atr::fileVersion(source);
        if (!imageVersion.exists) { warn(path, "atlas image is missing or busy"); return false; }
        auto needsImage = !m_appliedVersions.contains(source) || m_appliedVersions.at(source) != imageVersion;
        auto plistVersion = atr::fileVersion(path);
        if (!needsImage && found != m_atlases.end() && !found->second.needsCommit
            && found->second.version == plistVersion) return true;
        atr::PreparedTexture const* image = nullptr;
        if (needsImage) {
            image = preparedImage(texture, source);
            if (!image) return false;
        }
        auto width = image ? image->width : texture->getPixelsWide();
        auto height = image ? image->height : texture->getPixelsHigh();
        auto geometryChanged = width != texture->getPixelsWide() || height != texture->getPixelsHigh();
        // The PNG can be shared by more than one plist. Validate all of them
        // against its new dimensions before uploading, regardless of which
        // file notification arrived first.
        std::vector<std::pair<Path, atr::PreparedAtlas>> atlases;
        std::set<Path> related{path};
        if (needsImage)
            for (auto const& [plist, record] : m_atlases)
                if (record.source == source) related.insert(plist);
        std::map<Path, atr::FileVersion> versions;
        for (auto const& plist : related) {
            versions[plist] = atr::fileVersion(plist);
            atr::PreparedAtlas prepared;
            auto parsed = atr::prepareAtlas(plist, texture, width, height, prepared);
            if (!parsed.succeeded()) { warn(path, parsed.message); return false; }
            auto other = m_atlases.find(plist);
            auto expected = plist == path ? declared : other->second.declaredSource;
            if (prepared.textureFileName != expected) {
                if (plist != path) queue(plist);
                warn(path, "atlas image reference changed while preparing the update");
                return false;
            }
            atr::AtlasOwnership empty;
            auto const& previous = other != m_atlases.end() ? other->second.ownership : empty;
            auto valid = atr::validateAtlasCommit(prepared, previous);
            if (!valid.succeeded()) { warn(path, valid.message); return false; }
            atlases.emplace_back(plist, std::move(prepared));
        }
        if (!validateGroup(path, atlases)) return false;
        for (auto const& [plist, version] : versions)
            if (atr::fileVersion(plist) != version) { m_preparing = true; return false; }
        if (atr::fileVersion(source) != imageVersion) { m_preparing = true; return false; }
        auto oldSize = texture->getContentSize();
        if (geometryChanged) atr::captureBefore(texture);
        if (image) {
            auto uploaded = atr::uploadTexture(texture, *image);
            if (uploaded.status != atr::ReloadStatus::Updated) { warn(path, uploaded.message); return false; }
            ++atr::diagnostics::counters().imageUploads;
            m_appliedVersions[source] = imageVersion;
            m_unconfirmedImages.erase(source);
            m_queued.erase(source); std::erase(m_pending, source);
        }
        bool allCommitted = true;
        std::vector<atr::AtlasCommitReport> reports;
        for (auto const& [plist, prepared] : atlases) {
            auto foundRecord = m_atlases.find(plist);
            atr::AtlasOwnership current;
            atr::AtlasCommitReport report;
            atr::AtlasOwnership empty;
            auto const& previous = foundRecord != m_atlases.end()
                ? foundRecord->second.ownership : empty;
            auto committed = atr::commitAtlas(prepared, previous, current, report);
            if (!committed.succeeded()) {
                warn(plist, committed.message);
                allCommitted = false;
                continue;
            }

            if (foundRecord != m_atlases.end()) {
                foundRecord->second.source = source;
                foundRecord->second.declaredSource = prepared.textureFileName;
                foundRecord->second.ownership = std::move(current);
                foundRecord->second.version = versions.at(plist);
                foundRecord->second.needsCommit = false;
            } else {
                // Do not publish a new ownership record until its cache
                // transaction has completed. A failed commit must remain
                // retryable instead of leaving an empty record that claims
                // names it never installed.
                Atlas record;
                record.source = source;
                record.declaredSource = prepared.textureFileName;
                record.ownership = std::move(current);
                record.version = versions.at(plist);
                m_atlases.emplace(plist, std::move(record));
            }
            ++atr::diagnostics::counters().atlasCommits;
            atr::forgetNativeAtlas(plist);
            m_unconfirmedAtlases.erase(plist);
            reports.push_back(std::move(report));
            m_queued.erase(plist); std::erase(m_pending, plist);
            m_probed.erase(plist);
            invalidateContent(plist);
        }
        if (geometryChanged) atr::changeTexture(texture, oldSize, texture->getContentSize());
        // A PLIST edit affects this sheet. Reapplying unrelated UI/game
        // sprites can enter owners whose scenes or batches were torn down.
        refreshCommitted(texture, reports);
        if (!needsImage) ++atr::diagnostics::counters().metadataOnlyUpdates;
        return allCommitted;
    }
    void tick(float dt) {
#ifdef ATR_RUNTIME_TESTS
        atr::diagnostics::TickTimer timer;
#endif
        try {
            // Graphics settings rebuild native caches over several frames.
            // Never discover or reload against that partial cache state.
            // Leave directory events queued so edits made during loading are
            // applied against the completed caches once the menu returns.
            if (s_reloading) return;
            auto changed = m_directory.takeChanged();
            m_settingsElapsed += dt;
            auto enabled = m_enabled;
            if (m_settingsElapsed >= .25f) {
                m_settingsElapsed = 0;
                enabled = Mod::get()->getSettingValue<bool>("enabled");
                m_defer = Mod::get()->getSettingValue<bool>("defer-while-playing");
            }
            // Incremental sprite maintenance has a fixed entry budget. It is
            // needed even when watching is disabled to release dead records.
            atr::refreshSprites();
            if (!enabled) {
                if (m_enabled) {
                    cancelInventory();
                    m_watcher.setPaths({});
                    m_pending.clear(); m_queued.clear(); m_warned.clear(); m_retry.clear();
                    m_worker.clear(); m_requested.reset(); m_ready.reset();
                    ++m_generation;
                }
                m_enabled = false;
                return;
            }
            if (!m_enabled) { s_inventoryDirty = true; m_reconcile = true; }
            m_enabled = true;
            auto inventoryNow = std::chrono::steady_clock::now();
            for (auto& [path, retry] : m_inventoryRetries) {
                if (retry.second != decltype(inventoryNow){} && retry.second <= inventoryNow) {
                    retry.second = {};
                    s_inventoryDirty = true;
                }
            }
            auto textureCache = CCTextureCache::sharedTextureCache();
            auto frameCache = CCSpriteFrameCache::sharedSpriteFrameCache();
            auto textureCount = textureCache->m_pTextures->count();
            auto atlasCount = frameCache->m_pLoadedFileNames ? frameCache->m_pLoadedFileNames->size() : 0;
            if (!m_inventoryBusy && (s_inventoryDirty.exchange(false)
                || textureCount != m_textureCount || atlasCount != m_atlasCount))
                discover();
            for (auto const& path : changed) {
                if (path.empty()) {
                    // Reconcile subscriptions after directory moves or a
                    // notification overflow. Loaded-file polling compares
                    // each file's identity/change time and queues only real
                    // changes; uploading every unchanged sheet here causes
                    // seconds of stalls merely from creating a subfolder.
                    m_probed.clear();
                    CCFileUtils::sharedFileUtils()->purgeCachedEntries();
                    s_inventoryDirty = true;
                } else queue(path);
            }
            for (auto const& path : m_watcher.takeChanged()) queue(path);
            pumpInventory();
            atr::diagnostics::counters().inventoryBusy = m_inventoryBusy;
            // Keep changes queued until ownership is complete. If native
            // caches changed during a pass, reconcile them before any commit.
            if (m_inventoryBusy || s_inventoryDirty.load(std::memory_order_relaxed)) return;
            auto now = std::chrono::steady_clock::now();
            for (auto& [file, retry] : m_retry)
                if (retry.first <= 12 && retry.second != decltype(now){} && retry.second <= now) {
                    queue(file, false); retry.second = {};
                }
            if (auto ready = m_worker.takeReady()) {
                if (m_requested && ready->generation == m_requested->generation)
                    m_ready = std::move(*ready);
            }
            if (m_defer) {
                auto play = PlayLayer::get();
                if (play && !play->m_isPaused) return;
            }
            // The worker owns the pending image. Do not reread its plist or
            // file metadata every render frame while waiting for completion.
            if (m_requested && !m_ready) return;
            if (m_pending.empty()) return;
            auto path = std::move(m_pending.front());
            m_pending.pop_front(); m_queued.erase(path);
            m_preparing = false;
            bool success = isImage(path) ? reloadImage(path) : reloadPlist(path);
            if (m_preparing) {
                if (m_queued.insert(path).second) m_pending.push_front(path);
                return;
            }
            if (success) {
                m_warned.erase(path); m_retry.erase(path);
                log::debug("Reloaded {}", utils::string::pathToString(path));
            }
            // Release potentially large decoded buffers as soon as the
            // transaction finishes; later versions are prepared independently.
            m_ready.reset(); m_requested.reset();
        } catch (std::exception const& error) {
            log::error("Live resource reload: {}", error.what());
        }
    }
};
class $modify(AutoTextureMenu, MenuLayer) {
    bool init() {
        // Native resources are ready by the time the new menu is constructed.
        // Resume first so its newly created sprites are tracked normally.
        LiveReload::endNativeReload();
        if (!MenuLayer::init()) return false;
        LiveReload::start();
        return true;
    }
};
class $modify(AutoTextureNativeReload, GameManager) {
    void reloadAll(bool switchingModes, bool toFullscreen, bool borderless, bool fix, bool unused) {
        LiveReload::beginNativeReload();
        GameManager::reloadAll(switchingModes, toFullscreen, borderless, fix, unused);
    }
};
// Cache changes schedule discovery; atlas hooks reuse the native parser's
// membership data instead of parsing every sheet again at the first menu.
class $modify(AutoTextureCacheInventory, CCTextureCache) {
    CCTexture2D* addImage(char const* path, bool flag) {
        auto before = m_pTextures ? m_pTextures->count() : 0;
        auto result = CCTextureCache::addImage(path, flag);
        if (m_pTextures && m_pTextures->count() != before) LiveReload::inventoryChanged();
        return result;
    }
    void removeAllTextures() {
        CCTextureCache::removeAllTextures();
        LiveReload::inventoryChanged();
    }
    void removeTextureForKey(char const* key) {
        CCTextureCache::removeTextureForKey(key);
        LiveReload::inventoryChanged();
    }
};
class $modify(AutoTextureAtlasInventory, CCSpriteFrameCache) {
    void addSpriteFramesWithDictionary(CCDictionary* dictionary, CCTexture2D* texture) {
        atr::callNativeAtlasDictionary(this, dictionary, texture);
        (void)atr::captureNativeAtlas(dictionary, texture);
        LiveReload::inventoryChanged();
    }
};
// Geode 5.7 stores a modify class's hooks by method name, without the
// signature. Separate classes keep the three overloads from replacing each
// other during registration.
class $modify(AutoTextureAtlasWithTextureInventory, CCSpriteFrameCache) {
    void addSpriteFramesWithFile(char const* path, CCTexture2D* texture) {
        atr::NativeAtlasLoadScope scope(path);
        auto before = m_pSpriteFrames->count();
        CCSpriteFrameCache::addSpriteFramesWithFile(path, texture);
        if (m_pSpriteFrames->count() != before) LiveReload::inventoryChanged();
    }
};
class $modify(AutoTextureAtlasFileInventory, CCSpriteFrameCache) {
    void addSpriteFramesWithFile(char const* path) {
        atr::NativeAtlasLoadScope scope(path);
        auto before = m_pSpriteFrames->count();
        CCSpriteFrameCache::addSpriteFramesWithFile(path);
        if (m_pSpriteFrames->count() != before) LiveReload::inventoryChanged();
    }
};
class $modify(AutoTextureAtlasWithImageInventory, CCSpriteFrameCache) {
    void addSpriteFramesWithFile(char const* path, char const* texture) {
        atr::NativeAtlasLoadScope scope(path);
        auto before = m_pSpriteFrames->count();
        CCSpriteFrameCache::addSpriteFramesWithFile(path, texture);
        if (m_pSpriteFrames->count() != before) LiveReload::inventoryChanged();
    }
};
}
