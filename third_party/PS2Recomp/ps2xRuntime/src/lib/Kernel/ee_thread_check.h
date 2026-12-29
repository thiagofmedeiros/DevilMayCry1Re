#pragma once

// True only on the host thread that runs guest EE code. The scheduler's tables
// (current thread, contexts) may be read from that thread alone.
bool ps2IsEeExecutorThread() noexcept;
