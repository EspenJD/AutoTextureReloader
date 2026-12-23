#include "TextureUpload.hpp"

#include <Geode/cocos/platform/CCGL.h>

#include <cstdint>

using namespace cocos2d;

namespace atr {
namespace {

constexpr auto kKeepStaging = std::chrono::seconds(10);

// Entry points newer than the ones Cocos loads.
constexpr GLbitfield kMapFlags = 0x0002 /* WRITE */ | 0x0040 /* PERSISTENT */ | 0x0080 /* COHERENT */;
constexpr GLenum kSyncGpuCommandsComplete = 0x9117;
constexpr GLenum kAlreadySignaled = 0x911A, kConditionSatisfied = 0x911C;
constexpr GLenum kImmutableStorage = 0x912F;
using BufferStorage = void(APIENTRY*)(GLenum, GLsizeiptr, void const*, GLbitfield);
using FenceSync = void*(APIENTRY*)(GLenum, GLbitfield);
using ClientWaitSync = GLenum(APIENTRY*)(void*, GLbitfield, std::uint64_t);
using DeleteSync = void(APIENTRY*)(void*);

struct SyncFunctions {
    BufferStorage storage = load<BufferStorage>("glBufferStorage");
    FenceSync fence = load<FenceSync>("glFenceSync");
    ClientWaitSync wait = load<ClientWaitSync>("glClientWaitSync");
    DeleteSync remove = load<DeleteSync>("glDeleteSync");

    bool complete() const { return storage && fence && wait && remove; }

    template <class Function>
    static Function load(char const* name) {
        auto const address = reinterpret_cast<std::intptr_t>(wglGetProcAddress(name));
        // Some drivers return a small number instead of null.
        return address >= -1 && address <= 3 ? nullptr : reinterpret_cast<Function>(address);
    }
};

SyncFunctions const& sync() {
    static SyncFunctions const functions;
    return functions;
}

bool isSignaled(void* fence) {
    auto const state = sync().wait(fence, 0, 0);
    return state == kAlreadySignaled || state == kConditionSatisfied;
}

/** Restores every GL setting which an upload touches, so Cocos's cached state stays right. */
struct UploadState {
    GLint active = 0, binding = 0, alignment = 0, rowLength = 0, skipRows = 0, skipPixels = 0, buffer = 0;

    explicit UploadState(unsigned staging) {
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
        glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipRows);
        glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipPixels);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &buffer);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, staging);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    }
    ~UploadState() {
        glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, rowLength);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, skipRows);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, skipPixels);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
        glBindTexture(GL_TEXTURE_2D, binding);
        glActiveTexture(active);
    }
    UploadState(UploadState const&) = delete;
    UploadState& operator=(UploadState const&) = delete;
};

void drainErrors() {
    // Bounded, because a lost context reports errors forever.
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {}
}

/**
 * Create and bind another GL texture with the settings of the bound one. Some
 * mods allocate textures with glTexStorage2D, whose size can never change.
 */
GLuint cloneSettings() {
    constexpr GLenum kSettings[] = {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER, GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T,
        0x813C /* BASE_LEVEL */, 0x813D /* MAX_LEVEL */};
    constexpr GLenum kLodBias = 0x8501, kAnisotropy = 0x84FE;
    GLint values[std::size(kSettings)]{};
    for (std::size_t i = 0; i < std::size(kSettings); ++i) glGetTexParameteriv(GL_TEXTURE_2D, kSettings[i], &values[i]);
    // Both keep their initial value here if the driver does not know them.
    GLfloat bias = 0, anisotropy = 1;
    glGetTexParameterfv(GL_TEXTURE_2D, kLodBias, &bias);
    glGetTexParameterfv(GL_TEXTURE_2D, kAnisotropy, &anisotropy);
    GLuint name = 0;
    glGenTextures(1, &name);
    glBindTexture(GL_TEXTURE_2D, name);
    for (std::size_t i = 0; i < std::size(kSettings); ++i) glTexParameteri(GL_TEXTURE_2D, kSettings[i], values[i]);
    if (bias != 0) glTexParameterf(GL_TEXTURE_2D, kLodBias, bias);
    if (anisotropy > 1) glTexParameterf(GL_TEXTURE_2D, kAnisotropy, anisotropy);
    return name;
}

} // namespace

bool StagingBuffer::isBusy() const {
    return m_fence && wglGetCurrentContext() == m_context && !isSignaled(m_fence);
}

std::span<unsigned char> StagingBuffer::acquire(std::size_t size) {
    // Changing display settings can replace the context, and the buffer with it.
    auto const context = wglGetCurrentContext();
    if (context && context != m_context) {
        m_context = context;
        m_unsupported = false;
        m_name = 0;
        m_memory = nullptr;
        m_size = 0;
        m_fence = nullptr;
    }
    if (m_unsupported || !context) return {};
    if (m_fence) {
        if (!isSignaled(m_fence)) return {};
        sync().remove(std::exchange(m_fence, nullptr));
    }
    m_lastUse = std::chrono::steady_clock::now();
    if (m_name && m_size >= size) return {m_memory, m_size};
    release();
    if (!sync().complete() || !glMapBufferRange || !glGenBuffers) {
        m_unsupported = true;
        return {};
    }

    GLint previous = 0;
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &previous);
    drainErrors();
    glGenBuffers(1, &m_name);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_name);
    sync().storage(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(size), nullptr, kMapFlags);
    auto const error = glGetError();
    if (error == GL_NO_ERROR) m_memory = static_cast<unsigned char*>(
        glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(size), kMapFlags));
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, previous);
    m_size = size;
    if (!m_memory) {
        // Another edit may be smaller, or there may be more memory by then.
        m_unsupported = error != GL_OUT_OF_MEMORY && glGetError() != GL_OUT_OF_MEMORY;
        drainErrors();
        release();
        return {};
    }
    return {m_memory, m_size};
}

void StagingBuffer::uploaded() {
    if (m_fence) sync().remove(m_fence);
    m_fence = sync().fence(kSyncGpuCommandsComplete, 0);
    // The fence only signals once the commands before it reach the GPU, which
    // presenting the frame takes care of.
    m_lastUse = std::chrono::steady_clock::now();
}

void StagingBuffer::releaseIfIdle(std::chrono::steady_clock::time_point now) {
    if (m_name && now - m_lastUse > kKeepStaging) release();
}

void StagingBuffer::release() {
    if (m_name && wglGetCurrentContext() == m_context) {
        if (m_fence) sync().remove(m_fence);
        // Deleting also unmaps; GL keeps the storage until pending uploads end.
        glDeleteBuffers(1, &m_name);
    }
    m_name = 0;
    m_memory = nullptr;
    m_size = 0;
    m_fence = nullptr;
}

unsigned maxTextureSize() {
    static unsigned const size = [] {
        GLint value = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &value);
        return value > 0 ? static_cast<unsigned>(value) : 4096u;
    }();
    return size;
}

std::string uploadTexture(CCTexture2D* texture, TextureUpdate const& update) {
    auto const& image = update.image;
    if (!texture->getName()) return "the texture is no longer available";
    auto const replaceStorage = image.width != texture->getPixelsWide() || image.height != texture->getPixelsHigh()
        || texture->getPixelFormat() != kCCTexture2DPixelFormat_RGBA8888;

    UploadState state(replaceStorage ? 0 : update.staging);
    auto const oldName = texture->getName();
    glBindTexture(GL_TEXTURE_2D, oldName);
    if (replaceStorage) {
        // The same name gets new storage, so sprites and batches keep working.
        // RGBA lets an opaque image become transparent.
        GLint immutable = 0;
        glGetTexParameteriv(GL_TEXTURE_2D, kImmutableStorage, &immutable);
        auto const newName = immutable ? cloneSettings() : oldName;
        PixelRect const whole{0, 0, image.width, image.height};
        auto const staged = update.staging && update.areas.size() == 1 && update.areas.front() == whole;
        if (staged) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, update.staging);
        // This is the only step which can run out of memory. Asking for the
        // error makes the driver catch up, so other updates do not do it.
        drainErrors();
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image.width, image.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
            staged ? nullptr : image.pixels.get());
        if (auto const error = glGetError(); error != GL_NO_ERROR) {
            if (newName != oldName) glDeleteTextures(1, &newName);
            return fmt::format("the GPU rejected the image (error {:#x})", error);
        }
        if (newName != oldName) {
            // Everything which draws the texture asks it for its name.
            texture->m_uName = newName;
            if (state.binding == static_cast<GLint>(oldName)) state.binding = static_cast<GLint>(newName);
            ccGLDeleteTexture(oldName);
        }
        // Cocos keeps this size in pixels and scales it in getContentSize().
        texture->m_uPixelsWide = image.width;
        texture->m_uPixelsHigh = image.height;
        texture->m_tContentSize = CCSize(static_cast<float>(image.width), static_cast<float>(image.height));
        texture->m_fMaxS = 1.f;
        texture->m_fMaxT = 1.f;
        texture->m_ePixelFormat = kCCTexture2DPixelFormat_RGBA8888;
    } else {
        auto const base = update.staging ? nullptr : image.pixels.get();
        if (!update.staging) glPixelStorei(GL_UNPACK_ROW_LENGTH, image.width);
        std::size_t packed = 0;
        for (auto const& area : update.areas) {
            auto const offset = update.staging ? packed
                : (std::size_t(area.y) * image.width + area.x) * 4;
            // With a buffer bound, GL takes the pointer as an offset into it.
            glTexSubImage2D(GL_TEXTURE_2D, 0, area.x, area.y, area.width, area.height, GL_RGBA, GL_UNSIGNED_BYTE,
                reinterpret_cast<void const*>(reinterpret_cast<std::uintptr_t>(base) + offset));
            packed += std::size_t(area.width) * area.height * 4;
        }
    }
    if (texture->hasMipmaps() && glGenerateMipmap && !update.areas.empty()) glGenerateMipmap(GL_TEXTURE_2D);
    return {};
}

}
