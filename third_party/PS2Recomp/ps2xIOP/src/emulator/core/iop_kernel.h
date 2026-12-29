#pragma once
#include <set>

#include "iop_cpu.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopThreadState : uint8_t
    {
        Dormant,
        Ready,
        Running,
        Sleep,
        Delay,
        Semaphore,
        EventFlag,
        Mailbox,
        Suspended,
        Dead,
    };

    struct IopThread
    {
        int id = 0;
        IopThreadState state = IopThreadState::Dormant;
        IopCpuState cpu;
        uint32_t entry = 0;
        uint32_t stackBase = 0;
        uint32_t stackSize = 0;
        uint32_t priority = 0x40;
        uint32_t initialPriority = 0x40;
        uint32_t option = 0;
        uint32_t attr = 0;
        uint64_t wakeCycle = 0;
        int waitId = 0;
        uint32_t waitBits = 0;
        uint32_t waitMode = 0;
        uint32_t waitResultAddress = 0;
        int wakeupCount = 0;
        // The emulator ended this thread's slice although the thread could still run. The IOP kernel does
        // not time-slice: such a thread keeps the CPU until it blocks or a higher-priority thread becomes
        // ready, and with interrupts suspended (CpuSuspendIntr) not even that can preempt it.
        bool sliceEnded = false;
        bool sliceEndedWithInterruptsOff = false;
        // A kernel call made a more urgent thread ready, so this one lost the CPU (it stays first in line).
        bool preempted = false;
    };

    class IopKernel
    {
    public:
        explicit IopKernel(IopMemory &memory) noexcept;

        void reset();

        [[nodiscard]] bool dispatchThreadImport(uint16_t ordinal, IopCpuState &cpu, uint64_t currentCycle);
        [[nodiscard]] bool dispatchSemaphoreImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchEventImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchMailboxImport(uint16_t ordinal, IopCpuState &cpu);

        [[nodiscard]] int createInternalEventFlag(uint32_t attr, uint32_t option, uint32_t bits);
        // A thread the emulator owns (an RPC server thread). Started with up to four arguments; it returns
        // to `returnSentinel` and goes Dormant, so it can be started again.
        [[nodiscard]] int createInternalThread(uint32_t priority, uint32_t stackSize);
        [[nodiscard]] bool startInternalThread(int id, uint32_t entry, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3,
                                               uint32_t gp, uint32_t returnSentinel);
        [[nodiscard]] bool threadDormant(int id) const;
        [[nodiscard]] uint32_t threadResult(int id) const;
        [[nodiscard]] bool setInternalEventFlag(int id, uint32_t bits);

        void sleepCurrent(IopCpuState &cpu);
        // Whether `cpu` belongs to the running thread (and not to an interrupt or RPC handler).
        [[nodiscard]] bool isCurrentThread(const IopCpuState &cpu) const noexcept
        {
            return m_currentThread != nullptr && &m_currentThread->cpu == &cpu;
        }
        // Ends the running thread's slice when a more urgent thread is ready.
        void preemptCurrentIfOutranked() noexcept;
        void delayCurrentUntil(uint64_t wakeCycle, IopCpuState &cpu);

        [[nodiscard]] IopThread *beginNextReady(uint64_t currentCycle);
        [[nodiscard]] uint64_t nextWakeCycle(uint64_t fallback) const;
        void endTimeslice(IopThread &thread, uint32_t returnSentinel);
        void cleanupDeadThreads();
        void terminateThreadsInRange(uint32_t base, uint32_t size);

        [[nodiscard]] size_t threadCount() const noexcept { return m_threads.size(); }
        [[nodiscard]] bool inThread() const noexcept { return m_currentThread != nullptr; }
        // Priority of the thread now running, or -1 outside any thread.
        [[nodiscard]] int currentPriority() const noexcept
        {
            return m_currentThread != nullptr ? static_cast<int>(m_currentThread->priority) : -1;
        }
        // Whether a thread that would run before one of `priority` is ready (lower value = more urgent;
        // without time-slicing an equal-priority thread that already runs keeps the CPU).
        [[nodiscard]] bool hasReadyAtOrAbove(int priority) const noexcept;
        // Whether the emulator stopped a thread mid-run while it held interrupts off (CpuSuspendIntr).
        [[nodiscard]] bool hasCriticalSectionInProgress() const noexcept;
        // Whether a WaitEventFlag / WaitSema issued now could return without blocking (unknown IDs count as
        // ready so the regular import reports the error).
        [[nodiscard]] bool eventFlagReady(int id, uint32_t bits, uint32_t mode) const;
        [[nodiscard]] bool semaphoreReady(int id) const;
        // Nothing left can signal it: every thread that ever did has ended (see .cpp).
        [[nodiscard]] bool semaphoreUnreachable(int id) const;
        [[nodiscard]] bool mailboxReady(int id) const;
        // Diagnostic: one line per live thread with what it waits for.
        void printState(std::FILE *out) const;

    private:
        struct Semaphore
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            int current = 0;
            int maximum = 1;
        };

        struct EventFlag
        {
            int id = 0;
            uint32_t bits = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
        };

        struct Mailbox
        {
            int id = 0;
            uint32_t attr = 0;
            uint32_t option = 0;
            std::deque<uint32_t> messages; // guest addresses of iop_message_t
        };

        [[nodiscard]] bool referThreadStatus(int id, uint32_t outputAddress);
        void wakeOneSemaphore(int id);
        [[nodiscard]] static bool eventSatisfied(const EventFlag &event, uint32_t bits, uint32_t mode);
        void wakeEventWaiters(EventFlag &event);

        IopMemory &m_memory;
        std::map<int, IopThread> m_threads;
        // Set whenever a thread may have become Dead; endTimeslice runs every slice and must not walk all threads.
        bool m_maybeDeadThreads = false;
        std::map<int, Semaphore> m_semaphores;
        std::map<int, std::set<int>> m_semaphoreSignalers; // thread ids, -1 = interrupt/RPC context
        std::map<int, EventFlag> m_eventFlags;
        std::map<int, Mailbox> m_mailboxes;
        uint32_t m_nextMailboxId = 1;
        uint32_t m_nextThreadId = 1;
        uint32_t m_nextSemaphoreId = 1;
        uint32_t m_nextEventFlagId = 1;
        IopThread *m_currentThread = nullptr;
    };
}
