// HD movies: while the game plays DATA/MOVIE/<name>.PSS and mods/movies has <name>.mp4 or has it in movies.pack (both
// from tools/upscale_videos.py), the enlarged pictures take the place of the disc's. The game keeps decoding its own movie,
// so the sound, the subtitles, the fades and skipping stay as they are; each of its pictures is exchanged for the one
// with the same number.
#include "ps2_runtime.h"
#include "Stubs/CD.h"
#include "Stubs/MovieBars.h"
#include "dmc1_movie_player.h"
#include "movie_pack.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <string>

extern bool (*g_ps2xGifQueueCall)(void (*fn)(const uint8_t *payload), const void *payload, uint32_t size);

namespace pcsx2gs
{
    void SetMoviePicture(int buffer, void *shared);
    void ForgetMovie();
}

namespace dmc1
{
    namespace fs = std::filesystem;

    static bool g_hdEnabled = false;
    static bool g_hdPlaying = false;
    static int g_picture = 0; // of the movie, the next one the game shows
    static std::atomic<bool> g_movieStreaming{false};
    static std::string g_movieName;

    // The movies are 448 lines high. Black lines at the top and at the bottom of each, measured over all its frames;
    // they never change within a movie. DEMO0, TITLE, S15_2 and S15_2S have none.
    static void setMovie(const std::string &name)
    {
        static constexpr const char *kBars40[] = {"DEMO1U",   "S0101_3",  "S0502",    "S0502S", "S0502U", "S0502US",
                                                  "S1101_2",  "S1101_2S", "S1401_2",  "S1402B2U", "S1402B_2",
                                                  "S1402B_4", "S15_1A",   "S15_1AS",  "S15_1B", "S15_1BS"};
        int lines = name == "S01_1" ? 26 : 0;
        for (const char *movie : kBars40)
            if (name == movie)
                lines = 40;
        g_movieName = name;
        ps2_stubs::movieBars = lines / 448.0f;
    }

    bool movieStreaming() { return g_movieStreaming.load(); }
    bool enlargedMovie() { return g_hdPlaying; }
    const std::string &currentMovieName() { return g_movieName; }

    static void onCdStream(uint32_t lbn, bool started)
    {
        g_movieStreaming = false;
        if (!started)
            return;
        for (const auto &f : ps2_stubs::getCdDebugSnapshot().files)
        {
            if (lbn < f.baseLbn || lbn >= f.baseLbn + std::max<uint32_t>(f.sectors, 1))
                continue;
            std::string key = f.key;
            for (auto &ch : key)
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            if (key.find("MOVIE") == std::string::npos || key.find(".PSS") == std::string::npos)
                return;
            std::string name = fs::path(f.key).filename().replace_extension().string();
            name.resize(std::min(name.size(), name.find(';')));
            setMovie(name);
            g_movieStreaming = true;
            return;
        }
    }

    // On the graphics thread, after everything the game has sent before this.
    struct Order
    {
        void *shared;
        int picture, buffer;
    };
    static void inOrder(void (*fn)(const uint8_t *), Order value)
    {
        alignas(16) uint8_t payload[16] = {};
        std::memcpy(payload, &value, sizeof(value));
        if (!g_ps2xGifQueueCall || !g_ps2xGifQueueCall(fn, payload, sizeof(payload)))
            fn(payload);
    }

    void endMovie()
    {
        if (!g_hdPlaying)
            return;
        g_hdPlaying = false;
        std::printf("[dmc1] HD movie: ended after %d pictures\n", g_picture);
        std::fflush(stdout);
        inOrder([](const uint8_t *) { pcsx2gs::ForgetMovie(); }, {});
        movieplayer::stop();
    }

    static std::string g_opened; // by announceMovie
    static std::chrono::steady_clock::time_point g_announced;
    static bool open(const std::string &name)
    {
        // Movies with the picture of another one, with text in it or with other sound: only that one is enlarged.
        static constexpr const char *kSame[][2] = {{"S0502U", "S0502"},  {"S0502US", "S0502S"}, {"S1402B2U", "S1402B_2"},
                                                   {"S15_1B", "S15_1A"}, {"S15_1BS", "S15_1AS"}};
        if (!g_hdEnabled)
            return false;
        std::string key = name;
        for (char &ch : key)
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        for (const auto &[movie, picture] : kSame)
            if (key == movie)
            {
                key = picture;
                break;
            }
        const std::string single = "mods/movies/" + key + ".mp4"; // goes before the one in the pack
        std::error_code ec;
        if (fs::exists(single, ec))
        {
            movieplayer::start(single);
            return true;
        }
        static const std::string kPack = "mods/movies/movies.pack";
        const auto movies = packedMovies(kPack);
        const auto movie = movies.find(key);
        if (movie == movies.end())
            return false;
        const auto [start, size] = movie->second; // FFmpeg reads a part of a file as if it were one
        movieplayer::start("subfile,,start," + std::to_string(start) + ",end," + std::to_string(start + size) + ",,:" + kPack);
        return true;
    }

    // Called by the Movie_ctrl hook: name is the PSS file stem the IOP is streaming.
    void beginMovie(const std::string &name)
    {
        endMovie();
        setMovie(name);
        std::printf("[dmc1] movie: %s", name.c_str());
        if (!g_opened.empty())
            std::printf(" (%s opened %lld ms ago)", g_opened.c_str(), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_announced).count()));
        std::printf("\n");
        std::fflush(stdout);
        if (g_opened != name)
        {
            if (!g_opened.empty())
            {
                std::printf("[dmc1] HD movie: %s had been announced\n", g_opened.c_str());
                movieplayer::stop();
            }
            if (!open(name))
                g_opened.clear();
            else
                g_opened = name;
        }
        g_picture = 0;
        g_hdPlaying = !g_opened.empty();
        g_opened.clear();
    }

    constexpr uint32_t kMovieTable = 0x00503930; // file number, flags

    // The game is about to read the movie of this entry of its table: opening the enlarged one takes a fifth of a second.
    static void announceMovie(const uint8_t *rdram, uint32_t id)
    {
        static constexpr const char *kFiles[] = {"S01_1",    "S0101_3",  "S0502",    "S0502U",  "S0502S",  "S0502US", "S1101_2",
                                                 "S1101_2S", "S1401_2",  "S1402B_2", "S1402B2U", "S1402B_4", "S15_1A", "S15_1AS",
                                                 "S15_1B",   "S15_1BS",  "S15_2",    "S15_2S",  "DEMO0",   "DEMO1U",  "TITLE"};
        constexpr uint16_t kFirst = 322;
        uint16_t file;
        std::memcpy(&file, rdram + kMovieTable + 4u * id, 2);
        g_opened.clear();
        if (file >= kFirst && file - kFirst < std::size(kFiles) && open(kFiles[file - kFirst]))
            g_opened = kFiles[file - kFirst];
        g_announced = std::chrono::steady_clock::now();
    }

    // Movie_set calls this once it has chosen the movie, just before it starts the reading and the movie's task.
    constexpr uint32_t kMovieBufferInit = 0x003FBEF0, kMovieId = 0x0088F3EC;
    static PS2Runtime::RecompiledFunction origBufferInit = nullptr;
    static void bufferInitHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        uint16_t id;
        std::memcpy(&id, rdram + kMovieId, 2);
        // DMC1_MOVIE=number (tests): this one of the table (hexadecimal) in place of any but the title's.
        if (static const char *test = std::getenv("DMC1_MOVIE"); test && id > 4)
        {
            id = static_cast<uint16_t>(std::strtoul(test, nullptr, 16));
            const uint32_t entry = kMovieTable + 4u * id;
            std::memcpy(rdram + kMovieId, &id, 2);
            std::memcpy(rdram + kMovieId + 4, &entry, 4); // where Movie_set has just put it
        }
        announceMovie(rdram, id);
        origBufferInit(rdram, ctx, rt);
    }

    // Always installed: tracks which movie is streaming (for skipping).
    void installMovieTracking()
    {
        ps2_stubs::setCdStreamHook(onCdStream);
    }

    // Movie_loadimage sends one decoded picture to a display buffer, with a list of its own for each of the two. The new one is named before, so that the graphics
    // engine has it at hand when the picture arrives.
    constexpr uint32_t kMovieLoadImage = 0x003FC260, kFirstList = 0x00785180;
    static PS2Runtime::RecompiledFunction origLoadImage = nullptr;
    static void loadImageHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        if (g_hdPlaying)
            inOrder([](const uint8_t *p) {
                Order order;
                std::memcpy(&order, p, sizeof(order));
                pcsx2gs::SetMoviePicture(order.buffer, order.shared);
                movieplayer::drawing(order.picture);
            }, {movieplayer::picture(g_picture), g_picture, getRegU32(ctx, 4) != kFirstList});
        static const bool trace = std::getenv("PS2X_MPEG_TRACE") != nullptr;
        if (trace)
            std::fprintf(stderr, "[mpeg] shown as %d\n", g_picture);
        g_picture += g_hdPlaying;
        origLoadImage(rdram, ctx, rt);
    }

    // The last thing Movie_ctrl does with a movie. It ends its own task afterwards, so it never returns to its hook.
    constexpr uint32_t kMovieBufferRelease = 0x003FBFF0;
    static PS2Runtime::RecompiledFunction origBufferRelease = nullptr;
    static void bufferReleaseHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origBufferRelease(rdram, ctx, rt);
        endMovie();
    }

    // Movie_ctrl asks, a frame at a time, how much room there is for the next part of the movie. There is none until the
    // enlarged one's first pictures are ready, so the sound does not start before them.
    constexpr uint32_t kReadFileGetAddr = 0x003FC050;
    static PS2Runtime::RecompiledFunction origGetAddr = nullptr;
    static void getAddrHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origGetAddr(rdram, ctx, rt);
        if (!g_opened.empty() && !movieplayer::ready() &&
            std::chrono::steady_clock::now() - g_announced < std::chrono::seconds(1))
            setReturnS32(ctx, 0);
    }

    void installHdMovies(PS2Runtime &runtime)
    {
        g_hdEnabled = (origLoadImage = runtime.lookupFunction(kMovieLoadImage)) &&
                      (origBufferRelease = runtime.lookupFunction(kMovieBufferRelease)) &&
                      (origGetAddr = runtime.lookupFunction(kReadFileGetAddr)) &&
                      (origBufferInit = runtime.lookupFunction(kMovieBufferInit));
        if (!g_hdEnabled)
            return;
        runtime.replaceFunction(kMovieLoadImage, loadImageHook);
        runtime.replaceFunction(kMovieBufferRelease, bufferReleaseHook);
        runtime.replaceFunction(kReadFileGetAddr, getAddrHook);
        runtime.replaceFunction(kMovieBufferInit, bufferInitHook);
        installMovieTracking();
    }
}
