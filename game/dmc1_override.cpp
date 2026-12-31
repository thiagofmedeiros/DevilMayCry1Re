#include <atomic>
extern std::atomic<uint64_t> g_ps2xGsFlips; // runtime: finished game frames (PS2X_THREAD_CPU)
#include <chrono>
// Devil May Cry (USA) SLUS-20216 v1.10 - runtime game override for PS2Recomp.
// Reads launcher settings (dmc1_settings.ini) and installs:
//   * Infinite health  - wraps Life_down_set (0x001B6F10), restoring player life (+0x10A6)
//   * 16:9 widescreen  - dmc1_widescreen.cpp
//   * Upscaled movies  - redirects DATA/MOVIE/*.PSS to those in mods/movies when present
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "Launcher.h"
#include "Stubs/Pad.h"

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <map>
#include <vector>
#include <string>

namespace ps2x::iop { std::string lastCdReadFile(); uint32_t lastCdReadLsn(); }
namespace fs = std::filesystem;

namespace pcsx2gs
{
    void SetSharpTextures(bool on);
    void SetHdCollectionTextures(bool on);
    void SetSmoothEdges(bool on);
    void SetSharpen(bool on);
    void SetFog(int percent);
}

namespace dmc1
{
    void beginMovie(const std::string &name); // dmc1_movies.cpp
    void endMovie();
    void subtitleMovie(PS2Runtime *rt, const std::string &name); // dmc1_subtitles.cpp
    constexpr uint32_t kLifeDownSet = 0x001B6F10;
    constexpr uint32_t kLifeOffset = 0x10A6;

    struct Settings
    {
        bool infiniteHealth = false;
        bool smoothEdges = true;
        int fog = 0; // 0 as on the PS2, 1 half of it, 2 none
        bool sharpTextures = true;
        bool hdTextures = false; // those repainted for the HD Collection
        int orbMultiplier = 1; // experience: red orbs earned count this many times
        bool widescreen = false;
        bool upscaledMovies = false;
        std::wstring disc;
        bool fullscreen = false;
        bool gpuSharpen = false;
        int display = 0;
        int width = 3840, height = 2160; // default 4K
    } g;

    static PS2Runtime::RecompiledFunction origLifeDown = nullptr;

    static std::map<std::string, std::string> readIni(const char *path)
    {
        std::map<std::string, std::string> kv;
        std::ifstream f(path);
        std::string line;
        while (std::getline(f, line))
        {
            auto eq = line.find('=');
            if (eq == std::string::npos || line[0] == '#' || line[0] == '[')
                continue;
            auto trim = [](std::string s) {
                s.erase(0, s.find_first_not_of(" \t\r"));
                s.erase(s.find_last_not_of(" \t\r") + 1);
                return s;
            };
            kv[trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
        }
        return kv;
    }

    static void loadSettings()
    {
        auto kv = readIni(std::filesystem::path(app::settingsPath()).string().c_str());
        auto b = [&](const char *k) { return kv.count(k) && kv[k] == "1"; };
        g.infiniteHealth = b("infinite_health");
        g.smoothEdges = !kv.count("smooth_edges") || b("smooth_edges");
        g.fog = kv.count("fog") ? std::atoi(kv["fog"].c_str()) : b("clear_characters") ? 1 : 0;
        g.sharpTextures = !kv.count("sharp_textures") || b("sharp_textures");
        g.hdTextures = b("hd_textures");
        g.widescreen = kv["aspect"] == "16:9" && !std::getenv("DMC1_FORCE_43");
        g.upscaledMovies = b("upscaled_movies");
        g.fullscreen = b("fullscreen");
        g.gpuSharpen = kv.count("gpu_sharpen") && kv["gpu_sharpen"] == "1";
        if (kv.count("orb_multiplier")) g.orbMultiplier = std::atoi(kv["orb_multiplier"].c_str());
        if (kv.count("display")) g.display = std::stoi(kv["display"]);
        if (kv.count("width")) g.width = std::stoi(kv["width"]);
        if (kv.count("height")) g.height = std::stoi(kv["height"]);
        if (kv.count("disc")) g.disc = std::filesystem::path(kv["disc"]).wstring();
    }

    // Name of the disc file holding sector lsn (from the disc image's ISO9660
    // directory), for identifying the movie the IOP streams.
    static std::string discFileForLsn(uint32_t lsn)
    {
        static std::vector<app::IsoFile> files = app::listIsoFiles(g.disc);
        for (const auto &f : files)
            if (lsn >= f.lba && lsn < f.lba + (f.size + 2047u) / 2048u)
                return f.path;
        return {};
    }

    // a0 = player work pointer. Keep life unchanged across the damage routine.
    // DMC1_SKIP_SCENES=1 (tests): Sce_skip_check (0x2018E0) skips an event scene when the scene is
    // marked skippable (byte 0x890BE2 == 1) and the skip button bit (0x200000 of the pad trigger
    // word 0x75243C) is set. First viewings are not skippable; this marks every scene skippable
    // and presses skip, so tests reach gameplay through the game's own skip path.
    constexpr uint32_t kSceSkipCheck = 0x002018E0;
    static PS2Runtime::RecompiledFunction origSceSkipCheck = nullptr;
    static void sceSkipCheckHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        // DMC1_SKIP_SCENES=N with N > 1: scenes that begin after guest tick N play normally.
        static const uint64_t lastTick = [] { const char *v = std::getenv("DMC1_SKIP_SCENES"); const long long n = v ? std::atoll(v) : 0;
                                              return n > 1 ? static_cast<uint64_t>(n) : n == 1 ? UINT64_MAX : 0; }();
        if (rdram[0x890BE3] == 0u && ps2_syscalls::GetCurrentVSyncTick(rt) < lastTick)
        {
            rdram[0x890BE2] = 1u;
            uint32_t pad;
            std::memcpy(&pad, rdram + 0x75243C, 4);
            pad |= 0x200000u;
            std::memcpy(rdram + 0x75243C, &pad, 4);
        }
        origSceSkipCheck(rdram, ctx, rt);
    }

    // PS2X_THREAD_CPU: MainGsSwapDBuffDc (0x15C010) runs once per finished game frame; the count
    // shows whether the game draws every vsync (1.0) or falls to every other one (0.5).
    constexpr uint32_t kMainGsSwapDBuffDc = 0x0015C010;
    static PS2Runtime::RecompiledFunction origSwapDBuff = nullptr;
    static void swapDBuffHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        g_ps2xGsFlips.fetch_add(1, std::memory_order_relaxed);
        origSwapDBuff(rdram, ctx, rt);
    }

    constexpr uint8_t kPlayerType = 0x80; // characters: kind at +0x12, enemies have their number
    static void lifeDownSetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        // Everything that can be hurt loses life here, enemies too: only the player keeps it.
        const uint32_t who = getRegU32(ctx, 4) & 0x1FFFFFF;
        if (rdram[who + 0x12u] != kPlayerType)
        {
            origLifeDown(rdram, ctx, rt);
            return;
        }
        const uint32_t addr = (who + kLifeOffset) & 0x1FFFFFF;
        int16_t life;
        std::memcpy(&life, rdram + addr, 2);
        origLifeDown(rdram, ctx, rt);
        std::memcpy(rdram + addr, &life, 2);
    }

    // The escape by plane (Em16_R0_move): a hit takes the life of Dante here, not in Life_down_set.
    constexpr uint32_t kPlaneMove = 0x004D0570, kPlayerCharacter = 0x005B71B0;
    static PS2Runtime::RecompiledFunction origPlaneMove = nullptr;
    static void planeMoveHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        uint8_t *const at = rdram + kPlayerCharacter + kLifeOffset;
        int16_t before, after;
        std::memcpy(&before, at, 2);
        origPlaneMove(rdram, ctx, rt);
        std::memcpy(&after, at, 2);
        if (after < before)
            std::memcpy(at, &before, 2);
    }

    // Movie skip. Movie_ctrl (0x1CDED0) plays a whole movie, yielding through
    // Task_sleep each frame. Its play loop leaves through the normal cleanup
    // path (stop stream, CdMovieExit, mark ended) as soon as bit 0x10 of the
    // movie flags word (0x88F67C) is set -- the game's own abort. Start sets
    // it, so every movie is skippable, including the Sparda prologue.
    // DMC1_SKIP_MOVIES=1 (tests) skips every movie automatically.
    constexpr uint32_t kMovieCtrl = 0x001CDED0;
    constexpr uint32_t kMovieFlags = 0x0088F67C;
    static PS2Runtime::RecompiledFunction origMovieCtrl = nullptr;
    static bool g_inMovie = false;
    static uint32_t g_movieFrames = 0;
    static bool g_movieSkipping = false;
    static uint16_t g_movieId = 0;
    static uint32_t g_transDst = 0;
    static void movieCtrlHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        uint16_t id; uint32_t fl;
        std::memcpy(&id, rdram + 0x0088F3ECu, 2);
        std::memcpy(&fl, rdram + kMovieFlags, 4);
        g_movieId = id;
        std::printf("[dmc1] movie start id=%u flags=0x%x\n", id, fl);
        std::fflush(stdout);
        g_inMovie = true;
        // A movie can start with the abort bit still set from a skip press that
        // landed during the previous movie's cleanup. Aborted before its first
        // transfer, the stream can never finish and the end check waits forever
        // (black screen). Clear the stale bit; the movie stays skippable.
        if (fl & 0x10u)
        {
            fl &= ~0x10u;
            std::memcpy(rdram + kMovieFlags, &fl, 4);
        }
        g_movieSkipping = false;
        g_movieFrames = 0;
        g_transDst = 0;
        origMovieCtrl(rdram, ctx, rt);
        endMovie();
        subtitleMovie(rt, {});
        g_inMovie = false;
        g_movieSkipping = false;
    }

    // After the abort the game waits in CdMovieEndCheck (IOP cmd 13) until the
    // IOP movie module has finished. A natural end gets there because the play
    // loop consumed every chunk; on a skip the module's own exit (cmd 12) stops
    // its reading at once. (Reading the rest of the file took seconds of black.)
    constexpr uint32_t kCdMovieTrans = 0x001CEA50;
    constexpr uint32_t kCdMovieEndCheck = 0x001CEBB0;
    constexpr uint32_t kCdMovieExit = 0x001CEB80;
    static PS2Runtime::RecompiledFunction origCdMovieTrans = nullptr, origCdMovieEndCheck = nullptr;
    static void cdMovieTransHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const bool first = g_transDst == 0;
        g_transDst = getRegU32(ctx, 4);
        origCdMovieTrans(rdram, ctx, rt);
        if (first && g_inMovie)
        {
            // The IOP has now read from the movie file: name it for HD replacement.
            std::string path = discFileForLsn(ps2x::iop::lastCdReadLsn());
            if (path.empty())
                path = ps2x::iop::lastCdReadFile();
            std::string name = fs::path(path).filename().replace_extension().string();
            if (auto semi = name.find(';'); semi != std::string::npos)
                name.resize(semi);
            beginMovie(name);
            subtitleMovie(rt, name);
        }
    }
    static void cdMovieEndCheckHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origCdMovieEndCheck(rdram, ctx, rt);
        const auto exit = rt->lookupFunction(kCdMovieExit);
        if (!g_movieSkipping || getRegU32(ctx, 2) == 0 || !exit)
            return;
        R5900Context saved = *ctx;
        exit(rdram, ctx, rt);
        *ctx = saved;
        origCdMovieEndCheck(rdram, ctx, rt);
    }

    // Per-frame hook on Task_sleep (every game task yields through it).
    //  * DMC1_FPS=1 prints the game's own frame rate (Game_main yields once per
    //    frame via Task_sleep(1) from 0x13415C, return address 0x134164).
    //  * Movie skip polling (see above).
    constexpr uint32_t kTaskSleep = 0x0019F430;
    static PS2Runtime::RecompiledFunction origTaskSleep = nullptr;
    void noteWait(PS2Runtime *rt, uint32_t from); // dmc1_widescreen.cpp
    static void taskSleepHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        noteWait(rt, getRegU32(ctx, 31));
        static const bool fps = std::getenv("DMC1_FPS") != nullptr;
        if (fps && getRegU32(ctx, 31) == 0x00134164u)
        {
            static uint32_t frames = 0;
            static auto start = std::chrono::steady_clock::now();
            ++frames;
            const auto now = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(now - start).count();
            if (ms >= 2000.0)
            {
                std::printf("[dmc1:fps] game=%.1f\n", frames * 1000.0 / ms);
                std::fflush(stdout);
                frames = 0;
                start = now;
            }
        }
        // DMC1_MENU_TRACE=1: the state of the mission/save menu whenever it changes.
        static const bool menuTrace = std::getenv("DMC1_MENU_TRACE") != nullptr;
        if (menuTrace)
        {
            static const uint32_t where[] = {0x8B2B9C, 0xA02050, 0xA02068, 0x8B26D0, 0x8B26D4, 0x8B26D8, 0x8B26DC, 0x8B26E0, 0x8B26E4,
                                             0x8B26E8, 0x8B2AF8, 0x8B2CE0, 0x8B2C30, 0x753E60, 0x753E64, 0x753E58, 0x752364, 0x9F4C00, 0x5BEE84};
            static uint32_t old[std::size(where)] = {};
            uint32_t now[std::size(where)];
            for (size_t i = 0; i < std::size(where); ++i)
                std::memcpy(&now[i], rdram + where[i], 4);
            if (std::memcmp(now, old, sizeof(now)) != 0)
            {
                std::printf("[dmc1:menu]");
                for (size_t i = 0; i < std::size(where); ++i)
                    if (now[i] != old[i])
                        std::printf(" %x:%x>%x", where[i], old[i], now[i]);
                std::printf(" (ra=0x%x)\n", getRegU32(ctx, 31));
                std::fflush(stdout);
                std::memcpy(old, now, sizeof(now));
            }
        }
        if (g_inMovie)
        {
            static bool startWasDown = true;
            const auto pad = ps2_stubs::getPadDebugSnapshot();
            const bool startDown = (pad.ports[0][0].lastButtons & 0x0008u) == 0u; // active-low
            const bool pressed = startDown && !startWasDown;
            startWasDown = startDown;
            ++g_movieFrames;
            static const bool autoSkip = std::getenv("DMC1_SKIP_MOVIES") != nullptr;
            uint32_t flags;
            std::memcpy(&flags, rdram + kMovieFlags, 4);
            if (((pressed && g_movieFrames > 10) || (autoSkip && g_movieId != 4 && g_movieFrames > 30)) && !(flags & 0x10u))
            {
                flags |= 0x10u;
                std::memcpy(rdram + kMovieFlags, &flags, 4);
                g_movieSkipping = true;
                std::printf("[dmc1] movie skipped\n");
                std::fflush(stdout);
            }
        }
        origTaskSleep(rdram, ctx, rt);
    }

    // DMC1_TRACE=1: log texture-pack mapping calls (boot debugging)
    static PS2Runtime::RecompiledFunction origMapping = nullptr;
    static void mappingTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), ra = getRegU32(ctx, 31);
        uint32_t count = 0;
        std::memcpy(&count, rdram + (a1 & 0x1FFFFFF), 4);
        std::printf("[dmc1:trace] MappingT32 ra=0x%x a0=0x%x a1=0x%x count=%u\n", ra, a0, a1, count);
        std::fflush(stdout);
        origMapping(rdram, ctx, rt);
    }

    static uint32_t nowMs()
    {
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    static PS2Runtime::RecompiledFunction origCallCd = nullptr;
    static void callCdTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t cmd = getRegU32(ctx, 4), arg = getRegU32(ctx, 5), mode = getRegU32(ctx, 6);
        const uint32_t ra = getRegU32(ctx, 31);
        uint32_t req[4] = {};
        if (arg)
            std::memcpy(req, rdram + ((arg + 0x20) & 0x1FFFFFF), sizeof req);
        origCallCd(rdram, ctx, rt);
        const uint32_t v0 = getRegU32(ctx, 2);
        int32_t status = 0;
        if (v0)
            std::memcpy(&status, rdram + (v0 & 0x1FFFFFF), 4);
        std::printf("%u [dmc1:trace] CallCdModule cmd=%u arg=0x%x mode=0x%x ra=0x%x req=[%x %x %x %x] -> v0=0x%x status=%d\n",
                    nowMs(), cmd, arg, mode, ra, req[0], req[1], req[2], req[3], v0, status);
        std::fflush(stdout);
    }

    static PS2Runtime::RecompiledFunction origReadCheck = nullptr;
    static void readCheckTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        static uint32_t calls = 0, lastV0 = ~0u;
        origReadCheck(rdram, ctx, rt);
        const uint32_t v0 = getRegU32(ctx, 2);
        int32_t status = 0;
        std::memcpy(&status, rdram + 0x88F688, 4);
        if (v0 != lastV0 || (++calls % 600) == 0)
        {
            std::printf("%u [dmc1:trace] CdReadCheck -> v0=%d Cd_status=%d ra=0x%x calls=%u\n", nowMs(), (int)v0, status,
                        getRegU32(ctx, 31), calls);
            std::fflush(stdout);
            lastV0 = v0;
        }
    }

    // Generic return-value tracer: logs each traced function's v0 whenever it changes.
    struct TracedFn
    {
        uint32_t addr;
        const char *name;
        PS2Runtime::RecompiledFunction orig;
        uint32_t lastV0;
        uint32_t calls;
    };
    static TracedFn g_traced[] = {
        {0x0024DCF0, "Md_make_tags", nullptr, 0xDEADBEEFu, 0},
        {0x0024DD50, "Md_make_tags_db", nullptr, 0xDEADBEEFu, 0},
        {0x0024F960, "Md_draw_entry_db", nullptr, 0xDEADBEEFu, 0},
        {0x0024FB70, "Md_draw_entry", nullptr, 0xDEADBEEFu, 0},
        {0x0024F620, "Md_parts_lnk_pl", nullptr, 0xDEADBEEFu, 0},
        {0x0024F680, "Md_parts_lnk_db_pl", nullptr, 0xDEADBEEFu, 0},
        {0x0024F410, "Md_parts_lnk", nullptr, 0xDEADBEEFu, 0},
        {0x0024F470, "Md_parts_lnk_db", nullptr, 0xDEADBEEFu, 0},
        {0x00138460, "Coat_md_set", nullptr, 0xDEADBEEFu, 0},
        {0x00477D80, "audioDecIsPreset", nullptr, 0xDEADBEEFu, 0},
        {0x00109FF0, "sceMpegGetPicture", nullptr, 0xDEADBEEFu, 0},
        {0x0015AAA0, "Fade_status", nullptr, 0xDEADBEEFu, 0},
        {0x003CB0B0, "SdrGetState", nullptr, 0xDEADBEEFu, 0},
        {0x001A22E0, "SndAdsPlayCk", nullptr, 0xDEADBEEFu, 0},
        {0x001A2280, "SndAdsFadeout", nullptr, 0xDEADBEEFu, 0},
        {0x003CA8C0, "SdrXagFadeout", nullptr, 0xDEADBEEFu, 0},
        {0x003CA970, "SdrXagStop", nullptr, 0xDEADBEEFu, 0},
        {0x003CA850, "SdrXagStart", nullptr, 0xDEADBEEFu, 0},
        {0x001A21F0, "SndAdsStop", nullptr, 0xDEADBEEFu, 0},
        {0x001CEBB0, "CdMovieEndCheck", nullptr, 0xDEADBEEFu, 0},
        {0x004795D0, "videoDecIsFlushed", nullptr, 0xDEADBEEFu, 0},
        {0x00477DC0, "audioDecSendToIOP", nullptr, 0xDEADBEEFu, 0},
        {0x003CAE40, "SdrSendReq", nullptr, 0xDEADBEEFu, 0},
        {0x00478260, "movieAudioStrCallback", nullptr, 0xDEADBEEFu, 0},
        {0x00478C40, "movieVideoStrCallback", nullptr, 0xDEADBEEFu, 0},
        {0x00478F60, "MpegNodataCallBack", nullptr, 0xDEADBEEFu, 0},
        {0x00478030, "sendToIOP", nullptr, 0xDEADBEEFu, 0},
        {0x0010A128, "sceMpegReset", nullptr, 0xDEADBEEFu, 0},
        {0x00109CD0, "sceMpegInit", nullptr, 0xDEADBEEFu, 0},
        {0x00109D70, "sceMpegCreate", nullptr, 0xDEADBEEFu, 0},
        {0x0010A108, "sceMpegIsEnd", nullptr, 0xDEADBEEFu, 0},
        {0x00132F40, "Scr_parts_near_trans", nullptr, 0xDEADBEEFu, 0},
        {0x00132DD0, "InterpNode", nullptr, 0xDEADBEEFu, 0},
        {0x00132EC0, "ClipCheck2", nullptr, 0xDEADBEEFu, 0},
        {0x00132EF0, "katVu0RotTransPersQ", nullptr, 0xDEADBEEFu, 0},
        {0x00132DA0, "katVu0Clip_ld", nullptr, 0xDEADBEEFu, 0},
        {0x0016D3D0, "func_16D3D0", nullptr, 0xDEADBEEFu, 0},
        {0x00132D20, "katVu0ViewVolumeClip", nullptr, 0xDEADBEEFu, 0},
    };
    template <int I>
    static void tracedHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        TracedFn &t = g_traced[I];
        const uint32_t a0 = getRegU32(ctx, 4), a1 = getRegU32(ctx, 5), a2 = getRegU32(ctx, 6), ra = getRegU32(ctx, 31);
        uint32_t nearPtr = 0, nearByte = 0xFFFF;
        if (t.addr == 0x00132F40)
        {
            std::memcpy(&nearPtr, rdram + ((a0 + 0xA0) & 0x1FFFFFF), 4);
            nearByte = rdram[nearPtr & 0x1FFFFFF];
        }
        t.orig(rdram, ctx, rt);
        const uint32_t v0 = getRegU32(ctx, 2);
        ++t.calls;
        if (t.addr == 0x00132DA0 && (t.calls % 200000) == 1)
        {
            auto pv = [&](const char *n, __m128 v) { alignas(16) float f[4]; _mm_store_ps(f, v); std::printf(" %s=(%.3g %.3g %.3g %.3g)", n, f[0], f[1], f[2], f[3]); };
            float in[4]; std::memcpy(in, rdram + (a0 & 0x1FFFFFF), 16);
            std::printf("[dmc1:clip] in=(%.3g %.3g %.3g %.3g)", in[0], in[1], in[2], in[3]);
            pv("vf1", ctx->vu0_vf[1]); pv("vf2", ctx->vu0_vf[2]); pv("vf3", ctx->vu0_vf[3]); pv("vf4", ctx->vu0_vf[4]); pv("vf12", ctx->vu0_vf[12]);
            std::printf(" clip=0x%x\n", ctx->vu0_clip_flags & 0x3F);
            std::fflush(stdout);
        }
        if (t.addr == 0x0024F960)
        {
            // Md_draw_entry_db: per-model sort key; < -9 (after >>5) skips the model.
            static std::map<uint32_t, std::pair<uint32_t, int32_t>> seen;
            uint16_t fl; int32_t key;
            std::memcpy(&fl, rdram + ((a0 + 0xC) & 0x1FFFFFF), 2);
            std::memcpy(&key, rdram + ((a0 + 0x14) & 0x1FFFFFF), 4);
            static int dumped = 0;
            if (a0 == 0x5b0ab0u && t.calls > 200 && !dumped)
            {
                dumped = 1;
                if (const char *dir = std::getenv("DMC1_RAMDUMP"))
                {
                    if (FILE *f = std::fopen(dir, "wb")) { std::fwrite(rdram, 1, 32u << 20, f); std::fclose(f); }
                    std::printf("[dmc1:ramdump] at Md_draw_entry_db a0=0x%x idx=0x%x\n", a0, *reinterpret_cast<uint32_t *>(rdram + 0x752460));
                }
            }
            auto it = seen.find(a0);
            if (it == seen.end() || (t.calls % 20000) == 0)
            {
                seen[a0] = {fl, key};
                std::printf("[dmc1:mdraw] a0=0x%x flags=0x%x key=%d (>>5=%d) ra=0x%x calls=%u\n", a0, fl, key, key >> 5, ra, t.calls);
                std::fflush(stdout);
            }
        }
        if (t.addr == 0x00132F40 && (t.calls % 5000) == 0)
        {
            uint32_t p34, v28, gflag;
            std::memcpy(&p34, rdram + ((a0 + 0x34) & 0x1FFFFFF), 4);
            std::memcpy(&v28, rdram + ((p34 + 0x28) & 0x1FFFFFF), 4);
            std::memcpy(&gflag, rdram + 0x752060, 4);
            std::printf("[dmc1:near] a0=0x%x byte=%u p34=0x%x v28=%d gflag=0x%x ret_delta=%d\n", a0, nearByte, p34, (int)v28, gflag, (int)(v0 - a1));
            std::fflush(stdout);
        }
        if (v0 != t.lastV0 || (t.calls % 1000) == 0 || (t.addr == 0x001A22E0 && (t.calls % 50) == 0))
        {
            std::printf("[dmc1:fn] %s(a0=0x%x a1=0x%x a2=0x%x) -> 0x%llx ra=0x%x calls=%u\n", t.name, a0, a1, a2, static_cast<unsigned long long>(_mm_cvtsi128_si64(ctx->r[2])), ra, t.calls);
            std::fflush(stdout);
            t.lastV0 = v0;
        }
    }
    template <int... I>
    static void installTraced(PS2Runtime &runtime, std::integer_sequence<int, I...>)
    {
        ((g_traced[I].orig = runtime.lookupFunction(g_traced[I].addr),
          g_traced[I].orig ? (runtime.replaceFunction(g_traced[I].addr, tracedHook<I>), 0) : 0),
         ...);
    }

    void installHdMovies(PS2Runtime &runtime); // dmc1_movies.cpp
    void installDrawOrder(PS2Runtime &runtime); // dmc1_draw_order.cpp
    void installSoundRange(PS2Runtime &runtime); // dmc1_sound_range.cpp
    void installLifeBar(PS2Runtime &runtime); // dmc1_life_bar.cpp
    void installWidescreen(PS2Runtime &runtime); // dmc1_widescreen.cpp
    void installNearClip(PS2Runtime &runtime);   // dmc1_near_clip.cpp
    void installSoundTrace(PS2Runtime &runtime); // dmc1_sound_trace.cpp
    void installSubtitles(PS2Runtime &runtime);  // dmc1_subtitles.cpp
    void installRoomJump(PS2Runtime &runtime);  // dmc1_room_jump.cpp
    void installTestPlayer(PS2Runtime &runtime); // dmc1_test_player.cpp
    void installShadowClip(PS2Runtime &runtime);  // dmc1_shadow_clip.cpp
    void installOrbMultiplier(PS2Runtime &runtime, int multiplier); // dmc1_orb_multiplier.cpp

    static void apply(PS2Runtime &runtime)
    {
        loadSettings();
        std::printf("[dmc1] settings: %dx%d aspect=%s infHP=%d orbs=x%d movies=%s\n", g.width, g.height,
                    g.widescreen ? "16:9" : "4:3", g.infiniteHealth, g.orbMultiplier, g.upscaledMovies ? "upscaled" : "original");
        const auto displays = app::listDisplays();
        const app::Display &d = displays[std::min<size_t>(g.display, displays.size() - 1)];
        pcsx2gs::SetSmoothEdges(g.smoothEdges); // before the renderer starts
        pcsx2gs::SetSharpen(g.gpuSharpen);
        pcsx2gs::SetFog(g.fog <= 0 ? 100 : g.fog == 1 ? 50 : 0);
        runtime.setPresentShaderEnabled(g.gpuSharpen);
        runtime.setOutputResolution(g.width, g.height, g.widescreen ? 16.0f / 9.0f : 4.0f / 3.0f, g.fullscreen,
                                    d.x, d.y, d.width, d.height);
        if (g.infiniteHealth && (origLifeDown = runtime.lookupFunction(kLifeDownSet)))
            runtime.replaceFunction(kLifeDownSet, lifeDownSetHook);
        if (g.infiniteHealth && (origPlaneMove = runtime.lookupFunction(kPlaneMove)))
            runtime.replaceFunction(kPlaneMove, planeMoveHook);
        if (g.widescreen)
        {
            installWidescreen(runtime);
            installNearClip(runtime);
        }
        if ((origMovieCtrl = runtime.lookupFunction(kMovieCtrl)))
            runtime.replaceFunction(kMovieCtrl, movieCtrlHook);
        if ((origCdMovieTrans = runtime.lookupFunction(kCdMovieTrans)) &&
            (origCdMovieEndCheck = runtime.lookupFunction(kCdMovieEndCheck)))
        {
            runtime.replaceFunction(kCdMovieTrans, cdMovieTransHook);
            runtime.replaceFunction(kCdMovieEndCheck, cdMovieEndCheckHook);
        }
        if (g.upscaledMovies)
            installHdMovies(runtime);
        installDrawOrder(runtime);
        installLifeBar(runtime);
        installSoundTrace(runtime);
        installSoundRange(runtime);
        installSubtitles(runtime);
        installRoomJump(runtime);
        installTestPlayer(runtime);
        installShadowClip(runtime);
        installOrbMultiplier(runtime, g.orbMultiplier);
        pcsx2gs::SetSharpTextures(g.sharpTextures);
        pcsx2gs::SetHdCollectionTextures(g.hdTextures);
        if (std::getenv("PS2X_THREAD_CPU") && (origSwapDBuff = runtime.lookupFunction(kMainGsSwapDBuffDc)))
            runtime.replaceFunction(kMainGsSwapDBuffDc, swapDBuffHook);
        if (std::getenv("DMC1_SKIP_SCENES") && (origSceSkipCheck = runtime.lookupFunction(kSceSkipCheck)))
            runtime.replaceFunction(kSceSkipCheck, sceSkipCheckHook);
        if ((origTaskSleep = runtime.lookupFunction(kTaskSleep)))
            runtime.replaceFunction(kTaskSleep, taskSleepHook);
        if (std::getenv("DMC1_TRACE") && (origMapping = runtime.lookupFunction(0x001707A0)))
            runtime.replaceFunction(0x001707A0, mappingTrace);
        if (std::getenv("DMC1_TRACE") && (origCallCd = runtime.lookupFunction(0x001CE460)))
            runtime.replaceFunction(0x001CE460, callCdTrace);
        if (std::getenv("DMC1_TRACE") && (origReadCheck = runtime.lookupFunction(0x001CE410)))
            runtime.replaceFunction(0x001CE410, readCheckTrace);
        if (std::getenv("DMC1_TRACE"))
            installTraced(runtime, std::make_integer_sequence<int, int(std::size(g_traced))>{});
    }
}

PS2_REGISTER_GAME_OVERRIDE("Devil May Cry (USA)", "SLUS_202.16", 0x00100008, 0, dmc1::apply)
