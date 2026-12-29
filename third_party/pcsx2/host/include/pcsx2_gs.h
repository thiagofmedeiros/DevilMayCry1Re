// SPDX-License-Identifier: GPL-3.0+
// The graphics engine of PCSX2 (GS, Direct3D 11) as the game's renderer: plain types only, so nothing of
// PCSX2's own headers reaches the runtime. Calls may come from any thread, but only one at a time.
#pragma once

#include <cstdint>
#include <vector>

namespace pcsx2gs
{
struct Options
{
    void *window = nullptr;     // HWND the picture is shown in
    int outputHeight = 1080;    // lines of the resolution chosen for the display
    float upscale = 1.0f;       // internal resolution multiplier (1 = as on the PS2)
    bool widescreen = false;    // 16:9 picture instead of 4:3
    const char *cacheDir = "";  // where compiled shaders are kept between runs
    bool verbose = false;       // engine messages on the console
};

// Privileged (display) registers, as the PS2 has them.
struct DisplayRegs
{
    uint64_t pmode, smode1, smode2, srfsh, synch1, synch2, syncv;
    uint64_t dispfb1, display1, dispfb2, display2;
    uint64_t extbuf, extdata, extwrite, bgcolor, csr, imr, busdir, siglblid;
};

struct Stats
{
    double drawCalls, renderPasses, readbacks, uploads, barriers; // per frame, averaged
    float gpuMs;                                                  // GPU time of the last frame
};

bool Open(const Options &options);
void Close();
void Transfer(const uint8_t *packet, uint32_t qwc);         // GIF packets
void ResetPath();                                           // forget an unfinished packet
void ReadBack(uint8_t *dst, uint32_t qwc);                  // local -> host transfer set up by the packets
void Vsync(const DisplayRegs &regs, bool registersWritten); // shows a field
void Resize(uint32_t width, uint32_t height);
void SetPicture(float aspect, float bars, bool movie); // shown at this aspect; bars = part of the height left out at the top and bottom
// The picture as shown, RGBA8. width/height 0: internal resolution.
bool Snapshot(uint32_t width, uint32_t height, std::vector<uint32_t> &pixels, uint32_t &outWidth, uint32_t &outHeight);
// Text over the picture, drawn at the display's resolution; '\n' starts a new row. To be repeated every frame while
// it stays. This one may be called at any time.
// The marks for colours and the place are explained in gs_subtitles.h.
void SetSubtitle(const char *text, float left = -1.0f, float top = -1.0f, bool more = false);
// Movies in high resolution (gs_movie.cpp). The picture the game sends next to this one of its
// two movie buffers (0, 1) is exchanged for this shared Direct3D 11
// texture (NV12, made on the same adapter); nullptr: keeps its own. Both on the thread that sends the packets.
void SetMoviePicture(int buffer, void *shared);
void ForgetMovie(); // it has ended: lets go of the textures
uint64_t Adapter(); // the graphics card's LUID, 0 before Open; at any time
void SetSharpTextures(bool on); // textures at 4 times their resolution; at any time (the default is on)
void SetHdCollectionTextures(bool on); // those repainted for the HD Collection where there are any; before the game starts
void SetSmoothEdges(bool on); // drawn larger than the display and averaged; before Open (the default is on)
bool SmoothEdges();
void SetSharpen(bool on); // sharpens the finished picture, except movies; at any time (the default is off)
void SetFog(int percent); // how much of the game's fog stays; at any time (the default is 100)
void DumpDraws(const char *dir); // for tests: until called with nullptr every draw writes its registers and result there
Stats GetStats();
// Everything the GS holds: registers and the 4 MB of video memory, with what the GPU drew.
bool SaveState(std::vector<uint8_t> &out);
bool LoadState(const std::vector<uint8_t> &in);
} // namespace pcsx2gs
