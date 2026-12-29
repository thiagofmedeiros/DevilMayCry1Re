// Experience multiplier: red orbs, which buy the skills, count N times when they are earned.
//
// The orbs of the player are the word 0x754624. Four functions add to it during play (one of them
// calls another), so each is wrapped and what the outermost one added is multiplied. Spending,
// loading a game and starting a mission again are not touched. The counter on the screen and the
// orbs of the mission (0x7547FC, Item_gauge_move) follow the orbs of the player by themselves.
//
// Bonus_check gives the rank and the bonus at the end of a mission. The rank looks at the orbs of
// the mission: it gets the number really collected, so the multiplier does not give better ranks.
// The three bonuses it leaves are multiplied, so the result screen shows what is paid.
#include "game_overrides.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>

namespace dmc1
{
    static constexpr uint32_t kOrbs = 0x00754624, kMissionOrbs = 0x007547FC;
    static constexpr uint32_t kBonus = 0x00753ED0; // three words: mission, boss, no damage
    static constexpr int64_t kMostOrbs = 999999999; // the limit of the game (Item_gauge_move)
    static constexpr uint32_t kBonusCheck = 0x004A03A0;
    static constexpr uint32_t kEarn[] = {
        0x001AC6C0, // eff2d_10_move30_r04: an orb flies into the player
        0x003AA350, // Green_orb_get
        0x003A9200, // Om15_R1_die00: an orb is touched
        0x003AAE10, // Set_Crystal5: orbs given at once
    };
    static PS2Runtime::RecompiledFunction origEarn[std::size(kEarn)], origBonusCheck;
    static int32_t times = 1;
    static int depth = 0; // game functions run one at a time and none of these waits

    static int32_t word(const uint8_t *rdram, uint32_t at)
    {
        int32_t v;
        std::memcpy(&v, rdram + at, 4);
        return v;
    }
    static void setWord(uint8_t *rdram, uint32_t at, int64_t v)
    {
        const int32_t w = static_cast<int32_t>(std::min(v, kMostOrbs));
        std::memcpy(rdram + at, &w, 4);
    }

    template <int I>
    static void earnHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const int64_t before = word(rdram, kOrbs);
        ++depth;
        origEarn[I](rdram, ctx, rt);
        --depth;
        const int64_t after = word(rdram, kOrbs);
        if (depth == 0 && before >= 0 && after > before)
            setWord(rdram, kOrbs, before + (after - before) * times);
    }

    static void bonusCheckHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const int32_t collected = word(rdram, kMissionOrbs);
        setWord(rdram, kMissionOrbs, collected / times);
        origBonusCheck(rdram, ctx, rt);
        setWord(rdram, kMissionOrbs, collected);
        for (uint32_t at = kBonus; at < kBonus + 12u; at += 4u)
            if (const int64_t bonus = word(rdram, at); bonus > 0)
                setWord(rdram, at, bonus * times);
    }

    template <int... I>
    static void installEarn(PS2Runtime &runtime, std::integer_sequence<int, I...>)
    {
        ((origEarn[I] = runtime.lookupFunction(kEarn[I]), runtime.replaceFunction(kEarn[I], earnHook<I>)), ...);
    }

    void installOrbMultiplier(PS2Runtime &runtime, int multiplier)
    {
        times = std::clamp(multiplier, 1, 100);
        if (times == 1)
            return;
        installEarn(runtime, std::make_integer_sequence<int, int(std::size(kEarn))>{});
        origBonusCheck = runtime.lookupFunction(kBonusCheck);
        runtime.replaceFunction(kBonusCheck, bonusCheckHook);
    }
}
