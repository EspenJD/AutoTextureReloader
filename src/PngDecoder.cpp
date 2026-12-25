#include "PngDecoder.hpp"

#include <libdeflate.h>

#include <Windows.h>
#include <immintrin.h>
#include <stdlib.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace atr {
namespace {

constexpr std::string_view kSignature("\x89PNG\r\n\x1a\n", 8);
constexpr unsigned kLanes = 4;
// With AVX2, which nearly every computer has, twice as many rows fit.
constexpr unsigned kWideLanes = 8;

enum Filter : unsigned char { None, Sub, Up, Average, Paeth };

std::uint32_t bigEndian(char const* at) {
    std::uint32_t value;
    std::memcpy(&value, at, 4);
    return _byteswap_ulong(value);
}

__m128i loadPixel(unsigned char const* at) {
    int value;
    std::memcpy(&value, at, 4);
    return _mm_cvtsi32_si128(value);
}
__m128i loadWide(unsigned char const* at) { return _mm_unpacklo_epi8(loadPixel(at), _mm_setzero_si128()); }
void storePixel(unsigned char* at, __m128i pixel) {
    int const value = _mm_cvtsi128_si32(pixel);
    std::memcpy(at, &value, 4);
}

__m128i choose(__m128i mask, __m128i yes, __m128i no) {
    return _mm_or_si128(_mm_and_si128(mask, yes), _mm_andnot_si128(mask, no));
}

/**
 * The neighbor closest to left + above - corner, preferring them in that order.
 * Comparing the distances gives the same result, but takes longer.
 */
__m128i paeth(__m128i left, __m128i above, __m128i corner) {
    auto const low = _mm_min_epi16(left, above), high = _mm_max_epi16(left, above);
    auto const three = _mm_add_epi16(corner, _mm_add_epi16(corner, corner));
    auto const position = _mm_sub_epi16(three, _mm_add_epi16(left, above));
    return choose(_mm_cmpgt_epi16(high, position), choose(_mm_cmpgt_epi16(position, low), corner, high), low);
}

/** One of the rows which are decoded at the same time. */
struct Lane {
    unsigned char const* in;
    unsigned char* out;
    // Every filter except Average equals Paeth with some neighbors set to zero.
    __m128i useLeft, useAbove, useCorner;
    __m128i left = _mm_setzero_si128(), corner = _mm_setzero_si128();

    Lane(unsigned char filter, unsigned char const* source, unsigned char* target)
      : in(source), out(target), useLeft(mask(filter == Sub || filter == Paeth)),
        useAbove(mask(filter == Up || filter == Paeth)), useCorner(mask(filter == Paeth)) {}
    static __m128i mask(bool on) { return _mm_set1_epi16(on ? -1 : 0); }

    __forceinline void decode(std::size_t at, __m128i above) {
        auto const predicted = paeth(_mm_and_si128(left, useLeft), _mm_and_si128(above, useAbove),
            _mm_and_si128(corner, useCorner));
        corner = above;
        left = _mm_add_epi8(loadWide(in + at * 4), predicted);
        storePixel(out + at * 4, _mm_packus_epi16(left, left));
    }
};

/**
 * Decode four consecutive rows. A pixel depends on the one before it, which
 * leaves the processor waiting most of the time. Working on several rows at
 * once, each one pixel behind the row above it, fills those gaps.
 */
void decodeRows(Lane (&rows)[kLanes], unsigned char const* above, std::size_t width) {
    Lane a = rows[0], b = rows[1], c = rows[2], d = rows[3];
    // Every row reads its upper neighbor before that row moves on.
    auto const edge = [&](std::size_t step) {
        if (step >= 3 && step - 3 < width) d.decode(step - 3, c.left);
        if (step >= 2 && step - 2 < width) c.decode(step - 2, b.left);
        if (step >= 1 && step - 1 < width) b.decode(step - 1, a.left);
        if (step < width) a.decode(step, loadWide(above + step * 4));
    };
    std::size_t step = 0;
    for (; step < kLanes - 1; ++step) edge(step);
    for (; step < width; ++step) {
        d.decode(step - 3, c.left);
        c.decode(step - 2, b.left);
        b.decode(step - 1, a.left);
        a.decode(step, loadWide(above + step * 4));
    }
    for (; step < width + kLanes - 1; ++step) edge(step);
}

#define ATR_AVX2 __attribute__((target("avx2")))
#define ATR_AVX2_INLINE __attribute__((target("avx2"), always_inline))

/** Four rows below each other in one register, with 16 bits per channel. */
struct Quad {
    __m256i useLeft, useAbove, useCorner, useAverage;
    __m256i left, corner;

    ATR_AVX2 explicit Quad(unsigned char const* const* in) {
        alignas(32) std::int64_t masks[4][4];
        for (int i = 0; i < 4; ++i) {
            auto const filter = in[i][-1];
            masks[0][i] = -(filter == Sub || filter == Paeth);
            masks[1][i] = -(filter == Up || filter == Paeth);
            masks[2][i] = -(filter == Paeth);
            masks[3][i] = -(filter == Average);
        }
        auto const load = [&](int i) ATR_AVX2 { return _mm256_load_si256(reinterpret_cast<__m256i const*>(masks[i])); };
        useLeft = load(0); useAbove = load(1); useCorner = load(2); useAverage = load(3);
        left = corner = _mm256_setzero_si256();
    }
    ATR_AVX2 __forceinline void decode(__m256i source, __m256i above) {
        auto const l = _mm256_and_si256(left, useLeft), u = _mm256_and_si256(above, useAbove);
        auto const c = _mm256_and_si256(corner, useCorner);
        // The same as paeth().
        auto const low = _mm256_min_epi16(l, u), high = _mm256_max_epi16(l, u);
        auto const position = _mm256_sub_epi16(_mm256_add_epi16(c, _mm256_add_epi16(c, c)), _mm256_add_epi16(l, u));
        auto const nearest = _mm256_blendv_epi8(low, _mm256_blendv_epi8(high, c, _mm256_cmpgt_epi16(position, low)),
            _mm256_cmpgt_epi16(high, position));
        // Paeth without neighbors is zero, so only one of the two counts.
        auto const average = _mm256_and_si256(_mm256_srli_epi16(_mm256_add_epi16(left, above), 1), useAverage);
        corner = above;
        left = _mm256_add_epi8(source, _mm256_or_si256(nearest, average));
    }
};

/** Like decodeRows(), for eight rows with any filters. */
ATR_AVX2 void decodeWide(unsigned char const* const* in, unsigned char* const* out, unsigned char const* above, std::size_t width) {
    Quad upper(in), lower(in + 4);
    // At both ends, some rows have not begun or have already ended.
    auto const pixel = [&](unsigned row, std::size_t step, bool edge) ATR_AVX2_INLINE {
        return edge && step - row >= width ? _mm_setzero_si128() : loadPixel(in[row] + (step - row) * 4);
    };
    auto const load = [&](unsigned row, std::size_t step, bool edge) ATR_AVX2_INLINE {
        return _mm256_cvtepu8_epi16(_mm_unpacklo_epi64(
            _mm_unpacklo_epi32(pixel(row, step, edge), pixel(row + 1, step, edge)),
            _mm_unpacklo_epi32(pixel(row + 2, step, edge), pixel(row + 3, step, edge))));
    };
    auto const store = [&](unsigned row, std::size_t step, bool edge, int value) ATR_AVX2_INLINE {
        if (!edge || step - row < width) std::memcpy(out[row] + (step - row) * 4, &value, 4);
    };
    auto const decode = [&](std::size_t step, bool edge) ATR_AVX2_INLINE {
        // Every row gets the last pixel of the row above it, before that moves on.
        auto const first = edge && step >= width ? _mm_setzero_si128() : loadWide(above + step * 4);
        auto const fromUpper = _mm256_permute4x64_epi64(upper.left, _MM_SHUFFLE(2, 1, 0, 3));
        auto const fromLower = _mm256_permute4x64_epi64(lower.left, _MM_SHUFFLE(2, 1, 0, 3));
        upper.decode(load(0, step, edge), _mm256_blend_epi32(fromUpper, _mm256_castsi128_si256(first), 3));
        lower.decode(load(4, step, edge), _mm256_blend_epi32(fromLower, fromUpper, 3));
        auto const packed = _mm256_packus_epi16(upper.left, lower.left);
        auto const a = _mm256_castsi256_si128(packed), b = _mm256_extracti128_si256(packed, 1);
        store(0, step, edge, _mm_cvtsi128_si32(a)); store(1, step, edge, _mm_extract_epi32(a, 1));
        store(2, step, edge, _mm_cvtsi128_si32(b)); store(3, step, edge, _mm_extract_epi32(b, 1));
        store(4, step, edge, _mm_extract_epi32(a, 2)); store(5, step, edge, _mm_extract_epi32(a, 3));
        store(6, step, edge, _mm_extract_epi32(b, 2)); store(7, step, edge, _mm_extract_epi32(b, 3));
    };
    std::size_t step = 0;
    for (; step < kWideLanes - 1; ++step) decode(step, true);
    for (; step < width; ++step) decode(step, false);
    for (; step < width + kWideLanes - 1; ++step) decode(step, true);
}

void decodeRow(unsigned char filter, unsigned char const* in, unsigned char const* above,
    unsigned char* out, std::size_t width) {
    auto const bytes = width * 4;
    if (filter == None) {
        std::memcpy(out, in, bytes);
    } else if (filter == Up) {
        std::size_t i = 0;
        for (; i + 16 <= bytes; i += 16) _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_add_epi8(
            _mm_loadu_si128(reinterpret_cast<__m128i const*>(in + i)),
            _mm_loadu_si128(reinterpret_cast<__m128i const*>(above + i))));
        for (; i < bytes; ++i) out[i] = static_cast<unsigned char>(in[i] + above[i]);
    } else if (filter == Average) {
        auto left = _mm_setzero_si128();
        for (std::size_t i = 0; i < bytes; i += 4) {
            auto const up = loadPixel(above + i);
            // The instruction rounds up, but PNG rounds down.
            auto const average = _mm_sub_epi8(_mm_avg_epu8(left, up),
                _mm_and_si128(_mm_xor_si128(left, up), _mm_set1_epi8(1)));
            left = _mm_add_epi8(loadPixel(in + i), average);
            storePixel(out + i, left);
        }
    } else {
        Lane row(filter, in, out);
        for (std::size_t at = 0; at < width; ++at) row.decode(at, loadWide(above + at * 4));
    }
}

/** Decoding overwrites the filtered rows, which therefore start this far behind. */
std::size_t headStart(unsigned width) { return std::size_t(width) * 4 * kWideLanes; }

} // namespace

bool& usesAvx2() {
    static bool available = IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE);
    return available;
}

PngDecoder::PngDecoder() : m_decompressor(libdeflate_alloc_decompressor()) {}
PngDecoder::~PngDecoder() { libdeflate_free_decompressor(m_decompressor); }

PngDecoder::Header PngDecoder::readHeader(std::string_view encoded) {
    // The signature, then a 13 byte IHDR chunk.
    if (encoded.size() < 33 || !encoded.starts_with(kSignature) || encoded.substr(12, 4) != "IHDR"
        || bigEndian(encoded.data() + 8) != 13) return {};
    auto const width = bigEndian(encoded.data() + 16), height = bigEndian(encoded.data() + 20);
    constexpr std::string_view rgba("\x08\x06\x00\x00\x00", 5);
    if (encoded.substr(24, 5) != rgba || !width || !height || width > 65536 || height > 65536) return {};
    return {Status::Ok, width, height};
}

std::size_t PngDecoder::bufferSize(unsigned width, unsigned height) {
    return headStart(width) + (std::size_t(width) * 4 + 1) * height;
}

PngDecoder::Status PngDecoder::decode(std::string_view encoded, Header const& header, unsigned char* buffer) {
    if (!m_decompressor) return Status::Unsupported;
    // The compressed data is usually split into many chunks.
    m_compressed.clear();
    std::string_view compressed;
    for (std::size_t at = kSignature.size(); encoded.size() - at >= 12;) {
        std::size_t const length = bigEndian(encoded.data() + at);
        if (encoded.size() - at - 12 < length) return Status::Damaged;
        auto const type = encoded.substr(at + 4, 4);
        if (type == "IEND") break;
        if (type == "IDAT") {
            auto const data = encoded.substr(at + 8, length);
            if (compressed.empty()) compressed = data;
            else {
                if (m_compressed.empty()) {
                    m_compressed.reserve(encoded.size());
                    m_compressed = compressed;
                }
                m_compressed += data;
            }
        }
        at += length + 12;
    }
    if (!m_compressed.empty()) compressed = m_compressed;

    std::size_t const width = header.width, height = header.height, stride = width * 4;
    auto const filtered = buffer + headStart(header.width);
    // This also verifies the checksum of the pixels.
    auto const result = libdeflate_zlib_decompress(m_decompressor, compressed.data(), compressed.size(),
        filtered, (stride + 1) * height, nullptr);
    // The game and Windows ignore data after the last row.
    if (result == LIBDEFLATE_INSUFFICIENT_SPACE) return Status::Unsupported;
    if (result != LIBDEFLATE_SUCCESS) return Status::Damaged;

    std::vector<unsigned char> const zero(stride);
    auto const source = [&](std::size_t y) { return filtered + y * (stride + 1); };
    auto const wide = usesAvx2();
    for (std::size_t y = 0; y < height;) {
        auto const above = y ? buffer + (y - 1) * stride : zero.data();
        if (wide && y + kWideLanes <= height) {
            unsigned char const* in[kWideLanes];
            unsigned char* out[kWideLanes];
            unsigned slow = 0;
            for (std::size_t i = 0; i < kWideLanes; ++i) {
                auto const filter = *source(y + i);
                if (filter > Paeth) return Status::Damaged;
                slow += filter != None && filter != Up;
                in[i] = source(y + i) + 1;
                out[i] = buffer + (y + i) * stride;
            }
            if (slow >= 2) {
                decodeWide(in, out, above, width);
                y += kWideLanes;
                continue;
            }
        }
        // Rows which do not depend on their own pixels are faster one by one.
        unsigned dependent = 0;
        bool together = y + kLanes <= height;
        for (std::size_t i = 0; together && i < kLanes; ++i) {
            auto const filter = *source(y + i);
            if (filter > Paeth) return Status::Damaged;
            together = filter != Average;
            dependent += filter == Sub || filter == Paeth;
        }
        if (together && dependent >= 2) {
            auto const lane = [&](std::size_t i) {
                return Lane(*source(y + i), source(y + i) + 1, buffer + (y + i) * stride);
            };
            Lane rows[kLanes] = {lane(0), lane(1), lane(2), lane(3)};
            decodeRows(rows, above, width);
            y += kLanes;
            continue;
        }
        auto const filter = *source(y);
        if (filter > Paeth) return Status::Damaged;
        decodeRow(filter, source(y) + 1, above, buffer + y * stride, width);
        ++y;
    }
    return Status::Ok;
}

}
