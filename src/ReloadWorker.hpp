#pragma once

#include "AtlasDocument.hpp"
#include "FileKey.hpp"
#include "ImageDecoder.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace atr {

enum class LoadStatus {
    Ok,
    // Deleted, or between the two steps of being replaced.
    Missing,
    // Busy or half written; worth another try soon.
    Retry,
    // Needs another save before it can be used.
    Invalid,
};

struct ImageRequest {
    std::filesystem::path path;
    bool premultiplied = false;
    unsigned maxSize = 0;
    // The size on screen now. Atlases only matter to an image when it changes.
    unsigned currentWidth = 0, currentHeight = 0;
    // Tiles of the version on screen, if known.
    std::shared_ptr<TileGrid const> applied;
    // Counts the saves of this file. File times are too coarse to tell apart
    // two saves which follow each other closely.
    std::uint64_t save = 0;
};

struct AtlasRequest {
    std::filesystem::path path;
    FileKey key;
    // The version on screen, if known.
    std::shared_ptr<AtlasDocument const> applied;
    // The plist itself was saved, rather than only the image it describes.
    bool edited = false;
    // Nobody knows its frames yet, so it is needed even if nothing moved.
    bool unknown = false;
};

struct ReloadJob {
    std::uint64_t id = 0;
    std::optional<ImageRequest> image;
    std::vector<AtlasRequest> atlases;
    // Memory the GPU can read directly, lent until the job's result is taken.
    std::span<unsigned char> staging;
};

struct ImageResult {
    LoadStatus status = LoadStatus::Retry;
    std::string message;
    std::shared_ptr<DecodedImage> image;
    // What has to be uploaded, and whether those pixels are packed in staging.
    std::vector<PixelRect> areas;
    bool staged = false;
};

struct AtlasResult {
    std::filesystem::path path;
    FileKey key;
    bool edited = false;
    LoadStatus status = LoadStatus::Retry;
    std::string message;
    // A valid plist without frames, which is no longer an atlas.
    bool notAtlas = false;
    std::shared_ptr<AtlasDocument const> document;
    // The differences from the version that was applied when the job started.
    std::shared_ptr<AtlasDocument const> previous;
    AtlasChanges changes;
};

struct ReloadResult {
    std::uint64_t id = 0;
    std::optional<ImageResult> image;
    std::vector<AtlasResult> atlases;
};

/**
 * Reads, decodes, parses and compares files on one background thread, so that
 * the game thread only applies finished differences. It never touches game or
 * OpenGL objects. One job runs at a time; submitting another replaces it.
 */
class ReloadWorker final {
public:
    ReloadWorker();
    ~ReloadWorker();
    ReloadWorker(ReloadWorker const&) = delete;
    ReloadWorker& operator=(ReloadWorker const&) = delete;

    void submit(ReloadJob job);
    /** Cheap enough to call every frame. */
    bool hasResult() const noexcept { return m_ready.load(std::memory_order_acquire); }
    std::optional<ReloadResult> takeResult();

    /**
     * Copy areas of a decoded image into staging memory on the worker. The
     * result has the given id and is marked as staged.
     */
    void stage(std::uint64_t id, std::shared_ptr<DecodedImage> image,
        std::vector<PixelRect> areas, std::span<unsigned char> staging);

    /**
     * Abandon the current job and its result. When this returns, the worker no
     * longer uses staging memory which was lent to it.
     */
    void cancel();

private:
    struct StageJob {
        std::uint64_t id = 0;
        std::shared_ptr<DecodedImage> image;
        std::vector<PixelRect> areas;
        std::span<unsigned char> staging;
    };

    void run() noexcept;
    ReloadResult load(ReloadJob const& job, ImageDecoder& decoder);
    ImageResult loadImage(ReloadJob const& job, ImageDecoder& decoder, std::string& bytes);
    static AtlasResult loadAtlas(AtlasRequest const& request, std::string& bytes);
    bool writeStaging(std::uint64_t id, DecodedImage const& image,
        std::vector<PixelRect> const& areas, std::span<unsigned char> staging);
    bool current(std::uint64_t id) const { return m_currentId.load(std::memory_order_relaxed) == id; }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::optional<ReloadJob> m_job;
    std::optional<StageJob> m_stageJob;
    std::optional<ReloadResult> m_result;
    bool m_stopping = false;
    std::atomic_bool m_ready = false;
    std::atomic<std::uint64_t> m_currentId = 0;
    // Held while the worker writes to lent memory.
    std::mutex m_stagingMutex;

    // Used by the worker thread only. The last image is kept for a while: its
    // buffer saves mapping 64 MiB again, and an edit that has to be repeated
    // because a related file changed does not need decoding again.
    std::shared_ptr<DecodedImage> m_last;
    std::filesystem::path m_lastPath;
    std::uint64_t m_lastSave = 0;

    // Last, so that the thread only starts once everything else exists.
    std::thread m_thread;
};

}
