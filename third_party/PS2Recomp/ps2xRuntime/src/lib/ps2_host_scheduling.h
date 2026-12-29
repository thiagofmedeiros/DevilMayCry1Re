#pragma once
// The emulated machine is a chain of threads (EE -> VIF1/VU1 -> GIF -> GS -> window) that must each finish
// a field's work every 16.7 ms. At normal priority any busy background program (an IDE indexing, a browser)
// takes the CPU away from one of them for tens of milliseconds, which stalls the whole chain: slow motion
// and holes in the sound. Run above such programs for as long as the game is running.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// raylib and windows.h declare the same names, so only the few functions needed are declared here.
extern "C"
{
    __declspec(dllimport) void *__stdcall GetCurrentProcess(void);
    __declspec(dllimport) int __stdcall SetPriorityClass(void *process, unsigned long priorityClass);
    __declspec(dllimport) int __stdcall SetProcessInformation(void *process, int infoClass, void *info, unsigned long size);
}
#endif
#include <cstdlib>

namespace ps2x_host
{
    // PS2X_NORMAL_PRIORITY=1 leaves the process as Windows started it.
    inline bool claimCpuForGame()
    {
#if defined(_WIN32)
        if (std::getenv("PS2X_NORMAL_PRIORITY") != nullptr)
            return false;
        void *self = GetCurrentProcess();
        // No "efficiency mode" (low clocks, coarse timers) when the window is not in front.
        struct
        {
            unsigned long version, controlMask, stateMask;
        } throttling{1ul /*PROCESS_POWER_THROTTLING_CURRENT_VERSION*/, 0x1ul | 0x4ul /*speed, timer resolution*/, 0ul};
        SetProcessInformation(self, 4 /*ProcessPowerThrottling*/, &throttling, sizeof(throttling));
        return SetPriorityClass(self, 0x80ul /*HIGH_PRIORITY_CLASS*/) != 0;
#else
        return false;
#endif
    }
}
