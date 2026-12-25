#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

struct libdeflate_decompressor;

namespace atr {

/** Whether the computer can handle twice as many pixels at once. Tests switch it off to try the other way too. */
bool& usesAvx2();

/**
 * A fast decoder for the PNGs which matter here: 8-bit RGBA without
 * interlacing, the format of every large sheet in the game. It takes less than
 * half of the time Windows needs. Anything else is left to Windows.
 */
class PngDecoder {
public:
    enum class Status { Ok, Unsupported, Damaged };
    struct Header {
        Status status = Status::Unsupported;
        unsigned width = 0, height = 0;
    };

    PngDecoder();
    ~PngDecoder();
    PngDecoder(PngDecoder const&) = delete;
    PngDecoder& operator=(PngDecoder const&) = delete;

    static Header readHeader(std::string_view encoded);
    /** The buffer that decode() needs, which is a little more than the pixels take. */
    static std::size_t bufferSize(unsigned width, unsigned height);
    /** Decode a complete file. The pixels end up tightly packed at the start of buffer. */
    Status decode(std::string_view encoded, Header const& header, unsigned char* buffer);
    /** Clearing the string would keep its memory. */
    void releaseMemory() { std::string().swap(m_compressed); }

private:
    libdeflate_decompressor* m_decompressor = nullptr;
    std::string m_compressed;
};

}
