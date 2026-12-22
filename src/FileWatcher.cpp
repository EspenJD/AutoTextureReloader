#include "FileWatcher.hpp"

#include <algorithm>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace atr {

FileWatcher::FileWatcher(milliseconds pollInterval,
                         milliseconds debounce,
                         std::size_t maxRetries)
    : pollInterval_(pollInterval > milliseconds::zero() ? pollInterval
                                                         : milliseconds{1}),
      debounce_(debounce >= milliseconds::zero() ? debounce
                                                  : milliseconds::zero()),
      maxRetries_(maxRetries),
      worker_(&FileWatcher::run, this) {}

FileWatcher::~FileWatcher() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void FileWatcher::setPaths(std::vector<path> paths) {
    std::set<path> desired;
    for (const auto& file : paths) {
        if (!file.empty()) {
            desired.insert(normalizePath(file));
        }
    }

    {
        std::lock_guard lock(mutex_);

        for (auto it = entries_.begin(); it != entries_.end();) {
            if (!desired.contains(it->first)) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }

        for (const auto& file : desired) {
            if (!entries_.contains(file)) {
                Entry entry;
                entry.identity = nextIdentity_++;
                entries_.emplace(file, entry);
            }
        }

        // A removal also invalidates an event that was queued before the
        // removal.  Keeping that stale event would make a later takeChanged()
        // report a path that is no longer watched.
        for (auto it = changed_.begin(); it != changed_.end();) {
            if (!desired.contains(*it)) {
                queued_.erase(*it);
                it = changed_.erase(it);
            } else {
                ++it;
            }
        }
    }

    wake_.notify_all();
}

std::vector<FileWatcher::path> FileWatcher::takeChanged() {
    std::vector<path> changed;
    std::lock_guard lock(mutex_);
    changed.reserve(changed_.size());
    while (!changed_.empty()) {
        changed.push_back(std::move(changed_.front()));
        changed_.pop_front();
    }
    for (const auto& file : changed) {
        queued_.erase(file);
    }
    return changed;
}

bool FileWatcher::retry(const path& file) {
    const auto normalized = normalizePath(file);
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(normalized);
    if (it == entries_.end() || it->second.retries >= maxRetries_ ||
        it->second.retryScheduled) {
        return false;
    }

    ++it->second.retries;
    it->second.retryScheduled = true;
    // Give the writer at least one debounce window to finish a save before a
    // failed decode is retried. The poll interval keeps a zero-debounce test
    // configuration from repeatedly retrying in the same worker turn.
    const auto retryDelay = std::max(debounce_, pollInterval_);
    it->second.retryAt = std::chrono::steady_clock::now() + retryDelay;
    return true;
}

FileWatcher::path FileWatcher::normalizePath(const path& file) {
    std::error_code error;
    const auto absolute = std::filesystem::absolute(file, error);
    if (!error) {
        return absolute.lexically_normal();
    }
    return file.lexically_normal();
}

std::optional<FileWatcher::Snapshot> FileWatcher::captureSnapshot(const path& file) {
#ifdef _WIN32
    struct HandleGuard {
        HANDLE value = INVALID_HANDLE_VALUE;
        ~HandleGuard() {
            if (value != INVALID_HANDLE_VALUE) {
                CloseHandle(value);
            }
        }
    };

    try {
        HandleGuard handle{CreateFileW(
            file.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr)};
        if (handle.value == INVALID_HANDLE_VALUE) {
            switch (GetLastError()) {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
            case ERROR_INVALID_NAME:
            case ERROR_BAD_NETPATH:
                return Snapshot{};
            default:
                return std::nullopt;
            }
        }

        BY_HANDLE_FILE_INFORMATION fileInfo{};
        if (!GetFileInformationByHandle(handle.value, &fileInfo)) {
            return std::nullopt;
        }

        FILE_BASIC_INFO basicInfo{};
        if (!GetFileInformationByHandleEx(handle.value, FileBasicInfo,
                                          &basicInfo, sizeof(basicInfo))) {
            return std::nullopt;
        }

        Snapshot snapshot;
        snapshot.kind = (fileInfo.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                            ? Snapshot::Kind::other
                            : Snapshot::Kind::regularFile;
        snapshot.size = (static_cast<std::uintmax_t>(fileInfo.nFileSizeHigh) << 32) |
                        static_cast<std::uintmax_t>(fileInfo.nFileSizeLow);
        const auto volume = static_cast<std::uint64_t>(fileInfo.dwVolumeSerialNumber);
        const auto indexHigh = static_cast<std::uint64_t>(fileInfo.nFileIndexHigh);
        const auto indexLow = static_cast<std::uint64_t>(fileInfo.nFileIndexLow);
        snapshot.fileIdentity = (volume << 32) ^
                                (indexHigh * 0x9E3779B185EBCA87ull) ^ indexLow;
        snapshot.changeTime = static_cast<std::int64_t>(basicInfo.ChangeTime.QuadPart);
        return snapshot;
    } catch (...) {
        return std::nullopt;
    }
#else
    try {
        std::error_code error;
        const auto status = std::filesystem::status(file, error);
        if (error) {
            if (error == std::errc::no_such_file_or_directory) {
                return Snapshot{};
            }
            return std::nullopt;
        }
        if (!std::filesystem::exists(status)) {
            return Snapshot{};
        }

        auto writeTime = std::filesystem::last_write_time(file, error);
        if (error) {
            return std::nullopt;
        }

        if (!std::filesystem::is_regular_file(status)) {
            Snapshot snapshot;
            snapshot.kind = Snapshot::Kind::other;
            snapshot.writeTime = writeTime;
            return snapshot;
        }

        const auto size = std::filesystem::file_size(file, error);
        if (error) {
            return std::nullopt;
        }

        Snapshot snapshot;
        snapshot.kind = Snapshot::Kind::regularFile;
        snapshot.size = size;
        snapshot.writeTime = writeTime;
        return snapshot;
    } catch (...) {
        // A file can disappear or be replaced between any two filesystem
        // operations.  The next poll will get a clean observation.
        return std::nullopt;
    }
#endif
}

void FileWatcher::run() noexcept {
    try {
        for (;;) {
            {
                std::lock_guard lock(mutex_);
                if (stopping_) {
                    return;
                }
            }

            try {
                pollOnce();
            } catch (...) {
                // A problem with one poll must not terminate the watcher.
                // Per-file filesystem errors are already handled by
                // captureSnapshot, but this also contains unexpected STL or
                // platform errors.
            }

            std::unique_lock lock(mutex_);
            if (stopping_) {
                return;
            }
            wake_.wait_for(lock, pollInterval_, [this] { return stopping_; });
            if (stopping_) {
                return;
            }
        }
    } catch (...) {
        // Keep the destructor's join path safe even if a platform primitive
        // unexpectedly throws outside the regular poll body.
    }
}

void FileWatcher::pollOnce() {
    std::vector<PollTarget> targets;
    {
        std::lock_guard lock(mutex_);
        targets.reserve(entries_.size());
        for (const auto& [file, entry] : entries_) {
            targets.push_back(PollTarget{file, entry.identity});
        }
    }

    for (const auto& target : targets) {
        const auto snapshot = captureSnapshot(target.file);
        const auto observedAt = std::chrono::steady_clock::now();

        std::lock_guard lock(mutex_);
        const auto it = entries_.find(target.file);
        if (it == entries_.end() || it->second.identity != target.identity) {
            continue;
        }

        auto& entry = it->second;
        if (!snapshot) {
            // Do not let a transient read failure age a candidate into a
            // notification.  A complete observation on the next poll starts
            // the debounce interval again.
            entry.candidate.reset();
            continue;
        }

        if (!entry.hasBaseline) {
            entry.baseline = *snapshot;
            entry.hasBaseline = true;
            entry.candidate.reset();
            entry.retries = 0;
            entry.retryScheduled = false;
            continue;
        }

        if (*snapshot == entry.baseline) {
            entry.candidate.reset();
            if (entry.retryScheduled && observedAt >= entry.retryAt) {
                entry.retryScheduled = false;
                enqueueChangedLocked(target.file);
            }
            continue;
        }

        if (!entry.candidate || *entry.candidate != *snapshot) {
            entry.candidate = *snapshot;
            entry.candidateSince = observedAt;
            continue;
        }

        if (observedAt - entry.candidateSince >= debounce_) {
            entry.baseline = *snapshot;
            entry.candidate.reset();
            entry.retries = 0;
            entry.retryScheduled = false;
            enqueueChangedLocked(target.file);
        }
    }
}

void FileWatcher::enqueueChangedLocked(const path& file) {
    if (queued_.insert(file).second) {
        changed_.push_back(file);
    }
}

} // namespace atr
