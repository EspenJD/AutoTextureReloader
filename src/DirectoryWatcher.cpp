#include "DirectoryWatcher.hpp"
#include <Windows.h>
#include <array>
#include <chrono>
#include <cwctype>
#include <map>
#include <stdexcept>

namespace atr {
DirectoryWatcher::DirectoryWatcher(std::filesystem::path root) : m_root(std::move(root)) {
    m_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stop) throw std::runtime_error("Cannot create resource watcher stop event");
    try { m_thread = std::thread(&DirectoryWatcher::run, this); }
    catch (...) { CloseHandle(m_stop); throw; }
}
DirectoryWatcher::~DirectoryWatcher() {
    SetEvent(m_stop);
    if (m_thread.joinable()) m_thread.join();
    CloseHandle(m_stop);
}
std::vector<std::filesystem::path> DirectoryWatcher::takeChanged() {
    std::lock_guard lock(m_mutex);
    auto paths = std::move(m_ready);
    m_ready.clear();
    return paths;
}
void DirectoryWatcher::run() noexcept {
    struct Handle {
        HANDLE value = INVALID_HANDLE_VALUE;
        ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    };
    while (WaitForSingleObject(m_stop, 0) != WAIT_OBJECT_0) {
    try {
        Handle directory{CreateFileW(m_root.c_str(), FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr)};
        Handle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
        if (directory.value == INVALID_HANDLE_VALUE || !ready.value) {
            throw std::runtime_error("Cannot open Resources change notifications");
        }
        alignas(FILE_NOTIFY_INFORMATION) std::array<unsigned char, 64 * 1024> buffer{};
        OVERLAPPED io{};
        io.hEvent = ready.value;
        bool outstanding = false;
        struct Cancel {
            HANDLE directory; OVERLAPPED* io; bool& outstanding;
            ~Cancel() {
                if (!outstanding) return;
                CancelIoEx(directory, io);
                DWORD bytes{};
                GetOverlappedResult(directory, io, &bytes, TRUE);
            }
        } cancel{directory.value, &io, outstanding};
        using Clock = std::chrono::steady_clock;
        std::map<std::filesystem::path, Clock::time_point> pending;
        while (WaitForSingleObject(m_stop, 0) != WAIT_OBJECT_0) {
            if (!outstanding) {
                ResetEvent(ready.value);
                constexpr DWORD flags = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME
                    | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION;
                if (!ReadDirectoryChangesW(directory.value, buffer.data(), static_cast<DWORD>(buffer.size()),
                    TRUE, flags, nullptr, &io, nullptr)) break;
                outstanding = true;
            }
            HANDLE events[] = {m_stop, ready.value};
            auto wait = WaitForMultipleObjects(2, events, FALSE, 100);
            if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) break;
            if (wait == WAIT_OBJECT_0 + 1) {
                DWORD bytes{};
                auto success = GetOverlappedResult(directory.value, &io, &bytes, FALSE);
                outstanding = false;
                if (!success || !bytes) pending[{}] = Clock::now();
                else {
                    DWORD offset = 0;
                    while (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= bytes) {
                        auto record = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(buffer.data() + offset);
                        if (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) + record->FileNameLength > bytes) break;
                        std::wstring relative(record->FileName, record->FileNameLength / sizeof(wchar_t));
                        auto file = (m_root / relative).lexically_normal();
                        auto native = file.native();
                        for (auto& c : native) c = std::towlower(c);
                        file = std::filesystem::path(native);
                        auto ext = file.extension().native();
                        if (ext == L".png" || ext == L".plist" || ext == L".jpg" || ext == L".jpeg") {
                            pending[file] = Clock::now();
                        } else if (ext.empty() && record->Action != FILE_ACTION_MODIFIED) {
                            // A directory rename can change many paths at once.
                            // Parent-directory metadata also changes on normal
                            // file creation; that does not require reconciliation.
                            pending[{}] = Clock::now();
                        }
                        if (!record->NextEntryOffset || record->NextEntryOffset > bytes - offset) break;
                        offset += record->NextEntryOffset;
                    }
                }
            }
            auto now = Clock::now();
            std::lock_guard lock(m_mutex);
            for (auto it = pending.begin(); it != pending.end();) {
                if (now - it->second >= std::chrono::milliseconds(400)) {
                    m_ready.push_back(it->first);
                    it = pending.erase(it);
                } else ++it;
            }
        }
    } catch (...) {
        // Never unwind from the worker into the host game. Reopen the root
        // after a transient failure, including replacement of the directory.
    }
    if (WaitForSingleObject(m_stop, 0) == WAIT_OBJECT_0) break;
    try {
        std::lock_guard lock(m_mutex);
        m_ready.push_back({});
    } catch (...) {}
    if (WaitForSingleObject(m_stop, 1000) == WAIT_OBJECT_0) break;
    }
}
}
