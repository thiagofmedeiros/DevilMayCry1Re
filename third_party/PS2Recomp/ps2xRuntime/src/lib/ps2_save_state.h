#pragma once
// Save states for tests: reach a place in the game once, then start there.
//   PS2X_STATE_SAVE=file@tick   writes the state at the first quiet vblank from that tick on
//   PS2X_STATE_LOAD=file[@tick] starts normally and jumps to the state at that tick (default 1200, the IOP is up by then)
// The game's side is complete: memory, threads, VUs, display hardware and the GS. The IOP is not part of it: it
// keeps the state of the normal start, so sounds loaded later in the game can be missing after a load.
// Files hold guest data only and stay valid when the program is rebuilt.
class EeScheduler;

struct Ps2SaveState
{
    static void atSafePoint(EeScheduler &ee); // between two dispatches, no guest code on the host stack
    static bool ready(EeScheduler &ee);       // nothing is waiting with host code to run
    static bool save(EeScheduler &ee, const char *path);
    static bool load(EeScheduler &ee, const char *path);
};
