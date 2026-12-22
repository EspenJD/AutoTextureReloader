#include "TextureReload.hpp"

#include <Windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <string>
#include <vector>

using namespace cocos2d;

namespace {
struct FileHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

bool readSnapshot(std::filesystem::path const& path, std::vector<unsigned char>& bytes) {
    // Deny concurrent writers while reading. Atomic rename is allowed; an open
    // handle continues to refer to one complete version of the file.
    FileHandle file{CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (file.value == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    constexpr LONGLONG maxBytes = 256LL * 1024 * 1024;
    if (!GetFileSizeEx(file.value, &size) || size.QuadPart <= 0 || size.QuadPart > maxBytes) return false;
    bytes.resize(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    return ReadFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)
        && read == bytes.size();
}

template <class T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { this->reset(); }
    ComPtr(ComPtr const&) = delete;
    ComPtr& operator=(ComPtr const&) = delete;

    T* get() const { return m_value; }
    T** put() {
        this->reset();
        return &m_value;
    }
    T* operator->() const { return m_value; }
    explicit operator bool() const { return m_value != nullptr; }

private:
    void reset() {
        if (m_value) m_value->Release();
        m_value = nullptr;
    }

    T* m_value = nullptr;
};

class ComApartment {
public:
    ComApartment()
        : m_result(CoInitializeEx(nullptr, COINIT_MULTITHREADED))
        , m_uninitialize(m_result == S_OK || m_result == S_FALSE) {}

    ~ComApartment() {
        if (m_uninitialize) CoUninitialize();
    }

    bool usable() const {
        // RPC_E_CHANGED_MODE means the caller already selected an apartment;
        // COM calls remain valid there. Any other failure is a hard failure.
        return SUCCEEDED(m_result) || m_result == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT m_result;
    bool m_uninitialize;
};

// Raw GL changes are restored before returning, so Cocos's cached bindings
// continue to agree with the driver. No Cocos texture allocation is performed.
struct UploadState {
    GLint active{}, binding{}, alignment{}, rowLength{}, skipRows{}, skipPixels{}, unpackBuffer{};
    UploadState() {
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &rowLength);
        glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skipRows);
        glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skipPixels);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpackBuffer);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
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
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpackBuffer);
        glBindTexture(GL_TEXTURE_2D, binding);
        glActiveTexture(active);
    }
};

unsigned char convertAlpha(unsigned char color, unsigned char alpha, bool sourcePremul, bool targetPremul) {
    if (sourcePremul == targetPremul) return color;
    if (targetPremul) return static_cast<unsigned char>((unsigned(color) * alpha + 127) / 255);
    if (!alpha) return 0;
    return static_cast<unsigned char>(std::min(255u, (unsigned(color) * 255 + alpha / 2) / alpha));
}
}

namespace atr {
ReloadResult decodeTexture(std::filesystem::path const& file, bool targetPremultiplied,
    unsigned maxTextureSize, PreparedTexture& output) {
    output = {};
    if (!maxTextureSize) return {ReloadStatus::Retry, "GPU texture limit is unavailable"};

    try {
        std::vector<unsigned char> bytes;
        if (!readSnapshot(file, bytes))
            return {ReloadStatus::Retry, "file is missing, busy, empty, or over 256 MiB"};

        // Keep the worker bounded even when a small compressed PNG expands to
        // a very large bitmap. The compressed input is capped by readSnapshot too.
        constexpr std::size_t maxDecodedBytes = 256ull * 1024ull * 1024ull;
        if (bytes.size() > std::numeric_limits<DWORD>::max())
            return {ReloadStatus::Retry, "image stream is too large"};

        ComApartment apartment;
        if (!apartment.usable())
            return {ReloadStatus::Retry, "COM initialization failed"};

        ComPtr<IWICImagingFactory> factory;
        auto hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(factory.put()));
        if (FAILED(hr)) return {ReloadStatus::Retry, "WIC imaging factory is unavailable"};

        ComPtr<IWICStream> stream;
        hr = factory->CreateStream(stream.put());
        if (FAILED(hr)) return {ReloadStatus::Retry, "WIC stream creation failed"};
        hr = stream->InitializeFromMemory(bytes.data(), static_cast<DWORD>(bytes.size()));
        if (FAILED(hr)) return {ReloadStatus::Retry, "WIC stream initialization failed"};

        ComPtr<IWICBitmapDecoder> decoder;
        hr = factory->CreateDecoderFromStream(stream.get(), nullptr,
            WICDecodeMetadataCacheOnLoad, decoder.put());
        if (FAILED(hr)) return {ReloadStatus::Retry, "image is incomplete or could not be decoded"};

        UINT frameCount = 0;
        hr = decoder->GetFrameCount(&frameCount);
        if (FAILED(hr) || !frameCount)
            return {ReloadStatus::Retry, "image contains no decodable frames"};

        ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(0, frame.put());
        if (FAILED(hr)) return {ReloadStatus::Retry, "image frame could not be decoded"};

        UINT width = 0, height = 0;
        hr = frame->GetSize(&width, &height);
        if (FAILED(hr) || !width || !height || width > maxTextureSize || height > maxTextureSize)
            return {ReloadStatus::Retry, "image dimensions exceed this GPU's texture limit"};

        auto pixelCount = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        if (pixelCount > maxDecodedBytes / 4)
            return {ReloadStatus::Retry, "decoded image exceeds the 256 MiB worker limit"};
        auto byteCount = pixelCount * 4;
        if (byteCount > std::numeric_limits<UINT>::max())
            return {ReloadStatus::Retry, "decoded image buffer is too large"};

        ComPtr<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(converter.put());
        if (FAILED(hr)) return {ReloadStatus::Retry, "WIC format converter creation failed"};
        // CCImage supplies straight RGB/RGBA for the PNGs used by Geometry
        // Dash. Convert to straight RGBA first, then apply the exact integer
        // premultiplication/unpremultiplication used by the old path.
        hr = converter->Initialize(frame.get(), GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) return {ReloadStatus::Retry, "image pixel conversion failed"};

        output.width = width;
        output.height = height;
        output.pixels.resize(byteCount);
        hr = converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(byteCount), output.pixels.data());
        if (FAILED(hr)) {
            output = {};
            return {ReloadStatus::Retry, "image pixels could not be read"};
        }

        // WIC's 32bppRGBA is straight alpha. Conversion in place keeps the
        // worker's peak decoded-image memory to one RGBA buffer.
        for (std::size_t i = 0; i < pixelCount; ++i) {
            auto pixel = output.pixels.data() + i * 4;
            auto alpha = pixel[3];
            pixel[0] = convertAlpha(pixel[0], alpha, false, targetPremultiplied);
            pixel[1] = convertAlpha(pixel[1], alpha, false, targetPremultiplied);
            pixel[2] = convertAlpha(pixel[2], alpha, false, targetPremultiplied);
        }
        return {ReloadStatus::Updated, {}};
    } catch (std::bad_alloc const&) {
        output = {};
        return {ReloadStatus::Retry, "not enough memory for decoded image"};
    } catch (...) {
        output = {};
        return {ReloadStatus::Retry, "unexpected image decode failure"};
    }
}

ReloadResult prepareTexture(CCTexture2D* texture, std::filesystem::path const& file, PreparedTexture& output) {
    if (!texture || !texture->getName()) return {ReloadStatus::Unsupported, "texture is no longer available"};

    GLint maxSize{};
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxSize);
    return decodeTexture(file, texture->hasPremultipliedAlpha(),
        maxSize > 0 ? static_cast<unsigned>(maxSize) : 0, output);
}

ReloadResult uploadTexture(CCTexture2D* texture, PreparedTexture const& image) {
    if (!texture || !texture->getName() || image.pixels.size() != std::size_t(image.width) * image.height * 4)
        return {ReloadStatus::Unsupported, "invalid prepared texture"};
    if (texture->hasMipmaps() && !glGenerateMipmap)
        return {ReloadStatus::Unsupported, "mipmap generation unavailable on this GPU"};

    UploadState restore;
    glBindTexture(GL_TEXTURE_2D, texture->getName());
    // Discard pre-existing GL errors so another mod's error cannot be mistaken
    // for a failed upload. A bounded drain avoids looping on a lost context.
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; ++i) {}
    auto reallocate = image.width != texture->getPixelsWide() || image.height != texture->getPixelsHigh()
        || texture->getPixelFormat() != kCCTexture2DPixelFormat_RGBA8888;
    if (reallocate) {
        // Reallocate storage under the same name; existing sprites and batches
        // keep their texture references. RGBA allows RGB -> transparent PNG edits.
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image.width, image.height,
            0, GL_RGBA, GL_UNSIGNED_BYTE, image.pixels.data());
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, image.width, image.height,
            GL_RGBA, GL_UNSIGNED_BYTE, image.pixels.data());
    }
    auto error = glGetError();
    if (error != GL_NO_ERROR) return {ReloadStatus::Retry, fmt::format("OpenGL upload failed ({:#x})", error)};
    // Cocos stores contentSize in pixels and divides it by contentScaleFactor
    // in getContentSize(). Existing atlas coordinates remain in logical points.
    texture->m_uPixelsWide = image.width;
    texture->m_uPixelsHigh = image.height;
    texture->m_tContentSize = CCSize(static_cast<float>(image.width), static_cast<float>(image.height));
    texture->m_fMaxS = 1.f;
    texture->m_fMaxT = 1.f;
    texture->m_ePixelFormat = kCCTexture2DPixelFormat_RGBA8888;
    if (texture->hasMipmaps()) {
        glGenerateMipmap(GL_TEXTURE_2D);
        if (glGetError() != GL_NO_ERROR) return {ReloadStatus::Retry, "mipmap regeneration failed"};
    }
    return {ReloadStatus::Updated, {}};
}

ReloadResult reloadTexture(CCTexture2D* texture, std::filesystem::path const& file) {
    PreparedTexture image;
    auto result = prepareTexture(texture, file, image);
    return result.status == ReloadStatus::Updated ? uploadTexture(texture, image) : result;
}
}
