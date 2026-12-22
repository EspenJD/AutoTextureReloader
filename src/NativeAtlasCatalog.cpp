#include "NativeAtlasCatalog.hpp"

#ifdef ATR_RUNTIME_TESTS
#include "ReloadDiagnostics.hpp"
#endif

#include <Geode/modify/CCSpriteFrameCache.hpp>
#include <Geode/utils/string.hpp>

#include <Windows.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cwctype>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <utility>

namespace {

using Path = std::filesystem::path;
using cocos2d::CCArray;
using cocos2d::CCDictionary;
using cocos2d::CCInteger;
using cocos2d::CCObject;
using cocos2d::CCString;
using cocos2d::CCTexture2D;

} // namespace

namespace atr {
struct NativeAtlasAccess {};
}

namespace geode::modifier {

// CCSpriteFrameCache marks ModifyDerive as a friend with GEODE_FRIEND_MODIFY.
// A tiny explicit specialization gives this translation unit a legal call
// path for the private dictionary overload without inventing an address or
// duplicating the native parser.
template<>
class ModifyDerive<atr::NativeAtlasAccess, cocos2d::CCSpriteFrameCache> {
public:
    static void call(
        cocos2d::CCSpriteFrameCache* cache,
        cocos2d::CCDictionary* dictionary,
        cocos2d::CCTexture2D* texture
    ) {
        cache->addSpriteFramesWithDictionary(dictionary, texture);
    }
};

} // namespace geode::modifier

namespace {

thread_local atr::NativeAtlasLoadScope const* g_activeScope = nullptr;

Path normalized(Path path) {
    auto text = path.lexically_normal().native();
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t character) {
        return std::towlower(character);
    });
    return Path(std::move(text));
}

Path resourcesRoot() {
    static auto root = normalized(std::filesystem::absolute(geode::dirs::getResourcesDir()));
    return root;
}

bool inside(Path const& path, Path const& root) {
    auto pathPart = path.begin();
    for (auto rootPart = root.begin(); rootPart != root.end(); ++rootPart, ++pathPart) {
        if (pathPart == path.end() || *pathPart != *rootPart) return false;
    }
    return pathPart != path.end();
}

Path resolvePlistPath(char const* plistPath) {
    if (!plistPath || !*plistPath) return {};

    Path path(geode::utils::string::utf8ToWide(plistPath));
    if (!path.is_absolute()) {
        if (auto* fileUtils = cocos2d::CCFileUtils::sharedFileUtils()) {
            // false is intentional: Cocos' active -hd/-uhd selection must be
            // reflected in the ownership key used by the catalog.
            auto resolved = fileUtils->fullPathForFilename(plistPath, false);
            if (!resolved.empty()) {
                path = Path(geode::utils::string::utf8ToWide(resolved));
            }
        }
        if (!path.is_absolute()) path = geode::dirs::getGameDir() / path;
    }
    return normalized(path);
}

bool readString(CCObject* object, std::string& value) {
    auto* string = dynamic_cast<CCString*>(object);
    if (!string) return false;
    value = string->getCString();
    return true;
}

bool readInteger(CCObject* object, int& value) {
    auto* integer = dynamic_cast<CCInteger*>(object);
    if (integer) {
        value = integer->getValue();
        return true;
    }

    double number = 0;
    if (auto* string = dynamic_cast<CCString*>(object)) {
        auto text = std::string(string->getCString());
        if (text.empty()) return false;
        char* end = nullptr;
        errno = 0;
        number = std::strtod(text.c_str(), &end);
        if (errno == ERANGE || end == text.c_str()) return false;
        while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') ++end;
        if (*end != '\0' || !std::isfinite(number)) return false;
    } else if (auto* real = dynamic_cast<cocos2d::CCFloat*>(object)) {
        number = real->getValue();
    } else if (auto* real = dynamic_cast<cocos2d::CCDouble*>(object)) {
        number = real->getValue();
    } else {
        return false;
    }
    if (number < std::numeric_limits<int>::min()
        || number > std::numeric_limits<int>::max()
        || std::floor(number) != number) return false;
    value = static_cast<int>(number);
    return true;
}

void readMetadata(CCDictionary* dictionary, atr::InventoryDocument& document) {
    auto* metadata = dynamic_cast<CCDictionary*>(dictionary->objectForKey("metadata"));
    if (!metadata) return;

    if (auto* texture = metadata->objectForKey("textureFileName")) {
        if (readString(texture, document.textureFileName) && !document.textureFileName.empty()) {
            // textureFileName takes precedence over the legacy fallback.
        }
    }
    if (document.textureFileName.empty()) {
        if (auto* realTexture = metadata->objectForKey("realTextureFileName")) {
            readString(realTexture, document.textureFileName);
        }
    }
    if (auto* format = metadata->objectForKey("format")) {
        int value = document.format;
        if (readInteger(format, value)) document.format = value;
    }
}

void readAliases(
    CCDictionary* frame,
    std::string const& canonical,
    std::vector<std::pair<std::string, std::string>>& aliases
) {
    auto* array = dynamic_cast<CCArray*>(frame->objectForKey("aliases"));
    if (!array) return;

    for (unsigned int index = 0; index < array->count(); ++index) {
        std::string alias;
        if (readString(array->objectAtIndex(index), alias) && !alias.empty()) {
            aliases.emplace_back(std::move(alias), canonical);
        }
    }
}

std::shared_ptr<const atr::NativeAtlasSnapshot>& snapshotSlot(
    std::map<Path, std::shared_ptr<const atr::NativeAtlasSnapshot>>& catalog,
    Path const& path
) {
    return catalog[path];
}

std::map<Path, std::shared_ptr<const atr::NativeAtlasSnapshot>>& catalog() {
    // Intentionally process-lifetime storage: a function-local static map
    // would destroy its WeakRefs after Geode's weak pool has begun tearing
    // down. Snapshots are cleared at native reload boundaries on the game
    // thread, while the final map allocation is deliberately leaked.
    static auto* value = new std::map<Path,
        std::shared_ptr<const atr::NativeAtlasSnapshot>>();
    return *value;
}

std::uint64_t& nextRevision() {
    static std::uint64_t value = 1;
    return value;
}

} // namespace

namespace atr {

NativeAtlasLoadScope::NativeAtlasLoadScope(char const* plistPath) noexcept
  : m_previous(g_activeScope) {
#ifdef ATR_RUNTIME_TESTS
    atr::diagnostics::NativeTimingScope timing{
        atr::diagnostics::NativeTimingKind::Scope};
#endif
    g_activeScope = this;
    try {
        m_path = resolvePlistPath(plistPath);
        if (m_path.empty() || !inside(m_path, resourcesRoot())) return;

        // Capture the identity before native parsing. The metadata call is
        // one handle query per actual file-hook invocation; no disk bytes are
        // read. A no-op native load which never reaches the dictionary hook
        // therefore pays only this small identity check and publishes no
        // snapshot.
        m_version = fileVersion(m_path);
        m_valid = true;
    } catch (...) {
        // Native cache hooks must never let catalog bookkeeping turn a normal
        // resource load into an exception crossing the game binary boundary.
        m_path.clear();
        m_version = {};
        m_valid = false;
    }
}

NativeAtlasLoadScope::~NativeAtlasLoadScope() noexcept {
    g_activeScope = m_previous;
}

NativeAtlasLoadScope const* NativeAtlasLoadScope::active() noexcept {
    return g_activeScope;
}

bool captureNativeAtlas(CCDictionary* dictionary, CCTexture2D* texture) noexcept {
#ifdef ATR_RUNTIME_TESTS
    atr::diagnostics::NativeTimingScope timing{
        atr::diagnostics::NativeTimingKind::Capture};
#endif
    try {
        auto* scope = NativeAtlasLoadScope::active();
        if (!scope || !scope->valid() || !dictionary) return false;

        auto* frames = dynamic_cast<CCDictionary*>(dictionary->objectForKey("frames"));
        if (!frames) return false;

        auto document = std::make_shared<InventoryDocument>();
        document->version = scope->version();
        document->status = InventoryStatus::Ready;
        readMetadata(dictionary, *document);

        // Keep the same fallback as the worker inventory reader for atlases
        // that omit both metadata texture names. This is metadata only;
        // resolution to the active texture remains the caller's
        // responsibility.
        if (document->textureFileName.empty()) {
            auto fallback = scope->path().filename();
            fallback.replace_extension(L".png");
            document->textureFileName = geode::utils::string::pathToString(fallback);
        }

        document->frames.reserve(frames->count());
        for (auto [name, object] : geode::cocos::CCDictionaryExt<
                std::string, CCObject*, false>(frames)) {
            if (name.empty()) continue;
            document->frames.emplace_back(name);
            auto* frame = dynamic_cast<CCDictionary*>(object);
            if (frame) readAliases(frame, name, document->aliases);
        }

        auto snapshot = std::make_shared<NativeAtlasSnapshot>();
        snapshot->document = std::move(document);
        snapshot->texture = geode::WeakRef<CCTexture2D>(texture);
        snapshot->revision = nextRevision()++;
        snapshotSlot(catalog(), scope->path()) = std::move(snapshot);
        return true;
    } catch (...) {
        return false;
    }
}

std::shared_ptr<const NativeAtlasSnapshot> findNativeAtlas(Path const& normalizedPath) {
    auto key = normalized(normalizedPath);
    auto found = catalog().find(key);
    return found == catalog().end() ? nullptr : found->second;
}

void forgetNativeAtlas(Path const& normalizedPath, std::uint64_t expectedRevision) {
    auto key = normalized(normalizedPath);
    auto found = catalog().find(key);
    if (found == catalog().end()) return;
    if (expectedRevision != 0 && found->second
        && found->second->revision != expectedRevision) return;
    catalog().erase(found);
}

void clearNativeAtlasCatalog() {
    catalog().clear();
    // Keep revisions monotonic across a clear so a consumer which cached the
    // previous value cannot mistake a newly captured atlas for the old one.
    ++nextRevision();
}

void callNativeAtlasDictionary(
    cocos2d::CCSpriteFrameCache* cache,
    cocos2d::CCDictionary* dictionary,
    cocos2d::CCTexture2D* texture
) {
    geode::modifier::ModifyDerive<atr::NativeAtlasAccess,
        cocos2d::CCSpriteFrameCache>::call(cache, dictionary, texture);
}

} // namespace atr
