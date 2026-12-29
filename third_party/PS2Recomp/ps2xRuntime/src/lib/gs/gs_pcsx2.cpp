#include "gs_pcsx2.h"

#include "runtime/ps2_memory.h"

#if PS2X_HAS_PCSX2_GS

#include "pcsx2_gs.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern bool (*g_ps2xGifQueueCall)(void (*fn)(const uint8_t *payload), const void *payload, uint32_t size);

namespace
{
    using Clock = std::chrono::steady_clock;

    std::mutex g_mutex; // the engine takes one call at a time
    std::atomic<bool> g_enabled{false};
    GSRegisters *g_regs = nullptr;
    HWND g_parent = nullptr, g_window = nullptr;
    int g_outputWidth = 0, g_outputHeight = 0;

    // Set by the window loop, used at the next vblank.
    std::atomic<uint32_t> g_width{0}, g_height{0};
    std::atomic<float> g_aspect{4.0f / 3.0f};
    std::atomic<float> g_bars{0.0f};
    std::atomic<float> g_otherAspect{4.0f / 3.0f};
    std::atomic<bool> g_movie{false};

    double g_transferMs = 0.0, g_vsyncMs = 0.0; // time in the engine since the last report

    double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

    uint64_t load64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    // Registers the PS2's EE sees change: the engine leaves them to its caller.
    void applySignals(uint8_t reg, uint64_t value)
    {
        const uint64_t id = value & 0xFFFFFFFFu, mask = value >> 32;
        switch (reg)
        {
        case 0x60: // SIGNAL
            g_regs->siglblid = (g_regs->siglblid & ~mask) | (id & mask);
            g_regs->csr.fetch_or(0x1);
            break;
        case 0x61: // FINISH
            g_regs->csr.fetch_or(0x2);
            break;
        case 0x62: // LABEL
            g_regs->siglblid = (g_regs->siglblid & ~(mask << 32)) | ((id & mask) << 32);
            break;
        case 0x59: g_regs->dispfb1 = value; break;
        case 0x5a: g_regs->display1 = value; break;
        case 0x5b: g_regs->dispfb2 = value; break;
        case 0x5c: g_regs->display2 = value; break;
        case 0x5f: g_regs->bgcolor = value; break;
        default: break;
        }
    }

    // Walks the packet's tags for A+D writes. Returns the offset of the tag whose payload the data ends in,
    // or size when every tag is complete.
    uint32_t scanPacket(const uint8_t *data, uint32_t size)
    {
        uint32_t at = 0;
        while (at + 16u <= size)
        {
            const uint64_t lo = load64(data + at), hi = load64(data + at + 8u);
            at += 16u;
            const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>(lo >> 58) & 3u;
            const uint32_t nreg = ((static_cast<uint32_t>(lo >> 60) - 1u) & 15u) + 1u;
            const uint64_t bytes = format == 0u ? 16ull * nloop * nreg
                                   : format == 1u ? ((8ull * nloop * nreg + 15u) & ~15ull)
                                                  : 16ull * nloop;
            if (format == 0u)
                for (uint32_t r = 0; r < nreg; ++r)
                {
                    if (((hi >> (4u * r)) & 15u) != 0xEu)
                        continue;
                    for (uint64_t p = at + 16ull * r, end = std::min<uint64_t>(at + bytes, size); p + 16u <= end; p += 16ull * nreg)
                        if (const uint8_t reg = data[p + 8u]; reg >= 0x59u && reg <= 0x62u)
                            applySignals(reg, load64(data + p));
                }
            if (bytes > size - at)
                return at - 16u;
            at += static_cast<uint32_t>(bytes);
        }
        return size;
    }

    void transfer(const uint8_t *data, uint32_t size)
    {
        const auto t0 = Clock::now();
        if ((reinterpret_cast<uintptr_t>(data) & 15u) != 0u)
        {
            static std::vector<__m128i> aligned;
            aligned.resize((size + 15u) / 16u);
            std::memcpy(aligned.data(), data, size);
            data = reinterpret_cast<const uint8_t *>(aligned.data());
        }
        pcsx2gs::Transfer(data, size / 16u);
        g_transferMs += msSince(t0);
    }

    void writePpm(const std::string &path, const std::vector<uint32_t> &pixels, uint32_t w, uint32_t h)
    {
        FILE *f = std::fopen(path.c_str(), "wb");
        if (!f)
            return;
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3u);
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i)
            std::memcpy(&rgb[i * 3u], &pixels[i], 3u);
        std::fwrite(rgb.data(), 1, rgb.size(), f);
        std::fclose(f);
    }

    // PS2X_DUMP_FRAMES (see ps2_runtime.cpp): the picture as shown, at a small and at the output size.
    void dumpFrame(uint64_t tick)
    {
        static std::vector<long long> due = []()
        {
            std::vector<long long> v;
            if (const char *s = std::getenv("PS2X_DUMP_FRAMES"))
                for (char *end = nullptr; *s; s = *end == ',' ? end + 1 : end)
                {
                    v.push_back(std::strtoll(s, &end, 10));
                    if (end == s)
                    {
                        v.pop_back();
                        break;
                    }
                }
            return v;
        }();
        if (due.empty())
            return;
        static const bool byTick = std::getenv("PS2X_DUMP_TICKS") != nullptr;
        static const auto start = Clock::now();
        static const int burst = []() { const char *b = std::getenv("PS2X_DUMP_BURST"); return b ? std::max(1, std::atoi(b)) : 1; }();
        static int index = 0;
        const long long now = byTick ? static_cast<long long>(tick) : static_cast<long long>(msSince(start) / 1000.0);
        if (now < due.front())
            return;
        const char *dir = std::getenv("PS2X_DUMP_DIR");
        const std::string base = std::string(dir ? dir : ".") + "/frame_" + std::to_string(due.front()) +
                                 (burst > 1 ? "_" + std::to_string(index) : std::string());
        if (++index >= burst)
        {
            index = 0;
            due.erase(due.begin());
        }
        std::vector<uint32_t> pixels;
        uint32_t w = 0, h = 0;
        const uint32_t smallHeight = 360u;
        if (pcsx2gs::Snapshot(smallHeight * g_outputWidth / g_outputHeight, smallHeight, pixels, w, h))
            writePpm(base + ".ppm", pixels, w, h);
        if (pcsx2gs::Snapshot(g_outputWidth, g_outputHeight, pixels, w, h))
            writePpm(base + "_hd.ppm", pixels, w, h);
    }

    void report()
    {
        static const bool on = std::getenv("PS2X_PERF_LOG") != nullptr;
        static auto last = Clock::now();
        static uint32_t fields = 0;
        static double gpu = 0.0, worst = 0.0;
        if (!on)
            return;
        const pcsx2gs::Stats s = pcsx2gs::GetStats();
        ++fields;
        gpu += s.gpuMs;
        worst = std::max<double>(worst, s.gpuMs);
        if (msSince(last) < 5000.0)
            return;
        std::fprintf(stderr, "[perf] gs: gpu %.2f ms/field (max %.2f), cpu transfer %.2f + show %.2f ms/field, draws %.0f passes %.0f readbacks %.0f uploads %.0f barriers %.0f\n",
                     gpu / fields, worst, g_transferMs / fields, g_vsyncMs / fields, s.drawCalls, s.renderPasses, s.readbacks, s.uploads, s.barriers);
        last = Clock::now();
        fields = 0;
        gpu = worst = g_transferMs = g_vsyncMs = 0.0;
    }

    struct Field
    {
        uint64_t tick, csr;
    };

    void showField(const uint8_t *payload)
    {
        Field f;
        std::memcpy(&f, payload, sizeof(f));
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_enabled)
            return;
        // PS2X_GS_DRAWS=folder@tick: every draw of that field writes its registers and result to the folder.
        static const std::string drawsAt = std::getenv("PS2X_GS_DRAWS") ? std::getenv("PS2X_GS_DRAWS") : "";
        if (!drawsAt.empty())
        {
            const size_t at = drawsAt.rfind('@');
            pcsx2gs::DumpDraws(at != std::string::npos && std::stoull(drawsAt.substr(at + 1)) == f.tick ? drawsAt.substr(0, at).c_str() : nullptr);
        }
        const auto t0 = Clock::now();
        pcsx2gs::DisplayRegs r{};
        r.pmode = g_regs->pmode;
        // Between a movie and the next scene the game turns the picture off, but leaves the narrow layer of its
        // subtitles on for some fields, with a piece of the new scene in it. A television hid most of that. The
        // engine would also take the layer's 64 lines for the height of the screen, and keep buffers cut to it.
        if ((r.pmode & 3u) == 1u && ((g_regs->display1 >> 44) & 0x7FFu) < 127u)
            r.pmode &= ~1ull;
        // The BIOS call that sets the video mode writes these two; the runtime implements the call without
        // them. NTSC interlaced as the BIOS programs it.
        r.smode1 = g_regs->smode1 ? g_regs->smode1 : ((2ull << 13) | (32ull << 3));
        r.syncv = g_regs->syncv ? g_regs->syncv : 0x00C7800601A01801ull;
        r.smode2 = g_regs->smode2;
        r.srfsh = g_regs->srfsh;
        r.synch1 = g_regs->synch1;
        r.synch2 = g_regs->synch2;
        r.dispfb1 = g_regs->dispfb1;
        r.display1 = g_regs->display1;
        r.dispfb2 = g_regs->dispfb2;
        r.display2 = g_regs->display2;
        r.extbuf = g_regs->extbuf;
        r.extdata = g_regs->extdata;
        r.extwrite = g_regs->extwrite;
        r.bgcolor = g_regs->bgcolor;
        r.csr = f.csr;
        r.imr = g_regs->imr;
        r.busdir = g_regs->busdir;
        r.siglblid = g_regs->siglblid;
        // PS2X_DISPLAY_DEBUG=1: the display registers whenever they change.
        static const bool debug = std::getenv("PS2X_DISPLAY_DEBUG") != nullptr;
        if (debug)
        {
            static uint64_t before[6] = {};
            const uint64_t now[6] = {r.pmode, r.smode2, r.dispfb1, r.display1, r.dispfb2, r.display2};
            if (std::memcmp(before, now, sizeof(now)) != 0)
                std::fprintf(stderr, "[display] tick=%llu field=%d pmode=%llx smode2=%llx fb1=%llx d1=%llx fb2=%llx d2=%llx\n",
                             (unsigned long long)f.tick, (int)((f.csr >> 13) & 1u), (unsigned long long)now[0], (unsigned long long)now[1],
                             (unsigned long long)now[2], (unsigned long long)now[3], (unsigned long long)now[4], (unsigned long long)now[5]);
            std::memcpy(before, now, sizeof(now));
        }
        if (const uint32_t w = g_width, h = g_height; w != 0u && h != 0u)
            pcsx2gs::Resize(w, h);
        // The program notices the end of a movie a little late; the display mode changes with the picture.
        const bool afterMovie = g_movie && (r.smode2 & 2u);
        pcsx2gs::SetPicture(afterMovie ? g_otherAspect : g_aspect, afterMovie ? 0.0f : g_bars.load(), g_movie && !afterMovie);
        pcsx2gs::Vsync(r, true);
        g_vsyncMs += msSince(t0);
        report();
        dumpFrame(f.tick);
    }

    LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l)
    {
        if (message == WM_NCHITTEST)
            return HTTRANSPARENT; // the mouse belongs to the program's window
        if (message == WM_ERASEBKGND)
            return 1;
        return DefWindowProcW(window, message, w, l);
    }
}

bool gspcsx2::Enabled() { return g_enabled.load(std::memory_order_relaxed); }

bool gspcsx2::Wanted()
{
    const char *which = std::getenv("PS2X_GS_BACKEND");
    return !(which && (std::strcmp(which, "gl") == 0 || std::strcmp(which, "cpu") == 0));
}

bool gspcsx2::Open(void *window, int outputWidth, int outputHeight, bool widescreen, GSRegisters *regs)
{
    if (!Wanted())
        return false;

    g_parent = static_cast<HWND>(window);
    g_regs = regs;
    g_outputWidth = std::max(320, outputWidth);
    g_outputHeight = std::max(240, outputHeight);
    WNDCLASSW wc{};
    wc.lpfnWndProc = &windowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.lpszClassName = L"Ps2xPicture";
    RegisterClassW(&wc);
    SetWindowLongPtrW(g_parent, GWL_STYLE, GetWindowLongPtrW(g_parent, GWL_STYLE) | WS_CLIPCHILDREN);
    RECT rc{};
    GetClientRect(g_parent, &rc);
    g_window = CreateWindowExW(WS_EX_NOPARENTNOTIFY, wc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, 0, 0, rc.right, rc.bottom,
                               g_parent, nullptr, wc.hInstance, nullptr);
    if (!g_window)
        return false;

    // Compiled shaders are kept next to the program, so later runs do not stop to compile them.
    char exe[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const std::string path(exe);
    const std::string cache = path.substr(0, path.find_last_of("\\/") + 1u) + "shader_cache";

    pcsx2gs::Options o;
    o.window = g_window;
    // The smallest whole multiple of the PS2's 512 x 448 dots that fills the output both ways: 3840 x 2160 -> 8x.
    o.outputHeight = g_outputHeight;
    const int pictureWidth = widescreen ? g_outputWidth : std::min(g_outputWidth, g_outputHeight * 4 / 3);
    o.upscale = static_cast<float>(std::max({1, (g_outputHeight + 447) / 448, (pictureWidth + 511) / 512}));
    // A field has only half of the lines (224), so 8x is still less than one line of the picture for each of the
    // display's. Half as large again, averaged, gives smooth edges: 3840 x 2160 -> 12x.
    // Not at the PS2's own resolution, chosen for the picture of 2001.
    if (g_outputHeight <= 448)
        pcsx2gs::SetSmoothEdges(false);
    if (pcsx2gs::SmoothEdges())
        o.upscale = std::ceil(o.upscale * 1.5f);
    if (const char *v = std::getenv("PS2X_GPU_SCALE"))
        o.upscale = std::max(1.0f, static_cast<float>(std::atof(v)));
    o.widescreen = widescreen;
    o.cacheDir = cache.c_str();
    o.verbose = std::getenv("PS2X_GS_LOG") != nullptr;
    if (!pcsx2gs::Open(o))
    {
        DestroyWindow(g_window);
        g_window = nullptr;
        std::fprintf(stderr, "[gs] the Direct3D 11 renderer could not start\n");
        return false;
    }
    std::fprintf(stderr, "[gs] PCSX2 graphics engine, Direct3D 11, output %dx%d, internal scale %.0fx\n", g_outputWidth, g_outputHeight, o.upscale);
    g_enabled = true;
    return true;
}

void gspcsx2::Close()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_enabled.exchange(false))
        return;
    pcsx2gs::Close();
    DestroyWindow(g_window);
    g_window = nullptr;
}

void gspcsx2::Window(float aspect, float bars, bool visible, bool movie, float otherAspect)
{
    if (!g_window)
        return;
    RECT rc{}, own{};
    GetClientRect(g_parent, &rc);
    GetClientRect(g_window, &own);
    if (rc.right > 0 && rc.bottom > 0 && (rc.right != own.right || rc.bottom != own.bottom))
        SetWindowPos(g_window, HWND_TOP, 0, 0, rc.right, rc.bottom, SWP_NOACTIVATE);
    if (rc.right > 0 && rc.bottom > 0)
    {
        g_width = static_cast<uint32_t>(rc.right);
        g_height = static_cast<uint32_t>(rc.bottom);
    }
    g_aspect = aspect;
    g_bars = bars;
    g_otherAspect = otherAspect;
    g_movie = movie;
    if (visible != (IsWindowVisible(g_window) != FALSE) && IsWindowVisible(g_parent))
        ShowWindow(g_window, visible ? SW_SHOWNA : SW_HIDE);
}

void gspcsx2::Packet(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_enabled)
        return;
    const uint32_t open = scanPacket(data, sizeBytes);
    if (open >= sizeBytes)
        return transfer(data, sizeBytes);
    // The engine would take the next packet for the rest of the open tag. Image data that a VIF1 DIRECT
    // splits (the animated sea) follows in packets with tags of their own: this tag gets the length it has here.
    if (open != 0u)
        transfer(data, open);
    const uint32_t left = (sizeBytes - open) / 16u - 1u;
    uint64_t tag[2] = {load64(data + open), load64(data + open + 8u)};
    if (((tag[0] >> 58) & 3u) >= 2u)
    {
        tag[0] = (tag[0] & ~0x7FFFull) | left;
        transfer(reinterpret_cast<const uint8_t *>(tag), sizeof(tag));
        if (left != 0u)
            transfer(data + open + 16u, left * 16u);
        return;
    }
    static int logged = 0;
    if (logged++ < 5)
        std::fprintf(stderr, "[gs] GIF packet of %u bytes ends inside a tag\n", sizeBytes);
    transfer(data + open, sizeBytes - open);
    pcsx2gs::ResetPath();
}

void gspcsx2::Register(uint8_t reg, uint64_t value)
{
    alignas(16) const uint64_t packet[4] = {1ull | (1ull << 15) | (1ull << 60), 0xEull, value, reg};
    Packet(reinterpret_cast<const uint8_t *>(packet), sizeof(packet));
}

void gspcsx2::Upload(uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg, uint64_t trxdir, const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return;
    alignas(16) const uint64_t setup[10] = {4ull | (1ull << 60), 0xEull, bitbltbuf, 0x50ull, trxpos, 0x51ull, trxreg, 0x52ull, trxdir, 0x53ull};
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_enabled)
        return;
    transfer(reinterpret_cast<const uint8_t *>(setup), sizeof(setup));
    for (uint32_t left = sizeBytes / 16u; left != 0u;)
    {
        const uint32_t n = std::min(left, 0x7FFFu);
        alignas(16) const uint64_t tag[2] = {static_cast<uint64_t>(n) | (2ull << 58), 0ull};
        transfer(reinterpret_cast<const uint8_t *>(tag), sizeof(tag));
        transfer(data, n * 16u);
        data += n * 16u;
        left -= n;
    }
}

uint32_t gspcsx2::Read(uint8_t *dst, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_enabled || !dst || sizeBytes == 0u)
        return 0u;
    std::vector<__m128i> data((sizeBytes + 15u) / 16u);
    pcsx2gs::ReadBack(reinterpret_cast<uint8_t *>(data.data()), static_cast<uint32_t>(data.size()));
    std::memcpy(dst, data.data(), sizeBytes);
    return sizeBytes;
}

void gspcsx2::Vblank(uint64_t tick)
{
    if (!Enabled())
        return;
    alignas(16) const Field f{tick, g_regs->csr.load()};
    if (!g_ps2xGifQueueCall || !g_ps2xGifQueueCall(&showField, &f, sizeof(f)))
        showField(reinterpret_cast<const uint8_t *>(&f)); // nothing has been queued yet
}

bool gspcsx2::SaveState(std::vector<uint8_t> &out)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_enabled && pcsx2gs::SaveState(out);
}

bool gspcsx2::LoadState(const std::vector<uint8_t> &in)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_enabled && pcsx2gs::LoadState(in);
}

void gspcsx2::Subtitle(const char *text, float left, float top, bool more) { pcsx2gs::SetSubtitle(text, left, top, more); }

#else

void gspcsx2::Subtitle(const char *, float, float, bool) {}
bool gspcsx2::SaveState(std::vector<uint8_t> &) { return false; }
bool gspcsx2::LoadState(const std::vector<uint8_t> &) { return false; }
bool gspcsx2::Enabled() { return false; }
bool gspcsx2::Wanted() { return false; }
bool gspcsx2::Open(void *, int, int, bool, GSRegisters *) { return false; }
void gspcsx2::Close() {}
void gspcsx2::Window(float, float, bool, bool, float) {}
void gspcsx2::Packet(const uint8_t *, uint32_t) {}
void gspcsx2::Register(uint8_t, uint64_t) {}
void gspcsx2::Upload(uint64_t, uint64_t, uint64_t, uint64_t, const uint8_t *, uint32_t) {}
uint32_t gspcsx2::Read(uint8_t *, uint32_t) { return 0u; }
void gspcsx2::Vblank(uint64_t) {}

#endif
