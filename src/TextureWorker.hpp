#pragma once

#include "FileVersion.hpp"
#include "TextureReload.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

namespace atr {

struct TextureWorkResult {
    std::filesystem::path path;
    std::uint64_t generation = 0;
    FileVersion version{};
    ReloadResult result{ReloadStatus::Retry, {}};
    PreparedTexture image{};
};

// A single bounded decode worker. The game thread owns all Cocos/OpenGL
// objects; only paths, scalar settings, bytes, and FileVersion values cross
// the worker boundary.
class TextureWorker final {
public:
    explicit TextureWorker(std::size_t maxPendingPaths = 8);
    ~TextureWorker();

    TextureWorker(TextureWorker const&) = delete;
    TextureWorker& operator=(TextureWorker const&) = delete;

    // Coalesces a pending request for the same path. The request starts on the
    // worker and never retains game objects. false only means the worker is
    // stopping or the path is empty.
    bool request(std::filesystem::path path, std::uint64_t generation,
        bool targetPremultiplied, unsigned maxTextureSize);

    // Returns the newest completed result, if one is available. The queue is
    // intentionally one result deep so decoded pixel memory remains bounded.
    std::optional<TextureWorkResult> takeReady();

    // Invalidates the active decode and clears both pending and completed
    // results. The active WIC call is allowed to finish, but its result is
    // discarded by the epoch check before it can be published.
    void clear();

private:
    struct Pending {
        std::uint64_t generation = 0;
        bool targetPremultiplied = false;
        unsigned maxTextureSize = 0;
        std::uint64_t epoch = 0;
    };

    void run() noexcept;

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::map<std::filesystem::path, Pending> m_pending;
    std::optional<TextureWorkResult> m_ready;
    std::size_t m_maxPendingPaths;
    std::uint64_t m_epoch = 1;
    bool m_stopping = false;
    // Keep the thread last: its constructor may run immediately, so every
    // state field it reads must already have been initialized.
    std::thread m_thread;
};

}
