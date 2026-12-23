#pragma once

#include "FileRead.hpp"
#include "PngDecoder.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct IWICImagingFactory;

namespace atr {

struct PixelRect {
    unsigned x = 0, y = 0, width = 0, height = 0;
    friend bool operator==(PixelRect const&, PixelRect const&) = default;
};

/**
 * Hashes of an image's 64x64 pixel tiles. Keeping these instead of a copy of
 * the image is enough to find what an edit changed, at 1/2000 of the memory.
 */
struct TileGrid {
    static constexpr unsigned kTile = 64;
    unsigned width = 0, height = 0;
    bool premultiplied = false;
    std::vector<std::uint64_t> tiles;
};

/** Tightly packed RGBA8 pixels, ready to upload. */
struct DecodedImage {
    unsigned width = 0, height = 0;
    bool premultiplied = false;
    FileVersion version;
    std::unique_ptr<unsigned char[]> pixels;
    std::size_t capacity = 0;
    std::shared_ptr<TileGrid const> grid;

    std::size_t bytes() const { return std::size_t(width) * height * 4; }
};

enum class DecodeStatus {
    Ok,
    // Probably half written; reading it again may succeed.
    Incomplete,
    // Complete, but it cannot be used as a texture.
    Invalid,
};

struct DecodeResult {
    DecodeStatus status = DecodeStatus::Incomplete;
    std::string message;
};

/** Decodes images on one worker thread, which must own this object. */
class ImageDecoder {
public:
    ImageDecoder();
    ~ImageDecoder();
    ImageDecoder(ImageDecoder const&) = delete;
    ImageDecoder& operator=(ImageDecoder const&) = delete;

    /** Decode an encoded file into image, reusing its pixel buffer when possible. */
    DecodeResult decode(std::string_view encoded, bool premultiplied, unsigned maxSize, DecodedImage& image);
    /** Free working memory which is only worth keeping while more images follow. */
    void releaseMemory() { m_png.releaseMemory(); }

private:
    DecodeResult decodeWithWindows(std::string_view encoded, unsigned maxSize, DecodedImage& image);

    PngDecoder m_png;
    IWICImagingFactory* m_factory = nullptr;
    bool m_initialized = false;
};

/** False while a PNG or JPEG file is still being written, or when a PNG is damaged. */
bool isCompleteImage(std::string_view encoded);

/**
 * The game chooses its decoder by the file's extension. Returns the format of
 * the contents if that decoder would refuse them, or null.
 */
char const* unexpectedFormat(std::wstring_view path, std::string_view encoded);

/** Apply premultiplication if requested and hash the tiles in the same pass. */
std::shared_ptr<TileGrid const> finishPixels(unsigned char* pixels, unsigned width, unsigned height, bool premultiply);

/**
 * The areas which differ between two versions. Without a comparable previous
 * version, or when most of the image changed, this is the whole image.
 */
std::vector<PixelRect> changedAreas(TileGrid const* before, TileGrid const& after);

/** Copy areas out of an image, tightly packed one after another. */
void copyAreas(DecodedImage const& image, std::span<PixelRect const> areas, unsigned char* target);

std::size_t areaBytes(std::vector<PixelRect> const& areas);

}
