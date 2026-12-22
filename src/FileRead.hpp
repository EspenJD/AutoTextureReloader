#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace atr {

/** Identifies one saved state of a file, even when a writer restores its timestamp. */
struct FileVersion {
    std::uint64_t identity = 0, size = 0;
    std::int64_t writeTime = 0, changeTime = 0;
    friend bool operator==(FileVersion const&, FileVersion const&) = default;
};

enum class ReadStatus {
    Ok,
    Missing,
    // Empty, locked, too large, or changed while it was being read.
    Busy,
};

/**
 * Read a complete file without locking out other programs. An editor may write,
 * replace or delete the file at any moment, so callers must still check that
 * the content itself is complete.
 */
ReadStatus readFile(std::filesystem::path const& path, std::string& bytes, FileVersion& version);

/** The current version without reading the content; false when it is unavailable. */
bool readVersion(std::filesystem::path const& path, FileVersion& version);

}
