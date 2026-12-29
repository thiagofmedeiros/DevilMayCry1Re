// DMC1_SND_TRACE=1: every call into the game's stream functions, with the state of its sound request queue.
#include "game_overrides.h"
#include "ps2_runtime.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace dmc1
{
    struct SoundFn
    {
        uint32_t address;
        const char *name;
        PS2Runtime::RecompiledFunction original;
    };
    static SoundFn soundFns[] = {
        {0x001A2040, "SndAdsBindPlay", nullptr}, {0x001A2360, "SndAdsBindPlaySet", nullptr},
        {0x001A25C0, "SndAdsStart", nullptr},    {0x001A21F0, "SndAdsStop", nullptr},
        {0x001A2280, "SndAdsFadeout", nullptr},  {0x003CA710, "SdrXagStandby2", nullptr},
        {0x003CA850, "SdrXagStart", nullptr},    {0x003CAA70, "SdrXagSetCore", nullptr},
        {0x003CA8C0, "SdrXagFadeout", nullptr},  {0x003CA970, "SdrXagStop", nullptr},
        {0x003CA7B0, "SdrXagSetSkip3", nullptr},
    };

    template <int I>
    static void soundHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const auto word = [&](uint32_t address)
        { uint32_t v = 0; std::memcpy(&v, rdram + address, 4); return v; };
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), ra = getRegU32(ctx, 31), sp = getRegU32(ctx, 29);
        std::printf("[dmc1:snd] > %s(%x, %x) ra=%x sp=%x write=%u read=%u\n", soundFns[I].name, a0, a1, ra, sp, word(0x9F4A78), word(0x9F4A80));
        soundFns[I].original(rdram, ctx, rt);
        std::printf("[dmc1:snd] < %s v0=%x write=%u read=%u\n", soundFns[I].name, getRegU32(ctx, 2), word(0x9F4A78), word(0x9F4A80));
        std::fflush(stdout);
    }

    template <int I = 0>
    static void installFrom(PS2Runtime &runtime)
    {
        if constexpr (I < static_cast<int>(std::size(soundFns)))
        {
            soundFns[I].original = runtime.lookupFunction(soundFns[I].address);
            if (soundFns[I].original)
                runtime.replaceFunction(soundFns[I].address, soundHook<I>);
            installFrom<I + 1>(runtime);
        }
    }

    void installSoundTrace(PS2Runtime &runtime)
    {
        if (std::getenv("DMC1_SND_TRACE"))
            installFrom(runtime);
    }
}
