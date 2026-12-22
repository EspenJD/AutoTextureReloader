#include "TextureWorker.hpp"

#include <Windows.h>
#include <objbase.h>

#include <algorithm>
#include <utility>

namespace {
class ComApartment {
public:
    ComApartment()
        : m_result(CoInitializeEx(nullptr, COINIT_MULTITHREADED))
        , m_uninitialize(m_result == S_OK || m_result == S_FALSE) {}

    ~ComApartment() {
        if (m_uninitialize) CoUninitialize();
    }

private:
    HRESULT m_result;
    bool m_uninitialize;
};
}

namespace atr {

TextureWorker::TextureWorker(std::size_t maxPendingPaths)
    : m_maxPendingPaths(std::max<std::size_t>(1, maxPendingPaths))
    , m_thread(&TextureWorker::run, this) {}

TextureWorker::~TextureWorker() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        ++m_epoch;
        m_pending.clear();
        m_ready.reset();
    }
    m_wake.notify_all();
    if (m_thread.joinable()) m_thread.join();
}

bool TextureWorker::request(std::filesystem::path path, std::uint64_t generation,
    bool targetPremultiplied, unsigned maxTextureSize) {
    if (path.empty()) return false;

    try {
        {
            std::lock_guard lock(m_mutex);
            if (m_stopping) return false;

            auto [it, inserted] = m_pending.insert_or_assign(std::move(path), Pending{
                generation, targetPremultiplied, maxTextureSize, m_epoch});
            (void)inserted;
            // Keep the newest request and a small bounded set of distinct paths.
            // The normal caller submits one path at a time; this protects against
            // a burst of watcher events from retaining unbounded path state.
            while (m_pending.size() > m_maxPendingPaths) {
                auto victim = m_pending.begin();
                if (victim == it) ++victim;
                if (victim == m_pending.end()) break;
                m_pending.erase(victim);
            }
        }
    } catch (...) {
        // main.cpp resets its request when admission fails. In particular,
        // do not leave a request waiting forever after an STL allocation error.
        return false;
    }
    m_wake.notify_one();
    return true;
}

std::optional<TextureWorkResult> TextureWorker::takeReady() {
    std::lock_guard lock(m_mutex);
    if (!m_ready) return std::nullopt;
    auto result = std::move(m_ready);
    m_ready.reset();
    return result;
}

void TextureWorker::clear() {
    {
        std::lock_guard lock(m_mutex);
        ++m_epoch;
        m_pending.clear();
        m_ready.reset();
    }
    m_wake.notify_all();
}

void TextureWorker::run() noexcept {
    ComApartment apartment;
    try {
    for (;;) {
        std::filesystem::path path;
        Pending pending;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this] { return m_stopping || !m_pending.empty(); });
            if (m_stopping) break;
            auto it = m_pending.begin();
            path = it->first;
            pending = it->second;
            m_pending.erase(it);
        }

        TextureWorkResult ready;
        ready.generation = pending.generation;
        try {
            ready.path = path;

            auto before = fileVersion(path);
            if (!before.exists) {
                ready.result = {ReloadStatus::Retry, "file is missing or unavailable"};
            } else {
                ready.result = decodeTexture(path, pending.targetPremultiplied,
                    pending.maxTextureSize, ready.image);
                auto after = fileVersion(path);
                // Keep the version observed after decoding. A caller can compare
                // it again on the main thread before touching its live texture.
                ready.version = after;
                if (!after.exists || before != after) {
                    ready.image = {};
                    ready.result = {ReloadStatus::Retry, "file changed while decoding"};
                }
            }
        } catch (...) {
            // Decode normally catches image/COM failures itself. This boundary
            // also contains path/result allocations and unexpected STL errors,
            // keeping one bad request from terminating the worker thread.
            ready.path = std::move(path);
            ready.image = {};
            ready.version = {};
            ready.result = {ReloadStatus::Retry, {}};
        }

        std::lock_guard lock(m_mutex);
        if (m_stopping || pending.epoch != m_epoch) continue;
        // One result slot bounds pixel memory. A later generation supersedes
        // an older completed result that the main thread has not consumed.
        m_ready = std::move(ready);
    }
    } catch (...) {
        // No exception may escape std::thread. Mark the worker stopped so a
        // later request fails admission rather than waiting on a dead thread.
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        m_pending.clear();
        m_ready.reset();
    }
}

}
