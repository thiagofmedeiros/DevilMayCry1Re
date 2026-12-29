#include "emulator/core/iop_spu2_interpolation.h"

#include <cmath>
#include <numbers>

namespace ps2x::iop::detail
{
    namespace
    {
        // The formula behind the table in the chip (found by Near, nocash and Ryphecha): it gives
        // the same 256 rows, a windowed sinc whose four weights add up to 0x7F80.
        std::array<std::array<int16_t, 4>, 256> makeWeights()
        {
            constexpr double kSum = 0x7F80;
            constexpr double kPi = std::numbers::pi;
            std::array<double, 512> curve{};
            double total = 0.0;
            for (uint32_t n = 0; n < 512u; ++n)
            {
                const double k = 0.5 + n;
                const double window = 1.0 + (std::cos(kPi * k * 2.0 / 1023.0) - 1.0) * 0.50 +
                                      (std::cos(kPi * k * 4.0 / 1023.0) - 1.0) * 0.08;
                total += curve[511u - n] = std::sin(kPi * k * 2.048 / 1024.0) * window / k;
            }
            for (double &value : curve)
                value *= kSum * 128.0 / total;

            std::array<std::array<int16_t, 4>, 256> weights{};
            for (uint32_t phase = 0; phase < 256u; ++phase)
            {
                const double four[4] = {curve[phase], curve[phase + 256u], curve[511u - phase], curve[255u - phase]};
                const double excess = (four[0] + four[1] + four[2] + four[3] - kSum) / 4.0;
                for (uint32_t i = 0; i < 4u; ++i)
                    weights[255u - phase][i] = static_cast<int16_t>(std::round(four[i] - excess));
            }
            return weights;
        }
    }

    const std::array<std::array<int16_t, 4>, 256> kSpu2Weights = makeWeights();
}
