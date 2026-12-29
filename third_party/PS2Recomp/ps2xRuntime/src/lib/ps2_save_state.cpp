#include "ps2_vu0_random.h"
#include "ps2_save_state.h"

#include "gs/gs_pcsx2.h"
#include "ps2_memory_internal.h"
#include "ps2_runtime.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "runtime/ee_scheduler.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

extern void vif1AsyncSyncAt(int site);

namespace
{
    // One function describes the file; it writes or reads depending on `reading`.
    struct Archive
    {
        std::vector<uint8_t> bytes;
        size_t at = 0;
        bool reading = false, good = true;

        void raw(void *p, size_t n)
        {
            if (!reading)
            {
                bytes.insert(bytes.end(), static_cast<uint8_t *>(p), static_cast<uint8_t *>(p) + n);
                return;
            }
            if (at + n > bytes.size())
            {
                good = false;
                return;
            }
            std::memcpy(p, bytes.data() + at, n);
            at += n;
        }
        template <class T>
        void pod(T &v)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            raw(&v, sizeof(T));
        }
        template <class C>
        void list(C &c) // vector or deque of plain values
        {
            uint32_t n = static_cast<uint32_t>(c.size());
            pod(n);
            if (reading)
                c.resize(good ? n : 0u);
            for (auto &v : c)
                pod(v);
        }
        template <class M, class F>
        void map(M &m, F each)
        {
            uint32_t n = static_cast<uint32_t>(m.size());
            pod(n);
            if (!reading)
            {
                for (auto &[key, value] : m)
                {
                    auto k = key;
                    pod(k);
                    each(value);
                }
                return;
            }
            m.clear();
            for (uint32_t i = 0; i < n && good; ++i)
            {
                typename M::key_type k{};
                pod(k);
                each(m[k]);
            }
        }
    };

    constexpr uint32_t kMagic = 0x31535344u; // "DSS1"
    constexpr size_t kVu0Bytes = 4096u, kVu1Bytes = 16384u, kScratchpadBytes = 16384u;

    void describeRuntime(Archive &a, PS2Runtime &rt)
    {
        PS2Memory &m = rt.memory();
        a.raw(m.getRDRAM(), PS2_RAM_SIZE);
        a.raw(m.getScratchpad(), kScratchpadBytes);
        a.raw(m.getVU0Code(), kVu0Bytes);
        a.raw(m.getVU0Data(), kVu0Bytes);
        a.raw(m.getVU1Code(), kVu1Bytes);
        a.raw(m.getVU1Data(), kVu1Bytes);
        a.pod(rt.vu0().state());
        a.pod(rt.vu1().state());
        a.raw(&m.gs_regs, sizeof(m.gs_regs));
        a.pod(m.vif0_regs);
        a.pod(m.vif1_regs);
        a.raw(m.dma_regs, sizeof(m.dma_regs));
        a.map(m.m_ioRegisters, [&](uint32_t &v) { a.pod(v); });
        a.pod(m.m_path3Masked);
        a.pod(m.m_vif1PendingPath2ImageQwc);
        a.pod(m.m_vif1PendingPath2DirectHl);
        if (a.reading)
        {
            m.markVU0CodeModified();
            m.markVU1CodeModified();
        }
    }

    void describeThread(Archive &a, GuestThread &t)
    {
        a.pod(t.id);
        a.pod(t.context);
        for (uint32_t *v : {&t.entry, &t.stack, &t.stackSize, &t.gp, &t.attr, &t.option, &t.arg, &t.wakeupCount, &t.tlsBase})
            a.pod(*v);
        a.pod(t.initialPriority);
        a.pod(t.currentPriority);
        a.pod(t.status);
        a.pod(t.suspendCount);
        a.pod(t.ownsStack);
        a.pod(t.wait.reason);
        uint32_t kind = static_cast<uint32_t>(t.wait.payload.index());
        a.pod(kind);
        auto payload = [&](auto v)
        {
            if (!a.reading)
                v = std::get<decltype(v)>(t.wait.payload);
            a.pod(v);
            t.wait.payload = v;
        };
        switch (kind)
        {
        case 1: payload(EeSemaphoreWait{}); break;
        case 2: payload(EeEventFlagWait{}); break;
        case 3: payload(EeVSyncWait{}); break;
        case 4: payload(EeExternalWait{}); break;
        default: t.wait.payload = std::monostate{}; break;
        }
    }

    struct Request
    {
        std::string path;
        uint64_t tick = 0;
        bool wanted = false;
        Request(const char *variable, uint64_t defaultTick)
        {
            const char *v = std::getenv(variable);
            if (!v)
                return;
            path = v;
            tick = defaultTick;
            wanted = true;
            if (const size_t at = path.rfind('@'); at != std::string::npos)
            {
                tick = std::strtoull(path.c_str() + at + 1, nullptr, 10);
                path.resize(at);
            }
        }
    };
}

template <class A>
void EeScheduler::describeRuntimeHeap(A &a, PS2Runtime &rt)
{
    a.list(rt.m_guestHeapBlocks);
    for (uint32_t *v : {&rt.m_guestHeapBase, &rt.m_guestHeapEnd, &rt.m_guestHeapLimit, &rt.m_asyncCallbackStackFloor, &rt.m_asyncCallbackStackTop})
        a.pod(*v);
}

struct Ps2SaveStateAccess
{
    static void describe(Archive &a, EeScheduler &ee)
    {
        EeScheduler::describeRuntimeHeap(a, ee.m_runtime);
        for (auto &queue : ee.m_readyQueues)
            a.list(queue);
        a.map(ee.m_threads, [&](GuestThread &t) { describeThread(a, t); });
        a.map(ee.m_semaphores, [&](EeSemaphore &s)
              { a.pod(s.id); a.pod(s.count); a.pod(s.maxCount); a.pod(s.initCount); a.pod(s.attr); a.pod(s.option); a.list(s.waiters); });
        a.map(ee.m_eventFlags, [&](EeEventFlag &f)
              { a.pod(f.id); a.pod(f.attr); a.pod(f.option); a.pod(f.initBits); a.pod(f.bits); a.list(f.waiters); });
        a.map(ee.m_intcHandlers, [&](EeIrqHandler &h) { a.pod(h); });
        a.map(ee.m_dmacHandlers, [&](EeIrqHandler &h) { a.pod(h); });
        for (int *v : {&ee.m_nextThreadId, &ee.m_nextInvocationThreadId, &ee.m_nextSemaphoreId, &ee.m_nextEventFlagId, &ee.m_nextAlarmId,
                       &ee.m_nextIntcHandlerId, &ee.m_nextDmacHandlerId, &ee.m_intcHeadOrder, &ee.m_intcTailOrder, &ee.m_dmacHeadOrder,
                       &ee.m_dmacTailOrder, &ee.m_currentThreadId})
            a.pod(*v);
        a.pod(ee.m_enabledIntcMask);
        a.pod(ee.m_enabledDmacMask);
        a.pod(ee.m_vsyncTick);
        for (uint32_t *v : {&ee.m_vsyncFlagAddress, &ee.m_vsyncTickAddress, &ee.m_gsVSyncCallback, &ee.m_gsVSyncCallbackGp, &ee.m_gsVSyncCallbackSp})
            a.pod(*v);
        a.map(ee.m_invocationStackTops, [&](uint32_t &v) { a.pod(v); });
        if (a.reading)
        {
            // The clock and the vblank schedule go on from where this run is.
            ee.m_alarms.clear();
            ee.m_rescheduleRequested = ee.m_timeSliceExpired = false;
            ee.renewTimeSlice();
        }
    }
};

bool Ps2SaveState::ready(EeScheduler &ee)
{
    if (!ee.m_pendingInvocations.empty() || !ee.m_alarms.empty() || ee.m_runtime.moviePlaying() || !ps2_stubs::memoryCardIdle())
        return false;
    for (const auto &[id, t] : ee.m_threads)
        if (!t.invocations.empty() || t.resumeCompletion || t.wait.completion)
            return false;
    const Ps2DmaQueues &q = *ee.m_runtime.memory().m_dmaQ;
    return q.gif.empty() && q.vif0.empty() && q.vif1.empty() && q.path3MaskedFifo.empty();
}

bool Ps2SaveState::save(EeScheduler &ee, const char *path)
{
    vif1AsyncSyncAt(0);
    std::vector<uint8_t> gs;
    if (!gspcsx2::SaveState(gs))
    {
        std::fprintf(stderr, "[state] the graphics engine gave no state\n");
        return false;
    }
    Archive a;
    uint32_t magic = kMagic;
    a.pod(magic);
    describeRuntime(a, ee.m_runtime);
    Ps2SaveStateAccess::describe(a, ee);
    a.list(gs);
    a.pod(g_ps2Vu0R);
    FILE *f = std::fopen(path, "wb");
    if (!f)
    {
        std::perror("[state] file");
        return false;
    }
    const bool ok = std::fwrite(a.bytes.data(), 1, a.bytes.size(), f) == a.bytes.size();
    return std::fclose(f) == 0 && ok;
}

bool Ps2SaveState::load(EeScheduler &ee, const char *path)
{
    FILE *f = std::fopen(path, "rb");
    if (!f)
        return false;
    Archive a;
    a.reading = true;
    std::vector<uint8_t> block(1u << 20);
    while (const size_t n = std::fread(block.data(), 1, block.size(), f))
        a.bytes.insert(a.bytes.end(), block.begin(), block.begin() + n);
    std::fclose(f);
    uint32_t magic = 0;
    a.pod(magic);
    if (magic != kMagic)
        return false;
    vif1AsyncSyncAt(0);
    describeRuntime(a, ee.m_runtime);
    Ps2SaveStateAccess::describe(a, ee);
    std::vector<uint8_t> gs;
    a.list(gs);
    if (!a.good)
        return false;
    const uint32_t before = g_ps2Vu0R;
    a.pod(g_ps2Vu0R); // the random numbers of VU0; not in older files
    if (!a.good)
        ps2_vu0_rinit((before & 0x7FFFFFu) ? before : 0x3E989375u); // it never leaves 0 by itself
    std::fprintf(stderr, "[state] random %08x (was %08x)\n", g_ps2Vu0R, before);
    return gspcsx2::LoadState(gs);
}

void Ps2SaveState::atSafePoint(EeScheduler &ee)
{
    static Request saving("PS2X_STATE_SAVE", 0), loading("PS2X_STATE_LOAD", 1200);
    if (!saving.wanted && !loading.wanted)
        return;
    if (loading.wanted && ee.m_vsyncTick >= loading.tick && ready(ee))
    {
        loading.wanted = false;
        const bool ok = load(ee, loading.path.c_str());
        std::fprintf(stderr, "[state] load %s: %s, tick %llu\n", loading.path.c_str(), ok ? "done" : "FAILED", (unsigned long long)ee.m_vsyncTick);
    }
    else if (!loading.wanted && saving.wanted && ee.m_vsyncTick >= saving.tick && ready(ee))
    {
        saving.wanted = false;
        const bool ok = save(ee, saving.path.c_str());
        std::fprintf(stderr, "[state] save %s: %s, tick %llu\n", saving.path.c_str(), ok ? "done" : "FAILED", (unsigned long long)ee.m_vsyncTick);
    }
}
