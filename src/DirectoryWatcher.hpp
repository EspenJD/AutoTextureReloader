#pragma once

#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

namespace atr {
// Watches the entire Resources tree without repeatedly enumerating thousands
// of icon files. An empty filename event requests reconciliation after overflow.
class DirectoryWatcher {
public:
    explicit DirectoryWatcher(std::filesystem::path root);
    ~DirectoryWatcher();
    DirectoryWatcher(DirectoryWatcher const&) = delete;
    DirectoryWatcher& operator=(DirectoryWatcher const&) = delete;
    std::vector<std::filesystem::path> takeChanged();
private:
    void run() noexcept;
    std::filesystem::path m_root;
    void* m_stop = nullptr;
    std::mutex m_mutex;
    std::vector<std::filesystem::path> m_ready;
    std::thread m_thread;
};
}
