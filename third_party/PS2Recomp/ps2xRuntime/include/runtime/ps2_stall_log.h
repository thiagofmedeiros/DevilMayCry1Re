#pragma once
// PS2X_PERF_LOG: where the time of a hitch went. Each point keeps the longest single duration since the
// last report; the [hitch] line prints and clears them.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace ps2x_stall
{
    enum Point { MainUpload, MainCompose, MainSwap, VblankLate, GsQueueWait, GifWait, GsCommand, PointCount };
    inline constexpr const char *kNames[PointCount] = {"upload", "compose", "swap", "vblank-late", "gs-queue-wait", "gif-wait", "gs-command"};
    inline std::atomic<uint32_t> g_longestUs[PointCount]{};
    inline const bool g_on = std::getenv("PS2X_PERF_LOG") != nullptr;

    inline void note(Point point, uint64_t us)
    {
        uint32_t seen = g_longestUs[point].load(std::memory_order_relaxed);
        const uint32_t value = us > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
        while (value > seen && !g_longestUs[point].compare_exchange_weak(seen, value, std::memory_order_relaxed))
        {
        }
    }

    struct Scope
    {
        explicit Scope(Point p) : point(p)
        {
            if (g_on)
                start = std::chrono::steady_clock::now();
        }
        ~Scope()
        {
            if (g_on)
                note(point, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count()));
        }
        Point point;
        std::chrono::steady_clock::time_point start;
    };
}
