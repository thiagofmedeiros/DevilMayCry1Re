// For tests: DMC1_FIGHT=tick fights by itself from that tick on, as a player does: lock on, go to the head of the enemy and
// use the sword on it, the guns while it flies out of reach, Devil Trigger when it can.
// DMC1_LIFE=tick/life: from that tick on no enemy has more life than this, to come to the end of a fight sooner.
// DMC1_SWORD=tick/number gives a sword (0 Alastor, 1 Ifrit, 4 Force Edge); it is in the hand from the next room on.
// DMC1_SHOOT=1: fly in line with the enemy and shoot (the first fight against Mundus).
// DMC1_SEALS=address/object,object..: while bit 0 at the address is off, hit the nearest of these objects of the room
// (the light seals of Nightmare: 9ff720/1,3,9,11).
// DMC1_WALK=tick/x/z/x/z...: from that tick on he runs to these places, jumps when something is in the way, and presses
// the button for doors at the last one. The fight begins after that.
#include "game_overrides.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ps2_syscalls
{
    uint64_t GetCurrentVSyncTick(PS2Runtime *runtime);
}

namespace ps2_stubs // Kernel/Stubs/Pad.cpp
{
    void setPadOverrideState(uint16_t buttons, uint8_t lx, uint8_t ly, uint8_t rx, uint8_t ry);
    void clearPadOverrideState();
}

namespace dmc1
{
    constexpr uint32_t kDoorCheck = 0x0019DAD0; // runs each frame while the player has control
    constexpr uint32_t kCharacters = 0x005EC344; // the player, then the enemies
    constexpr uint32_t kPlace = 0x120, kTurn = 0xD4, kLife = 0x10A6, kSword = 0x1440;
    constexpr uint32_t kCamera = 0x00752EC0, kFound = 0x0075414C, kNewSword[] = {0x008B2D10, 0x008B2D19};
    constexpr uint16_t kL1 = 0x0400, kR1 = 0x0800, kStrike = 0x2000, kShoot = 0x8000;  // circle, square; triangle jumps
    constexpr float kHead = 800.0f;

    constexpr uint32_t kFadeTrans = 0x0015A760;  // runs each frame, also while the game waits on a text
    constexpr uint16_t kConfirm = 0x4000;

    static PS2Runtime::RecompiledFunction origDoorCheck = nullptr, origFadeTrans = nullptr;
    static uint64_t played = 0;
    static unsigned long long fightFrom = ~0ull, swordAt = ~0ull;
    static unsigned sword = 0;
    static bool fightWanted = false;
    static unsigned long long lifeAt = ~0ull;
    static int mostLife = 0;
    static uint32_t sealsLit = 0, seals[8] = {};
    static int sealCount = 0;
    constexpr uint32_t kRoomObjects = 0x00899AB0;

    template <typename T> static T get(const uint8_t *rdram, uint32_t address)
    {
        T value;
        std::memcpy(&value, rdram + (address & 0x1FFFFFF), sizeof(T));
        return value;
    }

    static float walk[32];
    static int walkCount = 0, walkNext = 0;
    static unsigned long long walkFrom = ~0ull;

    // Runs to the next place of DMC1_WALK; false when there is none.
    static bool walkOn(const uint8_t *rdram, uint64_t tick)
    {
        static uint64_t moved = 0, arrived = 0;
        static float lastX = 0, lastZ = 0;
        if (walkNext >= walkCount)
        {
            if (!arrived || tick > arrived + 60)
                return false;
            ps2_stubs::setPadOverrideState(uint16_t(~(tick % 20 < 4 ? kConfirm : 0)), 0x80, 0x80, 0x80, 0x80);
            return true;
        }
        const uint32_t player = get<uint32_t>(rdram, kCharacters), matrix = get<uint32_t>(rdram, kCamera) + 0x10;
        const float px = get<float>(rdram, player + kPlace), pz = get<float>(rdram, player + kPlace + 8);
        const float x = walk[walkNext] - px, z = walk[walkNext + 1] - pz, distance = std::hypot(x, z);
        if (tick % 60 == 0)
            std::printf("[dmc1] walk: tick %llu at %.0f %.0f %.0f, %.0f to go\n", static_cast<unsigned long long>(tick), px,
                        get<float>(rdram, player + kPlace + 4), pz, distance);
        if (!moved || std::hypot(px - lastX, pz - lastZ) > 100.0f)
            moved = tick, lastX = px, lastZ = pz;
        if (distance < 300.0f)
            walkNext += 2, moved = 0, arrived = tick;
        const auto axis = [&](uint32_t row, float sign) {
            const float mx = get<float>(rdram, matrix + 4 * row), mz = get<float>(rdram, matrix + 0x20 + 4 * row);
            const float v = sign * (x * mx + z * mz) / std::max(1e-6f, std::hypot(mx, mz)) / std::max(1.0f, distance);
            return uint8_t(std::lround(127.5f + 127.5f * std::clamp(v * 1.4f, -1.0f, 1.0f)));
        };
        const uint16_t jump = tick > moved + 20 && tick % 50 < 25 ? 0x1000 : 0;
        ps2_stubs::setPadOverrideState(uint16_t(~jump), axis(0, 1.0f), axis(3, -1.0f), 0x80, 0x80);
        return true;
    }

    struct Enemy { uint32_t at = 0; float x = 0, z = 0, distance = 1e9f; };
    static Enemy nearest(const uint8_t *rdram, uint32_t player)
    {
        Enemy found;
        bool foundSkull = false;
        float nearestFar = 1e9f;
        for (uint32_t i = 1; i < 32; ++i)
        {
            const uint32_t e = get<uint32_t>(rdram, kCharacters + 4 * i);
            if (!(get<uint8_t>(rdram, e) & 1) || get<int16_t>(rdram, e + kLife) <= 0)
                continue;
            const bool skull = get<uint8_t>(rdram, e + 0x12) == 8; // nothing hurts them until they bite: last
            if (found.at && skull != foundSkull)
            {
                if (skull)
                    continue;
                found = {}, nearestFar = 1e9f;
            }
            const float x = get<float>(rdram, e + kPlace) - get<float>(rdram, player + kPlace);
            const float z = get<float>(rdram, e + kPlace + 8) - get<float>(rdram, player + kPlace + 8);
            const float up = get<float>(rdram, e + kPlace + 4) - get<float>(rdram, player + kPlace + 4);
            const float distance = std::hypot(x, z), far = std::hypot(distance, 3.0f * up); // on his floor first
            if (far < nearestFar && distance < 40000.0f) // the others wait outside for their scene
                found = {e, x, z, distance}, foundSkull = skull, nearestFar = far;
        }
        return found;
    }

    // The nearest light seal, while they are off.
    static Enemy nearestSeal(const uint8_t *rdram, uint32_t player)
    {
        Enemy found;
        if (!sealCount || (get<uint32_t>(rdram, sealsLit) & 1))
            return found;
        for (int i = 0; i < sealCount; ++i)
        {
            const uint32_t o = get<uint32_t>(rdram, kRoomObjects + 4 * seals[i]);
            if (get<float>(rdram, o + kPlace) == 0.0f && get<float>(rdram, o + kPlace + 8) == 0.0f) // not in this room
                continue;
            const float x = get<float>(rdram, o + kPlace) - get<float>(rdram, player + kPlace);
            const float z = get<float>(rdram, o + kPlace + 8) - get<float>(rdram, player + kPlace + 8);
            if (const float distance = std::hypot(x, z); o && distance < found.distance)
                found = {o, x, z, distance};
        }
        return found;
    }

    static void play(uint8_t *rdram, uint64_t tick)
    {
        const uint32_t player = get<uint32_t>(rdram, kCharacters);
        const Enemy enemy = nearest(rdram, player);
        if (!enemy.at)
        {
            // The last form of Mundus without life: shoot until the Devil Trigger is full, then use it for the big shot.
            for (uint32_t i = 1; i < 32; ++i)
            {
                const uint32_t e = get<uint32_t>(rdram, kCharacters + 4 * i);
                if (!e || !(get<uint8_t>(rdram, e) & 1) || get<uint8_t>(rdram, e + 0x12) != 0x17)
                    continue;
                uint16_t pressed = kR1;
                if (tick % 10 >= 2 && tick % 10 < 6)
                    pressed |= kShoot;
                if (tick % 120 < 6)
                    pressed |= kL1;
                if (tick % 300 == 0)
                    std::printf("[dmc1] fight: tick %llu big shot, life %d\n", static_cast<unsigned long long>(tick),
                                get<int16_t>(rdram, player + kLife));
                return ps2_stubs::setPadOverrideState(uint16_t(~pressed), 0x80, 0x80, 0x80, 0x80);
            }
            return ps2_stubs::clearPadOverrideState();
        }

        // The enemy's direction as the camera sees it: the rows of its matrix are right, up, depth, forward.
        const uint32_t matrix = get<uint32_t>(rdram, kCamera) + 0x10;
        // Its head is where it can be hurt: from behind first round to the side, then to the place before its head.
        const float turn = get<float>(rdram, enemy.at + kTurn), faceX = std::sin(turn), faceZ = std::cos(turn);
        const float ahead = -(faceX * enemy.x + faceZ * enemy.z), aside = -(faceZ * enemy.x - faceX * enemy.z);
        const bool inFront = ahead > 500.0f && std::fabs(aside) < 350.0f;
        float toFront = kHead, toSide = 0.0f;
        if (ahead < 0.0f)
            toFront = 600.0f, toSide = aside < 0.0f ? -1500.0f : 1500.0f;
        const float goX = enemy.x + toFront * faceX + toSide * faceZ, goZ = enemy.z + toFront * faceZ - toSide * faceX;
        const Enemy seal = nearestSeal(rdram, player);
        const bool atHead = inFront && ahead < kHead + 250.0f;
        if (tick >= lifeAt && get<int16_t>(rdram, enemy.at + kLife) > mostLife)
        {
            const int16_t life = int16_t(mostLife);
            std::memcpy(rdram + ((enemy.at + kLife) & 0x1FFFFFF), &life, sizeof(life));
        }
        static uint32_t last = 0;
        static int lastLife = 0;
        const int life = get<int16_t>(rdram, enemy.at + kLife);
        if (last == enemy.at && life != lastLife)
        {
            std::printf("[dmc1] hit: tick %llu -%d left %d distance %.0f height %.0f%s move %x %x\n",
                        static_cast<unsigned long long>(tick), lastLife - life, life, enemy.distance,
                        get<float>(rdram, player + kPlace + 4), inFront ? " in front" : "", get<uint32_t>(rdram, player),
                        get<uint32_t>(rdram, player + kSword));
            std::fflush(stdout);
        }
        static uint64_t hurt = 0;
        if (last != enemy.at || life != lastLife)
            hurt = tick;
        const bool gunsHelp = (tick - hurt) / 600 % 2 == 0; // else go to it
        last = enemy.at;
        lastLife = life;
        if (tick % 300 == 0)
        {
            std::printf("[dmc1] fight: tick %llu life %d enemy %x life %d distance %.0f height %.0f%s\n",
                        static_cast<unsigned long long>(tick), get<int16_t>(rdram, player + kLife), enemy.at,
                        enemy.at ? get<int16_t>(rdram, enemy.at + kLife) : 0, enemy.distance,
                        get<float>(rdram, player + kPlace + 4), inFront ? " in front" : "");
            std::fflush(stdout);
        }
        const auto axis = [](float v) { return uint8_t(std::lround(127.5f + 127.5f * std::clamp(v * 1.4f, -1.0f, 1.0f))); };
        const auto towards = [&](uint32_t row, float toX, float toZ) {
            const float x = get<float>(rdram, matrix + 4 * row), z = get<float>(rdram, matrix + 0x20 + 4 * row);
            return (x * toX + z * toZ) / std::max(1e-6f, std::hypot(x, z)) / std::max(1.0f, std::hypot(toX, toZ));
        };
        float right = towards(0, goX, goZ), forward = towards(3, goX, goZ);
        uint16_t pressed = 0;
        const auto tap = [&](uint16_t button, uint64_t every, uint64_t at = 0) {
            if (tick % every >= at && tick % every < at + 4)
                pressed |= button;
        };
        static const bool shootOnly = std::getenv("DMC1_SHOOT") != nullptr;
        if (shootOnly)
        {
            // Level with the middle of its body: that far to the side and up.
            const uint32_t bones = get<uint32_t>(rdram, enemy.at + 0x130);
            const float x = get<float>(rdram, bones + 48) - get<float>(rdram, player + kPlace);
            const float up = get<float>(rdram, bones + 52) - get<float>(rdram, player + kPlace + 4);
            const float z = get<float>(rdram, bones + 56) - get<float>(rdram, player + kPlace + 8);
            const float side = towards(0, x, z) * std::hypot(x, z);
            if (tick % 300 == 0)
                std::printf("[dmc1] aim: side %.0f up %.0f\n", side, up);
            tap(kShoot, 10, 2);
            tap(kStrike, 90, 40);
            tap(kL1, 240, 120);
            ps2_stubs::setPadOverrideState(uint16_t(~pressed), axis(side / 2000.0f), axis(up / 2000.0f), 0x80, 0x80);
            return;
        }
        if (seal.at)
        {
            if (seal.distance > 700.0f) // faster than he runs: with the lights off the enemy swallows him
            {
                const float left = 40.0f / seal.distance;
                const float at[] = {get<float>(rdram, player + kPlace) + left * seal.x, get<float>(rdram, player + kPlace + 8) + left * seal.z};
                std::memcpy(rdram + ((player + kPlace) & 0x1FFFFFF), &at[0], 4);
                std::memcpy(rdram + ((player + kPlace + 8) & 0x1FFFFFF), &at[1], 4);
            }
            if (tick % 300 == 0)
                std::printf("[dmc1] seal %x distance %.0f\n", seal.at, seal.distance);
            if (seal.distance < 700.0f)
                tap(kStrike, 30, 2);
            ps2_stubs::setPadOverrideState(uint16_t(~pressed), axis(towards(0, seal.x, seal.z)), axis(-towards(3, seal.x, seal.z)), 0x80, 0x80);
            return;
        }
        // Nightmare: its core is at the far end of the body; round the side to it, then the sword without the lock.
        if (get<uint8_t>(rdram, enemy.at + 0x12) == 29 || get<uint8_t>(rdram, enemy.at + 0x12) == 30)
        {
            uint32_t body = enemy.at;
            for (uint32_t i = 1; i < 32 && get<uint8_t>(rdram, body + 0x12) != 29; ++i)
                body = get<uint32_t>(rdram, kCharacters + 4 * i);
            const uint32_t bones = get<uint32_t>(rdram, body + 0x130);
            const float px = get<float>(rdram, player + kPlace), pz = get<float>(rdram, player + kPlace + 8);
            const float rootX = get<float>(rdram, bones + 48), rootZ = get<float>(rdram, bones + 56);
            const float coreX = get<float>(rdram, bones + 7 * 64 + 48), coreZ = get<float>(rdram, bones + 7 * 64 + 56);
            const float length = std::max(1.0f, std::hypot(coreX - rootX, coreZ - rootZ));
            const float ux = (coreX - rootX) / length, uz = (coreZ - rootZ) / length;
            const float past = (px - coreX) * ux + (pz - coreZ) * uz, off = (px - coreX) * uz - (pz - coreZ) * ux;
            const float distance = std::hypot(px - coreX, pz - coreZ);
            float x = coreX - px, z = coreZ - pz;
            if (past < 100.0f)
            {
                const float side = off < 0.0f ? -1800.0f : 1800.0f;
                x += uz * side + ux * 900.0f;
                z += -ux * side + uz * 900.0f;
            }
            else if (distance < 800.0f)
                tap(kStrike, 12, 2);
            if (tick % 300 == 0)
                std::printf("[dmc1] core distance %.0f past %.0f aside %.0f\n", distance, past, off);
            ps2_stubs::setPadOverrideState(uint16_t(~pressed), axis(towards(0, x, z)), axis(-towards(3, x, z)), 0x80, 0x80);
            return;
        }
        // The last form of Mundus: its body stops him far from its middle; locked on, the sword and the guns in turn.
        if (get<uint8_t>(rdram, enemy.at + 0x12) == 0x17 && enemy.distance < 3600.0f)
        {
            pressed |= kR1;
            if (tick % 240 < 160)
                tap(kStrike, 12, 2);
            else
                tap(kShoot, 10, 2);
            tap(kL1, 480, 60);
            const float closer = tick % 60 < 20 ? 1.0f : 0.0f;
            ps2_stubs::setPadOverrideState(uint16_t(~pressed), axis(closer * towards(0, enemy.x, enemy.z)),
                                           axis(-closer * towards(3, enemy.x, enemy.z)), 0x80, 0x80);
            return;
        }
        // Within reach: always the sword, looking at the enemy, a step closer to its head between the strokes.
        const bool onTop = get<float>(rdram, player + kPlace + 4) > 500.0f && enemy.distance < 900.0f;
        if (onTop || (enemy.distance < kHead + 600.0f && ahead > 0.0f))
        {
            static uint64_t changed = 0;
            if (tick - changed > 720)
                changed = tick;
            if (tick - changed < 6)
                pressed |= kL1;
            tap(kStrike, 12, 2);
            if (tick % 60 < 48 || onTop || atHead)
            {
                pressed |= kR1;
                right = forward = 0.0f;
            }
        }
        else if (gunsHelp && get<float>(rdram, enemy.at + kPlace + 4) - get<float>(rdram, player + kPlace + 4) > 600.0f && enemy.distance < 6000.0f)
        {
            pressed |= kR1;
            tap(kShoot, 10, 2);
            right = forward = 0.0f;
        }
        ps2_stubs::setPadOverrideState(uint16_t(~pressed), axis(right), axis(-forward), 0x80, 0x80);
    }

    static void doorCheckHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origDoorCheck(rdram, ctx, rt);
        const uint64_t tick = ps2_syscalls::GetCurrentVSyncTick(rt);
        if (tick >= swordAt)
        {
            swordAt = ~0ull;
            const uint32_t player = get<uint32_t>(rdram, kCharacters) & 0x1FFFFFF;
            rdram[player + kSword] = uint8_t(sword);
            rdram[kFound] |= sword == 0 ? 4 : sword == 1 ? 2 : 0;
            for (const uint32_t at : kNewSword)
                rdram[at] = 1;
        }
        static uint64_t walked = 0;
        if (tick >= walkFrom && (tick == walked || walkOn(rdram, tick)))
        {
            played = walked = tick;
            return;
        }
        if (tick >= walkFrom && !fightWanted)
        {
            walkFrom = ~0ull;
            ps2_stubs::clearPadOverrideState();
        }
        if (tick >= fightFrom && tick != played) // it runs more than once in a frame
            play(rdram, played = tick);
    }

    // Texts that wait for a button.
    static void fadeTransHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint64_t tick = ps2_syscalls::GetCurrentVSyncTick(rt);
        if (played && tick > played + 60)
            ps2_stubs::setPadOverrideState(uint16_t(~(tick % 60 < 4 ? kConfirm : 0)), 0x80, 0x80, 0x80, 0x80);
        origFadeTrans(rdram, ctx, rt);
    }

    void installTestPlayer(PS2Runtime &runtime)
    {
        const char *fight = std::getenv("DMC1_FIGHT"), *given = std::getenv("DMC1_SWORD"), *way = std::getenv("DMC1_WALK");
        fightWanted = fight != nullptr;
        if (way)
        {
            char *next = nullptr;
            walkFrom = std::strtoull(way, &next, 10);
            while (*next && walkCount < 32)
                walk[walkCount++] = std::strtof(next + 1, &next);
            walkCount &= ~1;
        }
        if (fight)
            fightFrom = std::strtoull(fight, nullptr, 10);
        if (given)
            std::sscanf(given, "%llu/%u", &swordAt, &sword);
        if (const char *life = std::getenv("DMC1_LIFE"))
            std::sscanf(life, "%llu/%d", &lifeAt, &mostLife);
        if (const char *at = std::getenv("DMC1_SEALS"))
        {
            char *next = nullptr;
            sealsLit = uint32_t(std::strtoul(at, &next, 16));
            while (*next && sealCount < 8)
                seals[sealCount++] = uint32_t(std::strtoul(next + 1, &next, 10));
        }
        if ((fight || given || way) && (origDoorCheck = runtime.lookupFunction(kDoorCheck)))
            runtime.replaceFunction(kDoorCheck, doorCheckHook);
        if ((fight || way) && (origFadeTrans = runtime.lookupFunction(kFadeTrans)))
            runtime.replaceFunction(kFadeTrans, fadeTransHook);
    }
}
