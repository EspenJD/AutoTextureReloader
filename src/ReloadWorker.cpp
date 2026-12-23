#include "ReloadWorker.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <new>
#include <utility>

namespace atr {
namespace {
constexpr auto kKeepBuffer = std::chrono::seconds(10);
// Smaller updates are cheaper to upload directly than to stage.
constexpr std::size_t kStageFrom = 512 * 1024;
constexpr unsigned kStageStep = 512 * 1024;

LoadStatus statusOf(ReadStatus status) {
    return status == ReadStatus::Missing ? LoadStatus::Missing : LoadStatus::Retry;
}
}

ReloadWorker::ReloadWorker() : m_thread(&ReloadWorker::run, this) {}

ReloadWorker::~ReloadWorker() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
        m_currentId = 0;
    }
    m_wake.notify_one();
    m_thread.join();
}

void ReloadWorker::submit(ReloadJob job) {
    {
        std::lock_guard lock(m_mutex);
        m_currentId = job.id;
        m_job = std::move(job);
        m_stageJob.reset();
        m_result.reset();
        m_ready.store(false, std::memory_order_relaxed);
    }
    m_wake.notify_one();
}

void ReloadWorker::stage(std::uint64_t id, std::shared_ptr<DecodedImage> image,
    std::vector<PixelRect> areas, std::span<unsigned char> staging) {
    {
        std::lock_guard lock(m_mutex);
        m_currentId = id;
        m_stageJob = StageJob{id, std::move(image), std::move(areas), staging};
    }
    m_wake.notify_one();
}

std::optional<ReloadResult> ReloadWorker::takeResult() {
    std::lock_guard lock(m_mutex);
    m_ready.store(false, std::memory_order_relaxed);
    return std::exchange(m_result, std::nullopt);
}

void ReloadWorker::cancel() {
    {
        std::lock_guard lock(m_mutex);
        m_currentId = 0;
        m_job.reset();
        m_stageJob.reset();
        m_result.reset();
        m_ready.store(false, std::memory_order_relaxed);
    }
    // Wait for a write that already passed its check of the current id.
    std::lock_guard staging(m_stagingMutex);
}

void ReloadWorker::run() noexcept {
    SetThreadDescription(GetCurrentThread(), L"Auto Texture Reloader");
    ImageDecoder decoder;
    std::unique_lock lock(m_mutex);
    for (;;) {
        auto const hasWork = [this] { return m_stopping || m_job || m_stageJob; };
        if (m_last && !m_wake.wait_for(lock, kKeepBuffer, hasWork)) {
            auto unused = std::exchange(m_last, nullptr);
            // Freeing tens of megabytes takes a moment; do it unlocked.
            lock.unlock();
            unused.reset();
            decoder.releaseMemory();
            lock.lock();
        }
        m_wake.wait(lock, hasWork);
        if (m_stopping) return;

        auto job = std::exchange(m_job, std::nullopt);
        auto stageJob = std::exchange(m_stageJob, std::nullopt);
        lock.unlock();
        ReloadResult result;
        if (job) {
            try {
                result = load(*job, decoder);
            } catch (...) {
                // Out of memory even for the message. The game must still get
                // an answer, which makes it try again later.
                result = {};
                result.id = job->id;
            }
        } else {
            result.id = stageJob->id;
            auto& image = result.image.emplace();
            image.status = LoadStatus::Ok;
            image.staged = writeStaging(stageJob->id, *stageJob->image, stageJob->areas, stageJob->staging);
            image.image = std::move(stageJob->image);
            image.areas = std::move(stageJob->areas);
        }
        job.reset();
        lock.lock();
        if (!current(result.id)) continue;
        m_result = std::move(result);
        m_ready.store(true, std::memory_order_release);
    }
}

ReloadResult ReloadWorker::load(ReloadJob const& job, ImageDecoder& decoder) {
    ReloadResult result;
    result.id = job.id;
    std::string bytes;
    try {
        // Plists take a few milliseconds and images up to a few hundred.
        // Reading the plists last keeps the pair as consistent as possible.
        if (job.image) result.image = loadImage(job, decoder, bytes);
        auto const resized = result.image && result.image->status == LoadStatus::Ok
            && (result.image->image->width != job.image->currentWidth
                || result.image->image->height != job.image->currentHeight);
        for (auto const& request : job.atlases) {
            if (!current(job.id)) break;
            // An unchanged atlas is only needed to check that it still fits.
            if (!request.edited && !request.unknown && (!resized || request.applied)) continue;
            result.atlases.push_back(loadAtlas(request, bytes));
        }
    } catch (std::exception const& error) {
        // Practically only running out of memory.
        m_last.reset();
        result.image.reset();
        result.atlases.clear();
        if (job.image) result.image = ImageResult{LoadStatus::Retry, error.what(), {}, {}, false};
        for (auto const& request : job.atlases) if (request.edited)
            result.atlases.push_back({request.path, request.key, true, LoadStatus::Retry, error.what(), false, {}, {}, {}});
    }
    return result;
}

ImageResult ReloadWorker::loadImage(ReloadJob const& job, ImageDecoder& decoder, std::string& bytes) {
    auto const& request = *job.image;
    ImageResult result;
    FileVersion version;
    auto const reusable = m_last && m_last->grid && m_lastPath == request.path
        && m_lastSave == request.save && m_last->premultiplied == request.premultiplied
        && readVersion(request.path, version) && version == m_last->version;
    if (!reusable) {
        auto const read = readFile(request.path, bytes, version);
        if (read != ReadStatus::Ok) return {statusOf(read), "image is busy or empty", {}, {}, false};
        if (!current(job.id)) return result;
        if (auto const format = unexpectedFormat(request.path.native(), bytes)) return {LoadStatus::Invalid,
            std::string("it contains a ") + format + " image, which the game cannot load from a file with this name", {}, {}, false};
        // Another owner means that the game thread still uses that buffer.
        if (!m_last || m_last.use_count() != 1) m_last = std::make_shared<DecodedImage>();
        m_last->grid.reset();
        auto const decoded = decoder.decode(bytes, request.premultiplied, request.maxSize, *m_last);
        if (decoded.status != DecodeStatus::Ok) return {
            decoded.status == DecodeStatus::Incomplete ? LoadStatus::Retry : LoadStatus::Invalid,
            decoded.message, {}, {}, false};
        m_last->version = version;
        m_lastPath = request.path;
        m_lastSave = request.save;
    }
    result.status = LoadStatus::Ok;
    result.image = m_last;
    auto const resized = m_last->width != request.currentWidth || m_last->height != request.currentHeight;
    result.areas = changedAreas(resized ? nullptr : request.applied.get(), *m_last->grid);
    if (areaBytes(result.areas) >= kStageFrom)
        result.staged = writeStaging(job.id, *m_last, result.areas, job.staging);
    return result;
}

bool ReloadWorker::writeStaging(std::uint64_t id, DecodedImage const& image,
    std::vector<PixelRect> const& areas, std::span<unsigned char> staging) {
    if (areaBytes(areas) > staging.size()) return false;
    auto target = staging.data();
    for (auto const& area : areas) {
        // Small steps, so that cancel() never keeps the game waiting for long.
        auto const step = std::max(1u, kStageStep / (area.width * 4));
        for (unsigned row = 0; row < area.height; row += step) {
            PixelRect const part{area.x, area.y + row, area.width, std::min(step, area.height - row)};
            std::lock_guard lock(m_stagingMutex);
            if (!current(id)) return false;
            copyAreas(image, {&part, 1}, target);
            target += std::size_t(part.width) * part.height * 4;
        }
    }
    return true;
}

AtlasResult ReloadWorker::loadAtlas(AtlasRequest const& request, std::string& bytes) {
    AtlasResult result;
    result.path = request.path;
    result.key = request.key;
    result.edited = request.edited;
    FileVersion version;
    auto const read = readFile(request.path, bytes, version);
    if (read != ReadStatus::Ok) {
        result.status = statusOf(read);
        result.message = "property list is busy or empty";
        return result;
    }
    auto parsed = parseAtlas(bytes);
    result.message = std::move(parsed.message);
    switch (parsed.status) {
        case ParseStatus::Incomplete: result.status = LoadStatus::Retry; return result;
        case ParseStatus::Invalid: result.status = LoadStatus::Invalid; return result;
        case ParseStatus::NotAtlas: result.status = LoadStatus::Ok; result.notAtlas = true; return result;
        case ParseStatus::Ok: break;
    }
    result.status = LoadStatus::Ok;
    result.document = std::move(parsed.document);
    if (request.applied) {
        result.previous = request.applied;
        result.changes = compareAtlases(*request.applied, *result.document);
    }
    return result;
}

}
