#include "FileRead.hpp"

#include <Windows.h>
#include <algorithm>

namespace atr {
namespace {
constexpr std::uint64_t kMaxFileBytes = 256ull * 1024 * 1024;

struct File {
    HANDLE handle;
    explicit File(std::filesystem::path const& path, DWORD access)
      : handle(CreateFileW(path.c_str(), access,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)) {}
    ~File() { if (*this) CloseHandle(handle); }
    File(File const&) = delete;
    File& operator=(File const&) = delete;
    explicit operator bool() const { return handle != INVALID_HANDLE_VALUE; }
};

bool versionOf(HANDLE handle, FileVersion& version) {
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandle(handle, &info)
        || !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))
        || (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    version = {
        (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow,
        (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow,
        basic.LastWriteTime.QuadPart, basic.ChangeTime.QuadPart};
    return true;
}
}

ReadStatus readFile(std::filesystem::path const& path, std::string& bytes, FileVersion& version) {
    bytes.clear();
    File file(path, GENERIC_READ);
    if (!file) {
        auto const error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? ReadStatus::Missing : ReadStatus::Busy;
    }
    if (!versionOf(file.handle, version) || !version.size || version.size > kMaxFileBytes)
        return ReadStatus::Busy;

    bytes.resize(static_cast<std::size_t>(version.size));
    std::size_t position = 0;
    while (position < bytes.size()) {
        auto const chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - position, 1u << 26));
        DWORD read = 0;
        if (!ReadFile(file.handle, bytes.data() + position, chunk, &read, nullptr) || !read)
            return ReadStatus::Busy;
        position += read;
    }
    FileVersion after;
    return versionOf(file.handle, after) && after == version ? ReadStatus::Ok : ReadStatus::Busy;
}

bool readVersion(std::filesystem::path const& path, FileVersion& version) {
    File file(path, FILE_READ_ATTRIBUTES);
    return file && versionOf(file.handle, version);
}

}
