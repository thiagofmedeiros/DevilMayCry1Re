#pragma once

#include <array>
#include <cstdint>

namespace ps2x::iop::detail
{
    // Weights of the last four decoded samples, oldest first, for each 1/256 of a sample.
    extern const std::array<std::array<int16_t, 4>, 256> kSpu2Weights;

    inline int32_t interpolateSpu2(const std::array<int32_t, 4> &last, uint32_t pitchCounter)
    {
        const auto &weights = kSpu2Weights[(pitchCounter >> 4u) & 0xFFu];
        return ((weights[0] * last[0]) >> 15) + ((weights[1] * last[1]) >> 15) + ((weights[2] * last[2]) >> 15) +
               ((weights[3] * last[3]) >> 15);
    }
}
