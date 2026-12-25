#include "DirectoryWatcher.hpp"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <utility>

namespace atr {
namespace {
using Clock = std::chrono::steady_clock;

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (*this) CloseHandle(value); }
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
};

std::uint64_t join(DWORD high, DWORD low) { return (std::uint64_t(high) << 32) | low; }

bool isWatched(std::wstring_view key) { return isPlistKey(key) || isImageKey(key); }

/** Append a file name to a directory key. */
void appendFolded(FileKey& key, std::wstring_view name) {
    if (!key.ends_with(L'\\')) key += L'\\';
    auto const at = key.size();
    key.append(name);
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, name.data(), static_cast<int>(name.size()),
        key.data() + at, static_cast<int>(name.size()), nullptr, nullptr, 0);
}

/**
 * Visit every watched file below directory, without opening any of them. The
 * directory's key is extended in place, which keeps this to about one string
 * comparison per file even for tens of thousands of files.
 */
template <class Visit>
void forEachFile(std::filesystem::path const& directory, FileKey& key, Visit&& visit, unsigned depth = 0) {
    WIN32_FIND_DATAW data;
    auto const search = FindFirstFileExW((directory / L"*").c_str(), FindExInfoBasic, &data,
        FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (search == INVALID_HANDLE_VALUE) return;
    auto const parent = key.size();
    do {
        std::wstring_view const name = data.cFileName;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // Links could lead back to a parent directory. The folders which
            // OneDrive synchronizes look similar but are ordinary ones.
            auto const link = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                && IsReparseTagNameSurrogate(data.dwReserved0);
            if (name == L"." || name == L".." || depth >= 32 || link) continue;
            appendFolded(key, name);
            forEachFile(directory / name, key, visit, depth + 1);
        } else {
            appendFolded(key, name);
            if (isWatched(key)) visit(directory, key, data);
        }
        key.resize(parent);
    } while (FindNextFileW(search, &data));
    FindClose(search);
}
}

DirectoryWatcher::DirectoryWatcher(std::filesystem::path root, std::chrono::milliseconds rescanInterval)
  : m_root(std::move(root)), m_rescanInterval(rescanInterval),
    m_stop(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
    if (!m_stop) throw std::runtime_error("cannot create the resource watcher's stop event");
    try { m_thread = std::thread(&DirectoryWatcher::run, this); }
    catch (...) { CloseHandle(m_stop); throw; }
}

DirectoryWatcher::~DirectoryWatcher() {
    SetEvent(m_stop);
    m_thread.join();
    CloseHandle(m_stop);
}

std::vector<FileEvent> DirectoryWatcher::takeChanges() {
    std::lock_guard lock(m_mutex);
    m_ready.store(false, std::memory_order_relaxed);
    return std::exchange(m_changes, {});
}

void DirectoryWatcher::waitUntilReady() { m_started.wait(false); }

void DirectoryWatcher::publish() {
    if (m_found.empty()) return;
    {
        std::lock_guard lock(m_mutex);
        m_changes.insert(m_changes.end(),
            std::make_move_iterator(m_found.begin()), std::make_move_iterator(m_found.end()));
        m_ready.store(true, std::memory_order_release);
    }
    m_found.clear();
}

void DirectoryWatcher::run() noexcept {
    for (bool first = true;; first = false) {
        try {
            if (first) rescan(false);
            watch();
        } catch (...) {
            // Out of memory, or the directory is gone. Keep what was found and
            // start over; the rescan reports whatever happened meanwhile.
        }
        m_started = true;
        m_started.notify_all();
        if (WaitForSingleObject(m_stop, 1000) == WAIT_OBJECT_0) return;
        try { rescan(true); publish(); } catch (...) {}
    }
}

void DirectoryWatcher::watch() {
    Handle directory{CreateFileW(m_root.c_str(), FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr)};
    Handle signal{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (!directory || !signal) return;

    alignas(FILE_NOTIFY_INFORMATION) unsigned char buffer[64 * 1024];
    struct Request {
        HANDLE directory;
        OVERLAPPED io{};
        bool active = false;
        ~Request() {
            // Windows writes to buffer until the request has really ended.
            DWORD bytes = 0;
            if (active && CancelIoEx(directory, &io)) GetOverlappedResult(directory, &io, &bytes, TRUE);
        }
    } request{directory.value};
    request.io.hEvent = signal.value;

    auto nextRescan = Clock::now() + m_rescanInterval;
    bool first = true;
    for (;;) {
        ResetEvent(signal.value);
        constexpr DWORD kChanges = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME
            | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION;
        if (!ReadDirectoryChangesW(directory.value, buffer, sizeof(buffer), TRUE, kChanges, nullptr,
                &request.io, nullptr)) return;
        request.active = true;
        if (first) {
            // Cover the time between the snapshot and this first request.
            first = false;
            rescan(true);
            publish();
            m_started = true;
            m_started.notify_all();
        }
        for (;;) {
            auto const wait = std::chrono::duration_cast<std::chrono::milliseconds>(nextRescan - Clock::now()).count();
            HANDLE const events[] = {m_stop, signal.value};
            auto const result = WaitForMultipleObjects(2, events, FALSE,
                static_cast<DWORD>(std::clamp<long long>(wait + 1, 0, 60'000)));
            if (result == WAIT_OBJECT_0 + 1) break;
            if (result != WAIT_TIMEOUT) return;
            if (Clock::now() < nextRescan) continue;
            auto const start = Clock::now();
            rescan(true);
            publish();
            // Stay below 0.5% of one core even for a huge or slow directory.
            nextRescan = Clock::now() + std::max<Clock::duration>(m_rescanInterval, (Clock::now() - start) * 200);
        }
        DWORD bytes = 0;
        auto const ok = GetOverlappedResult(directory.value, &request.io, &bytes, FALSE);
        request.active = false;
        // Zero bytes means that more changes happened than the buffer can hold.
        if (!ok || !bytes || !readNotifications(buffer, bytes)) rescan(true);
        publish();
    }
}

/** Returns false when a directory changed, so that its files must be compared. */
bool DirectoryWatcher::readNotifications(unsigned char const* buffer, std::size_t bytes) {
    bool complete = true;
    std::unordered_set<FileKey> gone;
    std::wstring_view previous;
    for (std::size_t offset = 0; offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= bytes;) {
        auto const record = reinterpret_cast<FILE_NOTIFY_INFORMATION const*>(buffer + offset);
        std::wstring_view const name(record->FileName, record->FileNameLength / sizeof(wchar_t));
        auto const structural = record->Action != FILE_ACTION_MODIFIED;
        // One save produces several identical records in a row.
        if (structural || name != previous) {
            auto path = m_root / name;
            auto key = fileKey(path);
            if (isWatched(key)) changed(std::move(path), structural);
            else if (record->Action == FILE_ACTION_REMOVED || record->Action == FILE_ACTION_RENAMED_OLD_NAME) {
                // Usually it was the temporary file of an editor.
                if (m_folders.contains(key)) gone.insert(std::move(key));
            } else if (structural) {
                auto const attributes = GetFileAttributesW(path.c_str());
                if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) complete = false;
            }
        }
        previous = name;
        if (!record->NextEntryOffset) break;
        offset += record->NextEntryOffset;
    }
    if (!gone.empty()) removed(gone);
    return complete;
}

/** Forget the files in directories which were deleted, moved or renamed. */
void DirectoryWatcher::removed(std::unordered_set<FileKey> const& directories) {
    auto const root = fileKey(m_root).size();
    std::erase_if(m_known, [&](auto const& entry) {
        auto const& key = entry.first;
        for (auto end = key.rfind(L'\\'); end != key.npos && end > root; end = key.rfind(L'\\', end - 1)) {
            if (!directories.contains(key.substr(0, end))) continue;
            m_found.push_back({key, key, true});
            return true;
        }
        return false;
    });
}

void DirectoryWatcher::rememberFolders(std::wstring_view file) {
    for (auto end = file.rfind(L'\\'); end && end != file.npos; end = file.rfind(L'\\', end - 1)) {
        auto const folder = file.substr(0, end);
        if (m_folders.contains(folder)) return;
        m_folders.emplace(folder);
    }
}

void DirectoryWatcher::changed(std::filesystem::path path, bool structural) {
    auto key = fileKey(path);
    Stamp stamp;
    if (stampOf(path, stamp)) {
        auto const added = m_known.insert_or_assign(key, Known{stamp, m_scan}).second;
        if (added) rememberFolders(key);
        structural = structural || added;
    } else {
        structural = true;
        m_known.erase(key);
    }
    m_found.push_back({std::move(path), std::move(key), structural});
}

bool DirectoryWatcher::stampOf(std::filesystem::path const& path, Stamp& stamp) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)
        || (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    stamp = {join(data.nFileSizeHigh, data.nFileSizeLow),
        join(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime)};
    return true;
}

void DirectoryWatcher::rescan(bool report) {
    auto const scan = ++m_scan;
    std::vector<std::filesystem::path> suspects;
    auto rootKey = fileKey(m_root);
    forEachFile(m_root, rootKey, [&](std::filesystem::path const& directory, FileKey const& key,
        WIN32_FIND_DATAW const& data) {
        Stamp const stamp{join(data.nFileSizeHigh, data.nFileSizeLow),
            join(data.ftLastWriteTime.dwHighDateTime, data.ftLastWriteTime.dwLowDateTime)};
        auto const known = m_known.find(key);
        if (known != m_known.end()) known->second.scan = scan;
        if (known != m_known.end() && known->second.stamp == stamp) return;
        if (report) suspects.push_back(directory / data.cFileName);
        else {
            m_known[key] = {stamp, scan};
            rememberFolders(key);
        }
    });
    std::erase_if(m_known, [&](auto const& entry) {
        Stamp stamp;
        // A directory which cannot be listed for a moment is not empty.
        if (entry.second.scan == scan || stampOf(entry.first, stamp)) return false;
        if (report) m_found.push_back({entry.first, entry.first, true});
        return true;
    });
    // Directory listings can lag behind for files which are open, so check the
    // file itself before reporting a change that was already reported.
    for (auto& path : suspects) {
        auto key = fileKey(path);
        Stamp stamp;
        if (!stampOf(path, stamp)) continue;
        auto const [known, added] = m_known.try_emplace(key, Known{stamp, scan});
        if (added) rememberFolders(key);
        if (!added && known->second.stamp == stamp) continue;
        known->second.stamp = stamp;
        m_found.push_back({std::move(path), std::move(key), added});
    }
}

}
