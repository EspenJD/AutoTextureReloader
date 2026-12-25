#pragma once

#include "FileKey.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace atr {

struct FileEvent {
    std::filesystem::path path;
    FileKey key;
    // The file appeared or disappeared, so cached path lookups may be stale.
    bool structural = false;
    // When it was noticed, which can be a while before the next frame.
    std::chrono::steady_clock::time_point time = std::chrono::steady_clock::now();
};

/**
 * Reports changed images and plists below a directory as they happen, from one
 * background thread. Windows notifications are the primary source; an
 * occasional comparison of file times recovers changes they miss, such as
 * buffer overflows and renamed directories.
 */
class DirectoryWatcher final {
public:
    explicit DirectoryWatcher(std::filesystem::path root,
        std::chrono::milliseconds rescanInterval = std::chrono::seconds(5));
    ~DirectoryWatcher();
    DirectoryWatcher(DirectoryWatcher const&) = delete;
    DirectoryWatcher& operator=(DirectoryWatcher const&) = delete;

    /** Cheap enough to call every frame. */
    bool hasChanges() const noexcept { return m_ready.load(std::memory_order_acquire); }
    /** Take the changes since the last call. The same file can occur repeatedly. */
    std::vector<FileEvent> takeChanges();
    /** Block until files present now are known, so later edits are noticed. */
    void waitUntilReady();

private:
    struct Stamp {
        std::uint64_t size = 0, writeTime = 0;
        friend bool operator==(Stamp const&, Stamp const&) = default;
    };
    struct Known {
        Stamp stamp;
        // The last rescan which saw this file.
        std::uint64_t scan = 0;
    };

    void run() noexcept;
    void watch();
    bool readNotifications(unsigned char const* buffer, std::size_t bytes);
    void changed(std::filesystem::path path, bool structural);
    void removed(std::unordered_set<FileKey> const& directories);
    void rememberFolders(std::wstring_view file);
    void rescan(bool report);
    static bool stampOf(std::filesystem::path const& path, Stamp& stamp);
    void publish();

    std::filesystem::path m_root;
    std::chrono::milliseconds m_rescanInterval;
    void* m_stop = nullptr;

    // Used by the watcher thread only.
    std::unordered_map<FileKey, Known> m_known;
    // Every folder which contains known files, or did so once.
    std::set<FileKey, std::less<>> m_folders;
    std::uint64_t m_scan = 0;
    std::vector<FileEvent> m_found;

    std::mutex m_mutex;
    std::vector<FileEvent> m_changes;
    std::atomic_bool m_ready = false;
    std::atomic_bool m_started = false;
    // Last, so that the thread only starts once everything else exists.
    std::thread m_thread;
};

}
