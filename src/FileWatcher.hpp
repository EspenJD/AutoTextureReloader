#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

namespace atr {

/**
 * Watches a set of files from a polling worker and reports stable changes.
 *
 * Files are sampled off the calling thread.  A change must produce the same
 * observation for the debounce interval before it is reported, which avoids
 * trying to load a texture while another process is still writing it.  The
 * first observation of a watched path establishes its baseline and is not
 * reported as a change.
 *
 * On Windows, a file handle supplies its object identity and change time in
 * addition to size. This detects an atomic replacement or same-size overwrite
 * even when a tool restores the user-visible last-write timestamp. Portable
 * builds use the standard size and last-write metadata available to C++20.
 */
class FileWatcher {
public:
    using path = std::filesystem::path;
    using milliseconds = std::chrono::milliseconds;

    explicit FileWatcher(milliseconds pollInterval = milliseconds{200},
                         milliseconds debounce = milliseconds{400},
                         std::size_t maxRetries = 8);
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;
    FileWatcher(FileWatcher&&) = delete;
    FileWatcher& operator=(FileWatcher&&) = delete;

    /**
     * Replaces the watched path set.
     *
     * Existing paths retain their baseline and retry state when the same path
     * is supplied again.  Paths removed from the set stop producing events;
     * adding one later starts a fresh baseline observation.
     */
    void setPaths(std::vector<path> paths);

    /**
     * Takes and clears all currently queued paths, coalesced by path.
     */
    [[nodiscard]] std::vector<path> takeChanged();

    /**
     * Requeues a failed load for a watched path, up to maxRetries times for
     * the current file version.  A newer file observation resets this bound.
     * Returns false when the path is not watched or its retry budget is spent.
     */
    [[nodiscard]] bool retry(const path& file);

private:
    struct Snapshot {
        enum class Kind : std::uint8_t {
            missing,
            regularFile,
            other,
        };

        Kind kind = Kind::missing;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type writeTime{};
        // On Windows these identify an individual file object and its last
        // metadata change. They catch same-size overwrites even when a tool
        // restores the user-visible last-write timestamp. They remain zero
        // on the portable metadata-only fallback.
        std::uint64_t fileIdentity = 0;
        std::int64_t changeTime = 0;

        friend bool operator==(const Snapshot& lhs, const Snapshot& rhs) {
            return lhs.kind == rhs.kind && lhs.size == rhs.size &&
                   lhs.writeTime == rhs.writeTime &&
                   lhs.fileIdentity == rhs.fileIdentity &&
                   lhs.changeTime == rhs.changeTime;
        }

        friend bool operator!=(const Snapshot& lhs, const Snapshot& rhs) {
            return !(lhs == rhs);
        }
    };

    struct Entry {
        std::uint64_t identity = 0;
        bool hasBaseline = false;
        Snapshot baseline{};
        std::optional<Snapshot> candidate;
        std::chrono::steady_clock::time_point candidateSince{};
        std::size_t retries = 0;
        bool retryScheduled = false;
        std::chrono::steady_clock::time_point retryAt{};
    };

    struct PollTarget {
        path file;
        std::uint64_t identity = 0;
    };

    static path normalizePath(const path& file);
    static std::optional<Snapshot> captureSnapshot(const path& file);

    void run() noexcept;
    void pollOnce();
    void enqueueChangedLocked(const path& file);

    milliseconds pollInterval_;
    milliseconds debounce_;
    std::size_t maxRetries_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::uint64_t nextIdentity_ = 1;
    std::map<path, Entry> entries_;
    std::deque<path> changed_;
    std::set<path> queued_;
    std::thread worker_;
};

} // namespace atr
