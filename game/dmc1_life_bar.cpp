// The life bar without a gap between the dragon's head and the rod.
//
// The bar is made of five pieces placed on whole pixels of the 512x448 picture, and the drawings of the first two
// leave a little less than a pixel between them. The console's blurred pixel hides that; at 4K it is a line through
// the bar. The rod starts one pixel earlier here, under the head's end. Nothing else moves.
#include "game_overrides.h"
#include "ps2_runtime.h"

#include <cstring>

namespace dmc1
{
    constexpr uint32_t kLifeGaugeTrans = 0x003BBA70; // builds the sprites of the life bars
    constexpr uint32_t kGauges = 0x009ED3A0, kGaugeSize = 0x7E0, kGaugeCount = 2;
    constexpr uint32_t kHeadRight = 0x28, kRodLeft = 0x48; // the positions (x in the low half, 1/16 pixel) in a gauge
    constexpr uint32_t kOverlap = 6 * 16;                  // the game's own is 5 pixels

    static PS2Runtime::RecompiledFunction origLifeGauge = nullptr;

    static void lifeGaugeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origLifeGauge(rdram, ctx, rt);
        for (uint32_t i = 0; i < kGaugeCount; ++i)
        {
            uint8_t *gauge = rdram + kGauges + i * kGaugeSize;
            uint16_t right = 0, left = 0;
            std::memcpy(&right, gauge + kHeadRight, 2);
            std::memcpy(&left, gauge + kRodLeft, 2);
            if (gauge[0] == 0 || left > right || right - left >= static_cast<int>(kOverlap))
                continue;
            left = static_cast<uint16_t>(right - kOverlap);
            std::memcpy(gauge + kRodLeft, &left, 2);
        }
    }

    void installLifeBar(PS2Runtime &runtime)
    {
        if ((origLifeGauge = runtime.lookupFunction(kLifeGaugeTrans)))
            runtime.replaceFunction(kLifeGaugeTrans, lifeGaugeHook);
    }
}
