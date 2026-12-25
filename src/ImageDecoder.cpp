#include "ImageDecoder.hpp"

#include <libdeflate.h>

#include <Windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <cstring>

namespace atr {
namespace {

constexpr std::size_t kMaxDecodedBytes = 256ull * 1024 * 1024;

template <class T>
struct ComPtr {
    T* value = nullptr;
    ComPtr() = default;
    ComPtr(ComPtr const&) = delete;
    ComPtr& operator=(ComPtr const&) = delete;
    ~ComPtr() { if (value) value->Release(); }
    T* operator->() const { return value; }
};

std::uint32_t bigEndian(char const* at) {
    std::uint32_t value;
    std::memcpy(&value, at, 4);
    return _byteswap_ulong(value);
}

/** Multiply colors by alpha as Cocos does, c * (a + 1) / 256 rounded down. */
void premultiplyRow(unsigned char* row, unsigned pixels) {
    auto const zero = _mm_setzero_si128();
    auto const colorLanes = _mm_set_epi16(0, -1, -1, -1, 0, -1, -1, -1);
    // Multiplying alpha itself by 256 leaves it unchanged after the shift.
    auto const added = _mm_set_epi16(256, 1, 1, 1, 256, 1, 1, 1);
    auto const scale = [&](__m128i colors) {
        auto const alpha = _mm_shufflehi_epi16(_mm_shufflelo_epi16(colors, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
        return _mm_srli_epi16(_mm_mullo_epi16(colors, _mm_add_epi16(_mm_and_si128(alpha, colorLanes), added)), 8);
    };
    unsigned i = 0;
    for (; i + 4 <= pixels; i += 4) {
        auto const at = reinterpret_cast<__m128i*>(row + i * 4);
        auto const source = _mm_loadu_si128(at);
        _mm_storeu_si128(at, _mm_packus_epi16(
            scale(_mm_unpacklo_epi8(source, zero)), scale(_mm_unpackhi_epi8(source, zero))));
    }
    for (; i < pixels; ++i) {
        auto const pixel = row + i * 4;
        for (int channel = 0; channel < 3; ++channel)
            pixel[channel] = static_cast<unsigned char>((pixel[channel] * (pixel[3] + 1u)) >> 8);
    }
}

/** The same with AVX2; returns how many pixels it did. */
__attribute__((target("avx2"))) unsigned premultiplyWide(unsigned char* row, unsigned pixels) {
    auto const zero = _mm256_setzero_si256();
    auto const colorLanes = _mm256_set1_epi64x(0x0000FFFFFFFFFFFF), added = _mm256_set1_epi64x(0x0100000100010001);
    auto const scale = [&](__m256i colors) __attribute__((target("avx2"), always_inline)) {
        auto const alpha = _mm256_shufflehi_epi16(_mm256_shufflelo_epi16(colors, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
        return _mm256_srli_epi16(_mm256_mullo_epi16(colors, _mm256_add_epi16(_mm256_and_si256(alpha, colorLanes), added)), 8);
    };
    unsigned i = 0;
    for (; i + 8 <= pixels; i += 8) {
        auto const at = reinterpret_cast<__m256i*>(row + i * 4);
        auto const source = _mm256_loadu_si256(at);
        _mm256_storeu_si256(at, _mm256_packus_epi16(
            scale(_mm256_unpacklo_epi8(source, zero)), scale(_mm256_unpackhi_epi8(source, zero))));
    }
    return i;
}

std::uint64_t mix(std::uint64_t a, std::uint64_t b) {
    std::uint64_t high;
    auto const low = _umul128(a, b, &high);
    return low ^ high;
}

struct TileHash {
    std::uint64_t lanes[4] = {
        0x9E3779B97F4A7C15ull, 0xBF58476D1CE4E5B9ull, 0x94D049BB133111EBull, 0xD6E8FEB86659FD93ull};

    void add(unsigned char const* data, std::size_t size) {
        std::uint64_t words[4];
        for (; size >= 32; data += 32, size -= 32) {
            std::memcpy(words, data, 32);
            for (int i = 0; i < 4; ++i) lanes[i] = mix(lanes[i] ^ words[i], 0xA0761D6478BD642Full);
        }
        if (!size) return;
        std::memset(words, 0, sizeof(words));
        std::memcpy(words, data, size);
        for (int i = 0; i < 4; ++i) lanes[i] = mix(lanes[i] ^ words[i], 0xE7037ED1A0B428DBull);
    }
    std::uint64_t value() const {
        return mix(mix(lanes[0], lanes[1] ^ 0x8EBC6AF09C88C6E3ull), mix(lanes[2], lanes[3] ^ 0x589965CC75374CC3ull) | 1);
    }
};

DecodeResult const kDamaged{DecodeStatus::Incomplete, "image file is incomplete or damaged"};

/** Set an image's size and make room for its pixels, unless it is too large. */
DecodeResult prepare(DecodedImage& image, unsigned width, unsigned height, std::size_t bufferSize, unsigned maxSize) {
    if (width > maxSize || height > maxSize || std::size_t(width) * height * 4 > kMaxDecodedBytes)
        return {DecodeStatus::Invalid, "image is " + std::to_string(width) + "x" + std::to_string(height)
            + ", larger than this GPU's limit of " + std::to_string(maxSize)};
    if (image.capacity < bufferSize) {
        image.pixels.reset();
        image.capacity = 0;
        image.pixels = std::make_unique_for_overwrite<unsigned char[]>(bufferSize);
        image.capacity = bufferSize;
    }
    image.width = width;
    image.height = height;
    return {DecodeStatus::Ok, {}};
}

unsigned tilesAcross(unsigned pixels) { return (pixels + TileGrid::kTile - 1) / TileGrid::kTile; }

constexpr std::string_view kPng("\x89PNG\r\n\x1a\n", 8), kJpeg("\xFF\xD8");

} // namespace

char const* unexpectedFormat(std::wstring_view path, std::string_view encoded) {
    auto const dot = path.rfind(L'.');
    auto const wantsPng = dot != path.npos && path.size() - dot == 4 && (path[dot + 1] | 32) == L'p';
    if (wantsPng) return encoded.starts_with(kJpeg) ? "JPEG" : nullptr;
    return encoded.starts_with(kPng) ? "PNG" : nullptr;
}

bool isCompleteImage(std::string_view encoded) {
    if (encoded.starts_with(kPng)) {
        // Walk the chunks: a partial file ends inside one, or has unwritten
        // data where the next should start.
        std::size_t at = kPng.size();
        while (encoded.size() - at >= 12) {
            std::size_t const length = bigEndian(encoded.data() + at);
            auto const type = encoded.substr(at + 4, 4);
            if (encoded.size() - at - 12 < length) return false;
            if (!std::ranges::all_of(type, [](char c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; })) return false;
            // An upper case letter marks what an image needs. Like the game,
            // refuse it when it is damaged or unknown; Windows would show it.
            if (!(type[0] & 32)) {
                if (type != "IHDR" && type != "PLTE" && type != "IDAT" && type != "IEND") return false;
                if (libdeflate_crc32(0, type.data(), length + 4) != bigEndian(type.data() + 4 + length)) return false;
            }
            if (type == "IEND") return true;
            at += length + 12;
        }
        return false;
    }
    if (encoded.starts_with(kJpeg)) {
        // Skip whole segments, because a thumbnail inside one is a JPEG too.
        for (std::size_t at = 2; encoded.size() - at >= 2;) {
            auto const marker = static_cast<unsigned char>(encoded[at + 1]);
            // Pixels, padding, and markers without contents.
            if (encoded[at] != '\xFF' || !marker || marker == 0xFF || (marker >= 0xD0 && marker <= 0xD7)) {
                at = encoded.find('\xFF', at + 1);
                if (at == encoded.npos) return false;
                continue;
            }
            if (marker == 0xD9) return true;
            if (encoded.size() - at < 4) return false;
            auto const length = std::size_t(static_cast<unsigned char>(encoded[at + 2])) << 8
                | static_cast<unsigned char>(encoded[at + 3]);
            if (encoded.size() - at - 2 < length) return false;
            at += 2 + length;
        }
        return false;
    }
    return false;
}

std::shared_ptr<TileGrid const> finishPixels(unsigned char* pixels, unsigned width, unsigned height, bool premultiply) {
    auto grid = std::make_shared<TileGrid>();
    grid->width = width;
    grid->height = height;
    grid->premultiplied = premultiply;
    auto const wide = usesAvx2();
    auto const columns = tilesAcross(width);
    grid->tiles.reserve(std::size_t(columns) * tilesAcross(height));
    std::vector<TileHash> hashes(columns);
    auto const stride = std::size_t(width) * 4;
    constexpr std::size_t tileBytes = TileGrid::kTile * 4;
    for (unsigned y = 0; y < height; ++y) {
        auto const row = pixels + y * stride;
        if (premultiply) {
            auto const done = wide ? premultiplyWide(row, width) : 0;
            premultiplyRow(row + done * std::size_t(4), width - done);
        }
        for (unsigned column = 0; column < columns; ++column) {
            auto const offset = column * tileBytes;
            hashes[column].add(row + offset, std::min(tileBytes, stride - offset));
        }
        if ((y + 1) % TileGrid::kTile && y + 1 != height) continue;
        for (auto& hash : hashes) {
            grid->tiles.push_back(hash.value());
            hash = {};
        }
    }
    return grid;
}

std::vector<PixelRect> changedAreas(TileGrid const* before, TileGrid const& after) {
    PixelRect const whole{0, 0, after.width, after.height};
    if (!before || before->width != after.width || before->height != after.height
        || before->premultiplied != after.premultiplied || before->tiles.size() != after.tiles.size()) return {whole};

    constexpr auto tile = TileGrid::kTile;
    auto const columns = tilesAcross(after.width);
    auto const rows = tilesAcross(after.height);
    std::vector<PixelRect> areas;
    std::size_t changedPixels = 0;
    // Areas in the row above which can still be extended downwards.
    std::size_t aboveBegin = 0, aboveEnd = 0;
    for (unsigned row = 0; row < rows; ++row) {
        auto const y = row * tile;
        auto const height = std::min(tile, after.height - y);
        auto const rowBegin = areas.size();
        for (unsigned column = 0; column < columns;) {
            auto const differs = [&](unsigned at) {
                auto const index = std::size_t(row) * columns + at;
                return before->tiles[index] != after.tiles[index];
            };
            if (!differs(column)) { ++column; continue; }
            auto const first = column;
            while (column < columns && differs(column)) ++column;
            PixelRect area{first * tile, y, std::min(column * tile, after.width) - first * tile, height};
            changedPixels += std::size_t(area.width) * area.height;
            areas.push_back(area);
        }
        // Merge runs which continue the same columns from the row above.
        for (auto i = rowBegin; i < areas.size(); ++i) {
            for (auto above = aboveBegin; above < aboveEnd; ++above) {
                auto& candidate = areas[above];
                if (candidate.x != areas[i].x || candidate.width != areas[i].width
                    || candidate.y + candidate.height != areas[i].y) continue;
                areas[i].y = candidate.y;
                areas[i].height += candidate.height;
                candidate.height = 0;
                break;
            }
        }
        aboveBegin = rowBegin;
        aboveEnd = areas.size();
    }
    std::erase_if(areas, [](PixelRect const& area) { return !area.height; });
    if (changedPixels * 2 > std::size_t(after.width) * after.height) return {whole};
    return areas;
}

std::size_t areaBytes(std::vector<PixelRect> const& areas) {
    std::size_t bytes = 0;
    for (auto const& area : areas) bytes += std::size_t(area.width) * area.height * 4;
    return bytes;
}

void copyAreas(DecodedImage const& image, std::span<PixelRect const> areas, unsigned char* target) {
    auto const stride = std::size_t(image.width) * 4;
    for (auto const& area : areas) {
        auto source = image.pixels.get() + area.y * stride + std::size_t(area.x) * 4;
        auto const bytes = std::size_t(area.width) * 4;
        if (bytes == stride) {
            std::memcpy(target, source, bytes * area.height);
            target += bytes * area.height;
            continue;
        }
        for (unsigned y = 0; y < area.height; ++y, source += stride, target += bytes)
            std::memcpy(target, source, bytes);
    }
}

ImageDecoder::ImageDecoder() : m_initialized(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}

ImageDecoder::~ImageDecoder() {
    if (m_factory) m_factory->Release();
    if (m_initialized) CoUninitialize();
}

DecodeResult ImageDecoder::decode(std::string_view encoded, bool premultiplied, unsigned maxSize, DecodedImage& image) {
    image.grid.reset();
    if (!isCompleteImage(encoded)) return kDamaged;
    DecodeResult result;
    auto const header = PngDecoder::readHeader(encoded);
    auto status = header.status;
    if (status == PngDecoder::Status::Ok) {
        result = prepare(image, header.width, header.height, PngDecoder::bufferSize(header.width, header.height), maxSize);
        if (result.status != DecodeStatus::Ok) return result;
        status = m_png.decode(encoded, header, image.pixels.get());
    }
    if (status == PngDecoder::Status::Damaged) return kDamaged;
    if (status == PngDecoder::Status::Unsupported) result = decodeWithWindows(encoded, maxSize, image);
    if (result.status != DecodeStatus::Ok) return result;
    image.premultiplied = premultiplied;
    image.grid = finishPixels(image.pixels.get(), image.width, image.height, premultiplied);
    return result;
}

DecodeResult ImageDecoder::decodeWithWindows(std::string_view encoded, unsigned maxSize, DecodedImage& image) {
    if (!m_factory && FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&m_factory))))
        return {DecodeStatus::Invalid, "Windows image decoding is unavailable"};

    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT width = 0, height = 0;
    if (FAILED(m_factory->CreateStream(&stream.value))
        || FAILED(stream->InitializeFromMemory(
            reinterpret_cast<BYTE*>(const_cast<char*>(encoded.data())), static_cast<DWORD>(encoded.size())))
        || FAILED(m_factory->CreateDecoderFromStream(stream.value, nullptr, WICDecodeMetadataCacheOnDemand, &decoder.value))
        || FAILED(decoder->GetFrame(0, &frame.value))
        || FAILED(frame->GetSize(&width, &height)) || !width || !height) return kDamaged;
    auto const bytes = std::size_t(width) * height * 4;
    auto result = prepare(image, width, height, bytes, maxSize);
    if (result.status != DecodeStatus::Ok) return result;

    // WIC produces straight alpha here, like the game's own PNG loader.
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(m_factory->CreateFormatConverter(&converter.value))
        || FAILED(converter->Initialize(frame.value, GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))
        || FAILED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(bytes), image.pixels.get()))) return kDamaged;
    return result;
}

}
