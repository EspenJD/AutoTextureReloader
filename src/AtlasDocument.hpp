#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace atr {

/** Placement of one sprite in its sheet, in pixels, as Cocos stores it. */
struct FrameGeometry {
    float x = 0, y = 0, width = 0, height = 0;
    float offsetX = 0, offsetY = 0;
    float sourceWidth = 0, sourceHeight = 0;
    bool rotated = false;
    friend bool operator==(FrameGeometry const&, FrameGeometry const&) = default;
};

/**
 * The contents of a sprite-sheet plist (Cocos formats 0-3). Immutable once
 * parsed, so the worker can compare a new version with the applied one while
 * the game thread still uses the latter.
 */
class AtlasDocument {
public:
    struct Frame {
        std::uint32_t nameOffset = 0, nameLength = 0;
        FrameGeometry geometry;
    };
    struct Alias {
        std::uint32_t nameOffset = 0, nameLength = 0;
        std::uint32_t frame = 0;
        friend bool operator==(Alias const&, Alias const&) = default;
    };

    std::vector<Frame> const& frames() const { return m_frames; }
    std::vector<Alias> const& aliases() const { return m_aliases; }
    /** The sheet image named by the metadata, or empty when it names none. */
    std::string const& textureName() const { return m_textureName; }
    /** The smallest image which contains every frame. */
    float requiredWidth() const { return m_requiredWidth; }
    float requiredHeight() const { return m_requiredHeight; }

    std::string_view name(Frame const& frame) const { return text(frame.nameOffset, frame.nameLength); }
    std::string_view name(Alias const& alias) const { return text(alias.nameOffset, alias.nameLength); }
    /** The frame called name, or null. */
    Frame const* find(std::string_view name) const;

private:
    friend class AtlasParser;
    std::string_view text(std::uint32_t offset, std::uint32_t length) const {
        return std::string_view(m_names).substr(offset, length);
    }

    std::string m_names;
    std::vector<Frame> m_frames;
    std::vector<Alias> m_aliases;
    std::string m_textureName;
    // Open-addressing index of frame number + 1; zero marks a free slot.
    std::vector<std::uint32_t> m_index;
    float m_requiredWidth = 0, m_requiredHeight = 0;
};

enum class ParseStatus {
    Ok,
    // A valid plist which describes something else, such as particles.
    NotAtlas,
    // Probably half written; reading it again may succeed.
    Incomplete,
    // Complete, but not something Cocos could use as an atlas.
    Invalid,
};

struct ParsedAtlas {
    ParseStatus status = ParseStatus::Incomplete;
    std::string message;
    std::shared_ptr<AtlasDocument const> document;
};

ParsedAtlas parseAtlas(std::string_view bytes);

/** Differences between two versions of a plist. */
struct AtlasChanges {
    // Indices into the new document: frames which are new or have moved.
    std::vector<std::uint32_t> changed;
    // Indices into the old document: frames which no longer exist.
    std::vector<std::uint32_t> removed;
    bool aliases = false;
    bool empty() const { return changed.empty() && removed.empty() && !aliases; }
};

AtlasChanges compareAtlases(AtlasDocument const& before, AtlasDocument const& after);

}
