#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "FileVersion.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace atr {

/**
 * The result of reading the data portion of an atlas PLIST.
 *
 * This type intentionally contains no Cocos or Geode objects. It is suitable
 * for a worker thread and can be handed to the render thread for the later
 * frame-object preparation/commit step.
 */
enum class InventoryStatus : std::uint8_t {
    Ready,
    NotAtlas,
    Retry,
    Unsupported,
};

struct InventoryDocument {
    FileVersion version{};
    std::string textureFileName;
    std::vector<std::string> frames;
    // alias -> canonical frame name
    std::vector<std::pair<std::string, std::string>> aliases;
    int format = 0;
    InventoryStatus status = InventoryStatus::Retry;
    std::string message;

    bool succeeded() const {
        return status == InventoryStatus::Ready;
    }
};

/**
 * Read and validate one XML sprite-sheet PLIST without touching Cocos.
 *
 * The file is read through a sharing-restricted snapshot handle and its
 * identity/size/timestamps are checked before and after parsing. Files larger
 * than 256 MiB, missing files, and files which are still being replaced return
 * Retry. Binary PLISTs are reported as Unsupported because this worker is
 * deliberately XML-only; the native Cocos path remains responsible for any
 * binary compatibility it supports.
 */
InventoryDocument readAtlasInventory(std::filesystem::path const& path);

struct InventoryWorkResult {
    enum class Kind : std::uint8_t {
        Atlas,
        Versions,
    };

    Kind kind = Kind::Atlas;
    std::filesystem::path path;
    std::uint64_t generation = 0;
    InventoryDocument document;
    std::vector<std::pair<std::filesystem::path, FileVersion>> versions;
};

/**
 * Single-flight background reader for atlas inventories.
 *
 * A newer request replaces a pending request. At most one decoded document is
 * retained as a ready result. clear() advances an epoch so an in-flight parse
 * cannot publish after a native cache reload or another cancellation boundary.
 */
class AtlasInventoryWorker final {
public:
    AtlasInventoryWorker();
    ~AtlasInventoryWorker();

    AtlasInventoryWorker(AtlasInventoryWorker const&) = delete;
    AtlasInventoryWorker& operator=(AtlasInventoryWorker const&) = delete;
    AtlasInventoryWorker(AtlasInventoryWorker&&) = delete;
    AtlasInventoryWorker& operator=(AtlasInventoryWorker&&) = delete;

    [[nodiscard]] bool request(std::filesystem::path path, std::uint64_t generation);
    [[nodiscard]] bool requestVersions(
        std::vector<std::filesystem::path> paths, std::uint64_t generation);
    [[nodiscard]] std::optional<InventoryWorkResult> takeReady();
    void clear();

private:
    struct Pending {
        enum class Kind : std::uint8_t {
            Atlas,
            Versions,
        };

        Kind kind = Kind::Atlas;
        std::filesystem::path path;
        std::vector<std::filesystem::path> paths;
        std::uint64_t generation = 0;
        std::uint64_t epoch = 0;
    };

    void run() noexcept;

    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_stopping = false;
    std::uint64_t m_epoch = 0;
    std::optional<Pending> m_pending;
    std::optional<InventoryWorkResult> m_ready;
    std::thread m_thread;
};

} // namespace atr
