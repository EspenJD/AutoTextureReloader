#pragma once

#include "AtlasInventory.hpp"

#include <Geode/Geode.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>

namespace atr {

/**
 * A metadata-only view of one atlas that the native frame-cache loader has
 * just installed. The document is immutable after publication; the texture
 * remains a weak reference because the native cache owns its lifetime.
 */
struct NativeAtlasSnapshot {
    std::shared_ptr<const InventoryDocument> document;
    geode::WeakRef<cocos2d::CCTexture2D> texture;
    std::uint64_t revision = 0;
};

/**
 * Associates nested native file loads with the plist path that caused them.
 * The file-cache hooks create one scope around each addSpriteFramesWithFile
 * overload. The dictionary hook then uses the innermost active scope when it
 * captures the already-parsed native dictionary.
 */
class NativeAtlasLoadScope final {
public:
    explicit NativeAtlasLoadScope(char const* plistPath) noexcept;
    ~NativeAtlasLoadScope() noexcept;

    NativeAtlasLoadScope(NativeAtlasLoadScope const&) = delete;
    NativeAtlasLoadScope& operator=(NativeAtlasLoadScope const&) = delete;

    [[nodiscard]] bool valid() const noexcept { return m_valid; }
    [[nodiscard]] std::filesystem::path const& path() const noexcept { return m_path; }
    [[nodiscard]] FileVersion const& version() const noexcept { return m_version; }

private:
    friend bool captureNativeAtlas(
        cocos2d::CCDictionary* dictionary, cocos2d::CCTexture2D* texture) noexcept;

    static NativeAtlasLoadScope const* active() noexcept;

    NativeAtlasLoadScope const* m_previous = nullptr;
    std::filesystem::path m_path;
    FileVersion m_version{};
    bool m_valid = false;
};

/**
 * Capture the frame membership supplied to the native dictionary loader.
 * This must run after the original addSpriteFramesWithDictionary call so the
 * cache has completed its normal object/alias installation. Only plain
 * metadata is copied; no temporary CCSpriteFrame objects are created.
 */
[[nodiscard]] bool captureNativeAtlas(
    cocos2d::CCDictionary* dictionary, cocos2d::CCTexture2D* texture) noexcept;

/** Find the most recent native snapshot for a normalized plist path. */
[[nodiscard]] std::shared_ptr<const NativeAtlasSnapshot> findNativeAtlas(
    std::filesystem::path const& normalizedPath);

/**
 * Forget a snapshot after its membership has been enrolled or committed.
 * With a nonzero expected revision, an intervening native load is preserved.
 */
void forgetNativeAtlas(
    std::filesystem::path const& normalizedPath,
    std::uint64_t expectedRevision = 0);

/** Drop native snapshots at a native cache/reload boundary. */
void clearNativeAtlasCatalog();

/**
 * Forward the private native dictionary loader through Geode's sanctioned
 * ModifyDerive friendship. The CCSpriteFrameCache modify hook uses this
 * helper instead of trying to name the private member directly.
 */
void callNativeAtlasDictionary(
    cocos2d::CCSpriteFrameCache* cache,
    cocos2d::CCDictionary* dictionary,
    cocos2d::CCTexture2D* texture);

} // namespace atr
