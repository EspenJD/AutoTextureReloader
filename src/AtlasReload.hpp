#pragma once

#include <Geode/Geode.hpp>

#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace atr {

/**
 * The result of reading or applying an atlas plist.
 *
 * `NotAtlas` is deliberately separate from `Unsupported`: a valid plist such
 * as a particle or animation description can be handed to the game's normal
 * resource path, while a plist that claims to be an atlas but is malformed
 * must stay untouched until it becomes valid again.
 */
enum class AtlasStatus {
    Prepared,
    Updated,
    NotAtlas,
    Retry,
    Unsupported,
};

struct AtlasResult {
    AtlasStatus status = AtlasStatus::Unsupported;
    std::string message;

    bool succeeded() const {
        return status == AtlasStatus::Prepared || status == AtlasStatus::Updated;
    }
};

/** A frame and alias set that has been parsed, validated, and is ready to commit. */
struct PreparedAtlas {
    std::filesystem::path plistPath;
    std::filesystem::path texturePath;
    std::string textureFileName;
    int format = 0;
    int textureWidth = 0;
    int textureHeight = 0;

    // The frames are retained only by the prepared transaction. The cache and
    // animation objects own their own references after commit.
    std::map<std::string, geode::Ref<cocos2d::CCSpriteFrame>, std::less<>> frames;
    // alias -> canonical frame name, matching CCSpriteFrameCache's alias map.
    std::map<std::string, std::string, std::less<>> aliases;
};

/**
 * Names and identities owned by one loaded plist.
 *
 * `frames` remains the raw identity map used by existing callers, while
 * `frameRefs` is the lifetime-safe identity map used by commit validation and
 * removal. A weak reference lets a cache eviction make an ownership entry
 * naturally unusable without retaining every frame for the lifetime of the
 * atlas record. Callers updating an existing ownership object should replace
 * a weak-reference value by erasing and emplacing a fresh WeakRef; Geode's
 * WeakRef move assignment intentionally does not clean up the destination's
 * previous controller.
 */
struct AtlasOwnership {
    std::filesystem::path plistPath;
    std::map<std::string, cocos2d::CCSpriteFrame*, std::less<>> frames;
    std::map<std::string, geode::WeakRef<cocos2d::CCSpriteFrame>, std::less<>> frameRefs;
    std::map<std::string, std::string, std::less<>> aliases;
};

struct FrameIdentityChange {
    std::string name;
    cocos2d::CCSpriteFrame* oldFrame = nullptr;
    cocos2d::CCSpriteFrame* newFrame = nullptr;
    // Keep removed/replaced frames alive until the caller has refreshed weak
    // sprite references. The raw fields above remain convenient identity
    // tokens for the caller.
    geode::Ref<cocos2d::CCSpriteFrame> oldReference;
    geode::Ref<cocos2d::CCSpriteFrame> newReference;

    FrameIdentityChange() = default;
    FrameIdentityChange(
        std::string frameName,
        cocos2d::CCSpriteFrame* oldValue,
        cocos2d::CCSpriteFrame* newValue
    )
      : name(std::move(frameName)),
        oldFrame(oldValue),
        newFrame(newValue),
        oldReference(oldValue),
        newReference(newValue) {}

    FrameIdentityChange(
        std::string frameName,
        geode::Ref<cocos2d::CCSpriteFrame> oldValue,
        geode::Ref<cocos2d::CCSpriteFrame> newValue
    )
      : name(std::move(frameName)),
        oldFrame(oldValue.data()),
        newFrame(newValue.data()),
        oldReference(std::move(oldValue)),
        newReference(std::move(newValue)) {}
};

struct AliasChange {
    std::string name;
    std::string oldTarget;
    std::string newTarget;
};

struct AtlasCommitReport {
    std::vector<FrameIdentityChange> frames;
    std::vector<AliasChange> aliases;
};

/**
 * Read only the atlas metadata and resolve its texture name using the same
 * relative-file and resolution rules used by Cocos. This is useful when a
 * plist changes its textureFileName and the caller must locate/decode the new
 * image before preparing frame objects.
 */
AtlasResult readAtlasTexturePath(
    std::filesystem::path const& plistPath,
    std::filesystem::path& texturePath,
    std::string& textureFileName
);

// Resolve an already-parsed metadata name on the game thread, without reading
// or parsing the property list again.
std::filesystem::path resolveAtlasTexturePath(
    std::filesystem::path const& plistPath, std::string const& textureFileName);

/**
 * Parse and validate an atlas plist without changing either Cocos cache.
 * The texture is used only to create prepared frame objects and validate the
 * parsed rectangles against its dimensions. XML and binary property lists are
 * handed to the native parser; XML is validated before that parse, while
 * binary input is retried when the runtime parser does not support it.
 */
AtlasResult prepareAtlas(
    std::filesystem::path const& plistPath,
    cocos2d::CCTexture2D* texture,
    PreparedAtlas& out
);

/**
 * Same operation with dimensions supplied by a decoded replacement image.
 * This lets the caller validate the new plist and PNG together before it
 * uploads or changes the live texture. `texture` may still have its old
 * dimensions at this point; it is only the frame's eventual texture object.
 */
AtlasResult prepareAtlas(
    std::filesystem::path const& plistPath,
    cocos2d::CCTexture2D* texture,
    int textureWidth,
    int textureHeight,
    PreparedAtlas& out
);

/**
 * Apply a prepared atlas transaction to the global sprite frame cache.
 * Existing frames owned by `previous` are updated in place, preserving the
 * pointers held by CCSprite/CCAnimation. New names are added. Removed names
 * and aliases are removed only when the cache still points at the old identity,
 * which protects frames installed by another atlas or mod.
 */
AtlasResult commitAtlas(
    PreparedAtlas const& prepared,
    AtlasOwnership const& previous,
    AtlasOwnership& current,
    AtlasCommitReport& report
);

/** Validate cache collisions without changing the frame or alias dictionaries. */
AtlasResult validateAtlasCommit(
    PreparedAtlas const& prepared,
    AtlasOwnership const& previous
);

} // namespace atr
