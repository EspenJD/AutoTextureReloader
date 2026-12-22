#pragma once
#include <chrono>
#include <cstdint>
#include <algorithm>

namespace atr::diagnostics {
// Main-thread counters. The runtime harness reads deltas between edits so
// performance fast paths are verified alongside their rendered results.
struct Counters {
    std::uint64_t ticks = 0, discoveries = 0, imageRequests = 0, imageUploads = 0;
    std::uint64_t atlasCommits = 0, pixelOnlyUpdates = 0, metadataOnlyUpdates = 0;
    std::uint64_t inventoryFramesRegistered = 0, inventoryPassesCompleted = 0;
    std::uint64_t nativeScopeCalls = 0, nativeCaptureCalls = 0;
    bool inventoryBusy = false;
    double tickTotalMs = 0, tickMaxMs = 0;
    double nativeScopeTotalMs = 0, nativeScopeMaxMs = 0;
    double nativeCaptureTotalMs = 0, nativeCaptureMaxMs = 0;
};
inline Counters& counters() { static Counters value; return value; }
inline void resetCounters() { counters() = {}; }
struct TickTimer {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    ~TickTimer() {
        auto ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        auto& value = counters();
        ++value.ticks;
        value.tickTotalMs += ms;
        value.tickMaxMs = std::max(value.tickMaxMs, ms);
    }
};

#ifdef ATR_RUNTIME_TESTS
enum class NativeTimingKind {
    Scope,
    Capture,
};

struct NativeTimingScope {
    NativeTimingKind kind;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    ~NativeTimingScope() {
        auto const ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start).count();
        auto& value = counters();
        if (kind == NativeTimingKind::Scope) {
            ++value.nativeScopeCalls;
            value.nativeScopeTotalMs += ms;
            value.nativeScopeMaxMs = std::max(value.nativeScopeMaxMs, ms);
        }
        else {
            ++value.nativeCaptureCalls;
            value.nativeCaptureTotalMs += ms;
            value.nativeCaptureMaxMs = std::max(value.nativeCaptureMaxMs, ms);
        }
    }
};
#endif
}
