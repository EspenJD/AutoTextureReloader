#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace atr::diagnostics {

/** Main-thread counters which the runtime tests compare around each edit. */
struct Counters {
    std::uint64_t ticks = 0;
    std::uint64_t imageRequests = 0, imageUploads = 0, stagedUploads = 0, uploadedBytes = 0;
    // Changes which were larger than the memory lent to the worker in advance.
    std::uint64_t stagingRequests = 0;
    std::uint64_t atlasCommits = 0, framesChanged = 0;
    // Edits which only needed new pixels, or only new frame metadata.
    std::uint64_t pixelOnlyUpdates = 0, metadataOnlyUpdates = 0;
    double tickTotalMs = 0, tickMaxMs = 0;
};

inline Counters& counters() { static Counters value; return value; }
inline void resetCounters() { counters() = {}; }

struct TickTimer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~TickTimer() {
        auto const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        auto& value = counters();
        ++value.ticks;
        value.tickTotalMs += ms;
        value.tickMaxMs = std::max(value.tickMaxMs, ms);
    }
};

}
