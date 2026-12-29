// 16:9 picture.
//
// The game computes its camera matrices in Trans_Camera. The PS2 picture is always 512 pixels wide, so for a
// 16:9 screen everything is drawn 3/4 as wide: the proportions stay right and more is visible at the sides.
//
// Cutscenes hide the top and bottom 40 of the 448 lines behind black bars (Cinema_scope fades them in and
// out). On a 16:9 screen the bars are left out and the scene fills those lines too, at the same scale as the
// game itself. (Enlarging the part between the bars, as the HD version does, is seen as a zoom whenever a
// scene begins or ends.) DMC1_CUTSCENE_BARS=1 keeps the bars.
//
// The title, the menus and the results are flat pictures drawn for 4:3: they keep that shape, with bars at the
// sides, instead of being stretched.
//
// (sceVu0ViewScreenMatrix cannot be hooked: the translator calls the runtime's own version of it directly.)
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "Stubs/MovieBars.h"

#include <cstdlib>
#include <cstring>

namespace ps2_syscalls
{
    uint64_t GetCurrentVSyncTick(PS2Runtime *runtime);
}

namespace dmc1
{
    constexpr uint32_t kTransCamera = 0x0014E3F0, kCinemaScope = 0x0015B000;
    constexpr uint32_t kWorldScreen = 0x50, kViewScreen = 0xD0;      // matrices in the camera
    constexpr uint32_t kDrawFlags = 0x00753E58, kNoBars = 0x00400000;
    constexpr float kCentre = 2048.0f; // of the GS drawing area
    constexpr float kWide = 0.75f;

    static PS2Runtime::RecompiledFunction origTransCamera = nullptr, origCinemaScope = nullptr;

    // Each of these waits for the next frame in its own loop.
    static constexpr struct { uint32_t from, to; } kFlatScreens[] = {
        {0x001A4330, 0x001A6740}, // Title_...: warnings, logo, title
        {0x00215000, 0x00218000}, // CardScreenInit, CardLoad, CardSave, GetCardInfo
        {0x002D8040, 0x002D81E0}, // Status_main: items, map, files
        {0x0047A0E0, 0x0047A3F0}, // Save_main: save and load
        {0x0047EF90, 0x0047F0A0}, // Mission_clear, after the room has faded out
        {0x00483050, 0x00483110}, // Try_again, after the room has faded out
        {0x0049E000, 0x0049F200}, // Game_over_main
        {0x004ED000, 0x004ED100}, // Option_main
        {0x004EEB80, 0x004EEC90}, // Result_main, after the room has faded out
    };
    static bool g_wide = false;

    void noteWait(PS2Runtime *rt, uint32_t from) // the game waits for the next frame, called from this address
    {
        constexpr uint32_t kGameOver = 0x0049E000, kGameOverEnd = 0x0049E5D0, kStep = 0x0075211E;
        if (from >= kGameOver && from < kGameOverEnd && rt->memory().getRDRAM()[kStep] < 2)
            return; // the room is still fading out
        for (const auto &screen : kFlatScreens)
            if (g_wide && from >= screen.from && from < screen.to)
                ps2_stubs::flatScreenTick = ps2_syscalls::GetCurrentVSyncTick(rt);
    }

    static bool flatScreen(PS2Runtime *rt)
    {
        const uint64_t drawn = ps2_stubs::flatScreenTick;
        return drawn && ps2_syscalls::GetCurrentVSyncTick(rt) <= drawn + 3;
    }

    static void transCameraHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t camera = getRegU32(ctx, 4) & 0x1FFFFFF;
        origTransCamera(rdram, ctx, rt);
        if (flatScreen(rt))
            return;

        for (const uint32_t offset : {kWorldScreen, kViewScreen})
        {
            float m[16];
            std::memcpy(m, rdram + camera + offset, sizeof(m));
            for (int i = 0; i < 16; i += 4) // around the centre of the screen
                m[i] = kWide * m[i] + (1.0f - kWide) * kCentre * m[i + 3];
            std::memcpy(rdram + camera + offset, m, sizeof(m));
        }
    }

    static void cinemaScopeHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        uint32_t flags = 0;
        std::memcpy(&flags, rdram + kDrawFlags, 4);
        const uint32_t hidden = flags | kNoBars; // still runs the fade, draws nothing
        std::memcpy(rdram + kDrawFlags, &hidden, 4);
        origCinemaScope(rdram, ctx, rt);
        std::memcpy(rdram + kDrawFlags, &flags, 4);
    }

    void installWidescreen(PS2Runtime &runtime)
    {
        g_wide = true;
        const bool keepBars = std::getenv("DMC1_CUTSCENE_BARS") != nullptr;
        if ((origTransCamera = runtime.lookupFunction(kTransCamera)))
            runtime.replaceFunction(kTransCamera, transCameraHook);
        if (!keepBars && (origCinemaScope = runtime.lookupFunction(kCinemaScope)))
            runtime.replaceFunction(kCinemaScope, cinemaScopeHook);
    }
}
