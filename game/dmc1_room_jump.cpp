// For tests: DMC1_GOTO=tick/room/x/y/z/angle,... goes to a room (hexadecimal, as in the names of the FSD files) at a
// tick, with the game's own function for doors. The places in front of the doors are in the room files.
// DMC1_CALL=tick/address/a0/a1,... calls any function of the game (hexadecimal), such as Mission_end_set.
// With address 0 it sets the bits a1 of the word at a0: what the game remembers of the story.
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ps2_syscalls
{
    uint64_t GetCurrentVSyncTick(PS2Runtime *runtime);
}

namespace dmc1
{
    constexpr uint32_t kDoorCheck = 0x0019DAD0, kJumpScene = 0x002C9B50; // (room, place)
    constexpr uint32_t kPlace = 0x000C0200;                             // free memory, see dmc1_subtitles.cpp

    struct Jump { unsigned long long tick; unsigned room; float place[4]; unsigned function, a0, a1; };
    static std::vector<Jump> jumps;
    static size_t next = 0;
    static PS2Runtime::RecompiledFunction origDoorCheck = nullptr, origJumpScene = nullptr, origFadeSet = nullptr;

    static void doorCheckHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origDoorCheck(rdram, ctx, rt);
        if (next >= jumps.size() || ps2_syscalls::GetCurrentVSyncTick(rt) < jumps[next].tick)
            return;
        const Jump &jump = jumps[next++];
        std::printf("[dmc1] test: room %x function %x at tick %llu\n", jump.room, jump.function,
                    static_cast<unsigned long long>(ps2_syscalls::GetCurrentVSyncTick(rt)));
        std::fflush(stdout);
        R5900Context call = *ctx;
        SET_GPR_U32(&call, 4, jump.a0);
        SET_GPR_U32(&call, 5, jump.a1);
        if (jump.room)
            std::memcpy(rdram + kPlace, jump.place, sizeof(jump.place));
        if (!jump.function)
        {
            uint32_t value;
            std::memcpy(&value, rdram + (jump.a0 & 0x1FFFFFC), 4);
            value |= jump.a1;
            std::memcpy(rdram + (jump.a0 & 0x1FFFFFC), &value, 4);
        }
        else if (const auto function = rt->lookupFunction(jump.function))
            function(rdram, &call, rt);
    }

    static void jumpSceneHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) // says who changes the room
    {
        float p[4];
        std::memcpy(p, rdram + (getRegU32(ctx, 5) & 0x1FFFFF0), sizeof(p));
        std::printf("[dmc1] jump: room %x place %x (%g %g %g %g) from %x at tick %llu\n", getRegU32(ctx, 4), getRegU32(ctx, 5),
                    p[0], p[1], p[2], p[3], getRegU32(ctx, 31),
                    static_cast<unsigned long long>(ps2_syscalls::GetCurrentVSyncTick(rt)));
        std::fflush(stdout);
        origJumpScene(rdram, ctx, rt);
    }

    static void fadeSetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) // the same for the fades
    {
        std::printf("[dmc1] fade: %x %x %x %x from %x at tick %llu\n", getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6),
                    getRegU32(ctx, 7), getRegU32(ctx, 31),
                    static_cast<unsigned long long>(ps2_syscalls::GetCurrentVSyncTick(rt)));
        std::fflush(stdout);
        origFadeSet(rdram, ctx, rt);
    }

    void installRoomJump(PS2Runtime &runtime)
    {
        for (const char *name : {"DMC1_GOTO", "DMC1_CALL"})
        {
            for (const char *list = std::getenv(name); list; list = std::strchr(list, ','), list += list != nullptr)
            {
                Jump j{};
                if (name[5] == 'G' && std::sscanf(list, "%llu/%x/%f/%f/%f/%f", &j.tick, &j.room, &j.place[0], &j.place[1],
                                                  &j.place[2], &j.place[3]) >= 5)
                    j.function = kJumpScene, j.a0 = j.room, j.a1 = kPlace;
                else if (name[5] != 'C' || std::sscanf(list, "%llu/%x/%x/%x", &j.tick, &j.function, &j.a0, &j.a1) < 2)
                    continue;
                jumps.push_back(j);
            }
        }
        std::stable_sort(jumps.begin(), jumps.end(), [](const Jump &a, const Jump &b) { return a.tick < b.tick; });
        if (!jumps.empty() && (origDoorCheck = runtime.lookupFunction(kDoorCheck)))
            runtime.replaceFunction(kDoorCheck, doorCheckHook);
        if (!jumps.empty() && (origJumpScene = runtime.lookupFunction(kJumpScene)))
            runtime.replaceFunction(kJumpScene, jumpSceneHook);
        if (!jumps.empty() && (origFadeSet = runtime.lookupFunction(0x0015A690)))
            runtime.replaceFunction(0x0015A690, fadeSetHook);
    }
}
