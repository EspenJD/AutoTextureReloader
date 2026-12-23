#pragma once

#include "ImageDecoder.hpp"

#include <Geode/Geode.hpp>

#include <chrono>
#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace atr {

/**
 * A block of memory which both the worker thread and the GPU can access. The
 * worker fills it, so uploading a whole sheet costs the game thread almost
 * nothing. Requires OpenGL 4.4; without it images are uploaded directly.
 *
 * Only the main thread may call these functions.
 */
class StagingBuffer final {
public:
    /** Memory for at least size bytes, or empty when unavailable or still being read. */
    std::span<unsigned char> acquire(std::size_t size);
    /** Whether the GPU has yet to finish reading the previous contents. */
    bool isBusy() const;
    /** Call after issuing uploads from the buffer. */
    void uploaded();
    /** Free the memory once it has not been used for a while. */
    void releaseIfIdle(std::chrono::steady_clock::time_point now);
    /** The worker must not be using the memory any more. */
    void release();
    bool held() const { return m_name != 0; }
    unsigned name() const { return m_name; }

private:
    unsigned m_name = 0;
    unsigned char* m_memory = nullptr;
    std::size_t m_size = 0;
    void* m_fence = nullptr;
    void* m_context = nullptr;
    std::chrono::steady_clock::time_point m_lastUse{};
    bool m_unsupported = false;
};

struct TextureUpdate {
    DecodedImage const& image;
    std::vector<PixelRect> const& areas;
    // The buffer holding the packed areas, or zero to upload from the image.
    unsigned staging = 0;
};

/**
 * Replace pixels of a texture in place. The texture object, its GL name and
 * its sampler settings are kept, and so is every reference to it. Returns an
 * empty string on success. Sprites must be refreshed if the size changed.
 */
std::string uploadTexture(cocos2d::CCTexture2D* texture, TextureUpdate const& update);

unsigned maxTextureSize();

}
