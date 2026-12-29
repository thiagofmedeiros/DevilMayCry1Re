#include "gs_prim_groups.h"

#include "ThreadNaming.h"
#include "gs_gpu_texture_cache.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <emmintrin.h>

namespace gsgpu
{
    namespace
    {
        constexpr unsigned kWorkers = 2u;
        constexpr size_t kWakeGroups = 4u; // waking costs the producer a kernel call; workers also poll

        void convert(PrimGroup &group)
        {
            group.vertices.clear();
            group.runs.clear();
            const uint32_t count = static_cast<uint32_t>(group.batches.size());
            float scissor = 0.0f;
            for (uint32_t i = 0; i < count; ++i)
            {
                const GSPrimitiveBatch &batch = group.batches[i];
                if (i == 0u || std::memcmp(&batch.state, &group.batches[i - 1u].state, sizeof(GSDrawState)) != 0)
                {
                    PrimRun run;
                    run.firstBatch = i;
                    run.firstVertex = static_cast<uint32_t>(group.vertices.size());
                    group.runs.push_back(run);
                    const GSScissorReg &s = batch.state.context.scissor;
                    scissor = scissorPixels(s.x0, s.x1, s.y0, s.y1);
                }
                PrimRun &run = group.runs.back();
                ++run.batchCount;
                const size_t first = group.vertices.size();
                if (!emitPrimitive(batch, 0u, group.vertices))
                    continue;
                GpuPageSet writes, textures;
                primitivePages(batch, writes.w, textures.w);
                run.writes |= writes;
                run.textures |= textures;
                const size_t added = group.vertices.size() - first;
                run.vertexCount += static_cast<uint32_t>(added);
                run.pixels += drawnPixels(group.vertices.data() + first, added, scissor);
            }
            for (PrimRun &run : group.runs)
                run.feedsItself = run.textures.intersects(run.writes);
        }

        bool claimAndConvert(PrimGroup &group)
        {
            int waiting = 0;
            if (!group.stage.compare_exchange_strong(waiting, 1, std::memory_order_acquire))
                return false;
            convert(group);
            group.stage.store(2, std::memory_order_release);
            return true;
        }
    }

    bool PrimGroupWorkers::Enabled()
    {
        // PS2X_DBG_GREY recolours single primitives, which only the one-by-one path does.
        static const bool s_on = std::getenv("PS2X_NO_PRIM_WORKERS") == nullptr && std::getenv("PS2X_DBG_GREY") == nullptr;
        return s_on;
    }

    PrimGroupWorkers::PrimGroupWorkers()
    {
        for (unsigned i = 0; i < kWorkers; ++i)
            m_threads.emplace_back([this]() { Work(); });
    }

    PrimGroupWorkers::~PrimGroupWorkers()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        for (std::thread &t : m_threads)
            t.join();
    }

    std::shared_ptr<PrimGroup> PrimGroupWorkers::Start(std::vector<GSPrimitiveBatch> &&batches)
    {
        std::shared_ptr<PrimGroup> group;
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_free.empty())
            {
                group = std::move(m_free.back());
                m_free.pop_back();
            }
            else
                group = std::make_shared<PrimGroup>();
            group->batches = std::move(batches);
            group->stage.store(0, std::memory_order_relaxed);
            m_waiting.push_back(group);
            wake = m_waiting.size() == kWakeGroups;
        }
        if (wake)
            m_wake.notify_all();
        return group;
    }

    void PrimGroupWorkers::Finish(PrimGroup &group)
    {
        if (claimAndConvert(group))
            return;
        while (group.stage.load(std::memory_order_acquire) != 2)
            _mm_pause(); // a few microseconds at most
    }

    void PrimGroupWorkers::Recycle(std::shared_ptr<PrimGroup> &&group)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // When the GS thread was first, a worker or m_waiting may still refer to it: then just let it go.
        if (group.use_count() == 1 && m_free.size() < 64u)
            m_free.push_back(std::move(group));
    }

    void PrimGroupWorkers::Work()
    {
        ThreadNaming::SetCurrentThreadName("GSPrims");
        std::unique_lock<std::mutex> lock(m_mutex);
        while (!m_stop)
        {
            if (m_waiting.empty())
            {
                m_wake.wait_for(lock, std::chrono::milliseconds(1));
                continue;
            }
            std::shared_ptr<PrimGroup> group = std::move(m_waiting.front());
            m_waiting.pop_front();
            lock.unlock();
            claimAndConvert(*group);
            group.reset();
            lock.lock();
        }
    }
}
