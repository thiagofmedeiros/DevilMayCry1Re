#ifndef PS2_VU1_FAST_H
#define PS2_VU1_FAST_H

#include <cstdint>
#include <vector>

struct VU1State;
class PS2Memory;

// Fast VU1 micro-mode executor.
//
// Executes microprograms with immediate register results and a light timing
// model (per-lane VF / VI / Q readiness stalls, 4-cycle MAC/status/clip flag
// latency, IALU->branch old-value quirk). It is an order of magnitude cheaper
// than the cycle-accurate VU1Interpreter and produces the same architectural
// results for well-formed microcode (real VUs interlock on data hazards).
//
// XGKICK packets are snapshotted at issue time and submitted on PATH1, or
// appended to `kickSink` when one is given (verification runs).
namespace ps2x::vu1fast
{
    enum class Result
    {
        Ended,       // program reached its E-bit (or a D/T halt)
        Budget,      // cycle budget exhausted, state is resumable
        Unsupported  // stopped before an instruction this engine does not handle;
                     // state.pc points at it, so the exact interpreter can resume
    };

    // Returns true when the engine is enabled (default). PS2X_VU1_EXACT=1 disables it.
    bool enabled();

    // Snapshot a GIF packet from VU1 memory and send it on PATH1 (or to `sink`).
    void submitKickRaw(const uint8_t *data, uint32_t dataSize, uint32_t qwAddr, PS2Memory *memory,
                       std::vector<uint8_t> *sink);

    Result run(VU1State &state, const uint8_t *code, uint32_t codeSize,
               uint8_t *data, uint32_t dataSize, PS2Memory *memory,
               uint32_t maxCycles, std::vector<uint8_t> *kickSink = nullptr);
}

#endif
