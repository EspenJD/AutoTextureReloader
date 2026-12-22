#pragma once

#include <Windows.h>
#include <cstdint>
#include <filesystem>

namespace atr {
// File identity and NTFS change time also detect atomic saves and overwrites
// whose writer restores the public last-write timestamp. Metadata is queried
// only for changed/pending assets, never by the main-thread idle tick.
struct FileVersion {
    bool exists = false;
    std::uint64_t identity = 0, size = 0;
    std::int64_t writeTime = 0, changeTime = 0;
    friend bool operator==(FileVersion const&, FileVersion const&) = default;
};

inline FileVersion fileVersion(std::filesystem::path const& path) {
    auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    auto ok = GetFileInformationByHandle(handle, &info)
        && GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic));
    CloseHandle(handle);
    if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return {true,
        (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow,
        (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow,
        basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart};
}
}
