// The shadow volumes skip each triangle with a corner outside the view. The function that tests the corners does a fourth
// test and reads the clip flags in the very next instruction, when the VU0 has not finished that test: on the machine it
// gives the flags of the first three, the corners. Ours finishes each test at once, so the first corner was pushed out and
// triangles that begin behind the camera were drawn as black shapes on the walls.
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

namespace dmc1
{
    constexpr uint32_t kCornersOutside = 0x001DA1C0; // katVu0Clip_shw_wc

    static PS2Runtime::RecompiledFunction origCornersOutside = nullptr;

    static void cornersOutsideHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origCornersOutside(rdram, ctx, rt);
        SET_GPR_U32(ctx, 2, (ctx->vu0_clip_flags >> 6) & 0x3FFFF);
    }

    void installShadowClip(PS2Runtime &runtime)
    {
        if ((origCornersOutside = runtime.lookupFunction(kCornersOutside)))
            runtime.replaceFunction(kCornersOutside, cornersOutsideHook);
    }
}
