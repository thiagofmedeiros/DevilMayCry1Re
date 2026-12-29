#pragma once
#include <atomic>
#include <cstdint>

namespace ps2_stubs
{
    // Black lines above (and as many below) the picture inside the movie being played, as a part of its height.
    // Set by the game's code, which knows the movie; 0 = none or not known.
    inline std::atomic<float> movieBars{0.0f};

    // The last vsync a flat 4:3 screen (title, menus) was drawn: on a wide screen those get bars at the sides.
    inline std::atomic<uint64_t> flatScreenTick{0};
}
