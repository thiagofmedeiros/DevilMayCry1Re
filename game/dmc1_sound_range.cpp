// The game fades a sound with its distance from the camera and drops it to nothing past a range given by the caller.
// Some cameras stand so far away that Dante's own shots, steps and sword are silent (the cliff path of the first
// mission: volume 0 instead of 80). Here a camera counts as no farther from Dante than kFarthest for the sounds
// around Dante: their range grows in the same proportion. Nearer cameras are left exactly as they were.
// DMC1_SE_TRACE=1 lists every sound; DMC1_SE_ORIGINAL=1 leaves the game's own ranges.
#include "game_overrides.h"
#include "ps2_runtime.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2_syscalls
{
    uint64_t GetCurrentVSyncTick(PS2Runtime *runtime);
}

namespace dmc1
{
    constexpr uint32_t kSeCall = 0x001A1230, kSeRequest = 0x003C9FC0, kPlayer = 0x005EC344;
    constexpr uint32_t kCamera = 0x00752EC0, kCameraBase = 0x00752EC4; // the camera now, and as set for this place
    constexpr float kFarthest = 10500.0f;                              // the widest ordinary views are about this far
    constexpr float kAround = 6000.0f;

    static PS2Runtime::RecompiledFunction origSeCall = nullptr, origSeRequest = nullptr;
    static bool trace = false, original = false;

    struct Place { float x, y, z; };
    static float distance(const Place &a, const Place &b) { return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z); }

    static void seCallHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const auto read = [&](uint32_t address, auto value)
        {
            std::memcpy(&value, rdram + (address & 0x1FFFFFC), sizeof(value));
            return value;
        };
        const uint32_t place = getRegU32(ctx, 5), player = read(kPlayer, 0u), camera = read(kCamera, 0u), base = read(kCameraBase, 0u);
        const float range = ctx->f[12];
        if (place && player && camera && base)
        {
            const Place sound = read(place, Place{}), dante = read(player + 0x120, Place{});
            // The listener, as in Get_cam_pos_view: a wider lens moves it away from what the camera looks at.
            const Place eye = read(camera + 0x190, Place{}), target = read(camera + 0x1A0, Place{});
            const float normal = read(base + 0x180, 0.0f), zoom = normal > 0.0f ? read(camera + 0x1B0, 0.0f) / normal : 1.0f;
            const Place ear{target.x + (eye.x - target.x) * zoom, target.y + (eye.y - target.y) * zoom, target.z + (eye.z - target.z) * zoom};
            const float away = distance(ear, dante);
            if (!original && away > kFarthest && std::isfinite(away) && distance(sound, dante) < kAround)
                ctx->f[12] = range * (away / kFarthest);
            if (trace)
                std::printf("[se] tick %llu id %04x fixed %u range %.0f at %.0f %.0f %.0f player %.0f %.0f %.0f from %x\n"
                            "[se]   listener %.0f from dante, %.0f from the sound, zoom %.2f, range now %.0f\n",
                            static_cast<unsigned long long>(ps2_syscalls::GetCurrentVSyncTick(rt)), getRegU32(ctx, 4) & 0xFFFF,
                            getRegU32(ctx, 6), range, sound.x, sound.y, sound.z, dante.x, dante.y, dante.z, getRegU32(ctx, 31),
                            away, distance(ear, sound), zoom, ctx->f[12]);
        }
        origSeCall(rdram, ctx, rt);
    }

    static void seRequestHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        std::printf("[se]   request %x volume %d side %d\n", getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6));
        origSeRequest(rdram, ctx, rt);
    }

    void installSoundRange(PS2Runtime &runtime)
    {
        trace = std::getenv("DMC1_SE_TRACE") != nullptr;
        original = std::getenv("DMC1_SE_ORIGINAL") != nullptr;
        if ((origSeCall = runtime.lookupFunction(kSeCall)))
            runtime.replaceFunction(kSeCall, seCallHook);
        if (trace && (origSeRequest = runtime.lookupFunction(kSeRequest)))
            runtime.replaceFunction(kSeRequest, seRequestHook);
    }
}
