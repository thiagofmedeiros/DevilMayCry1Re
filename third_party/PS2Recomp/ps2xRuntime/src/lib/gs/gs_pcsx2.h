#pragma once

// PCSX2's graphics engine (third_party/pcsx2, linked into the program) as the renderer. The GS front end hands
// it the GIF packets as they come, the scheduler its vblanks; it draws on the GPU and shows the picture in a
// window laid over the game's. PS2X_GS_BACKEND=gl or cpu selects this runtime's own renderers instead.

#include <cstdint>
#include <vector>

struct GSRegisters;

namespace gspcsx2
{
    bool Enabled();
    // False when PS2X_GS_BACKEND asks for one of this runtime's own renderers.
    bool Wanted();
    // Around the creation of the window (gl_swap_hold.cpp).
    void HoldGlSwaps(bool hold);

    // Main thread. window: the program's window (HWND); outputHeight: lines of the chosen resolution.
    bool Open(void *window, int outputWidth, int outputHeight, bool widescreen, GSRegisters *regs);
    void Close();
    // Main thread, every pass of the window loop: follows the window's size. The whole
    // picture is shown at that aspect. visible = false uncovers the program's own window.
    // bars = part of the height left out at the top and at the bottom. movie: both are a movie's; a field that is
    // not of the movie (it uses whole frames, everything else half ones) is shown with otherAspect instead.
    void Window(float aspect, float bars, bool visible, bool movie, float otherAspect);

    // GS front end. The signal registers in the packets are applied to the display registers here.
    void Packet(const uint8_t *data, uint32_t sizeBytes);
    void Register(uint8_t reg, uint64_t value);
    void Upload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint64_t trxdir, const uint8_t *data, uint32_t sizeBytes);
    uint32_t Read(uint8_t *dst, uint32_t sizeBytes);

    // Game thread: a vblank began. The field is shown behind the drawing already queued.
    void Vblank(uint64_t tick);

    // Game thread, every frame while it stays: text over the picture, drawn at the display's resolution.
    // See pcsx2/host/gs_subtitles.h.
    void Subtitle(const char *text, float left = -1.0f, float top = -1.0f, bool more = false);

    // Save states (ps2_save_state.cpp).
    bool SaveState(std::vector<uint8_t> &out);
    bool LoadState(const std::vector<uint8_t> &in);
}
