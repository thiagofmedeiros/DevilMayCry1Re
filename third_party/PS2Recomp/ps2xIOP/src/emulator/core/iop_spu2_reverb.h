#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ps2x::iop::detail
{
    // The effect unit of one SPU2 core. It works at 24 kHz per side, left and right on alternate
    // samples, on a ring in sound RAM (ESA..EEA), between two 39-tap half-band filters.
    class IopSpu2Reverb
    {
    public:
        // regs: the core's register block; coefficients: its ten words from vIIR (0x774) on.
        // Returns the effect output before EVOL; in and out are 16-bit range.
        std::array<int32_t, 2> step(std::span<uint16_t> ram, std::span<const uint16_t> regs,
                                    std::span<const uint16_t> coefficients, bool writes, int32_t left, int32_t right);

    private:
        std::array<std::array<int16_t, 64>, 2> m_down{};
        std::array<std::array<int16_t, 64>, 2> m_up{};
        uint32_t m_position = 0u;
        uint32_t m_ring = 0u; // moves one word per pair of samples
        bool m_rightTurn = false;
    };
}
