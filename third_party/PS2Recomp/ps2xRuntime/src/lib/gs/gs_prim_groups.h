#pragma once

// Primitives on their way to the GPU, converted off the GS thread. The GIF thread queues them in groups;
// worker threads turn each group into finished vertices, split in runs of equal draw state with the pages
// they touch, while the group waits its turn. The GS thread then handles a run at a time instead of a
// primitive at a time. Order is kept: a group is only a queued command with its work done early, and the GS
// thread converts it itself when no worker got to it.

#include "gs_gpu_drawer.h"
#include "gs_gpu_pipeline.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace gsgpu
{
    // Consecutive primitives with the same draw state.
    struct PrimRun
    {
        uint32_t firstBatch = 0, batchCount = 0;
        uint32_t firstVertex = 0, vertexCount = 0;
        GpuPageSet writes, textures;
        float pixels = 0.0f;      // see drawnPixels
        bool feedsItself = false; // samples pages it also writes: submit its primitives one by one
    };

    struct PrimGroup
    {
        std::vector<GSPrimitiveBatch> batches;
        std::vector<GpuVertex> vertices; // state index 0, filled in when the run is drawn
        std::vector<PrimRun> runs;
        std::atomic<int> stage{0}; // 0 waiting, 1 being converted, 2 ready
    };

    class PrimGroupWorkers
    {
    public:
        PrimGroupWorkers();
        ~PrimGroupWorkers();
        static bool Enabled();

        // Producer: takes the primitives and queues their conversion.
        std::shared_ptr<PrimGroup> Start(std::vector<GSPrimitiveBatch> &&batches);
        // GS thread: returns once the group is converted, doing it here if nobody has begun.
        static void Finish(PrimGroup &group);
        void Recycle(std::shared_ptr<PrimGroup> &&group);

    private:
        void Work();
        std::mutex m_mutex;
        std::condition_variable m_wake;
        std::deque<std::shared_ptr<PrimGroup>> m_waiting;
        std::vector<std::shared_ptr<PrimGroup>> m_free;
        std::vector<std::thread> m_threads;
        bool m_stop = false;
    };
}
