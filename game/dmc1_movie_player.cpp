// Decodes an enlarged movie (mods/movies/<name>.mp4, from tools/upscale_videos.py) on the graphics card: FFmpeg with
// Direct3D 11 video decoding, on a device of its own so it never holds up the game's drawing. The pictures go into a
// ring of shared textures that the graphics engine reads directly (third_party/pcsx2/host/gs_movie.cpp).
// There is no clock here: the game says which picture it is at, so picture and sound cannot drift apart.
#include "dmc1_movie_player.h"

#include <windows.h>

#include <d3d11_4.h>
#include <dxgi.h>
#include <wrl/client.h>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace pcsx2gs
{
    uint64_t Adapter();
}

namespace dmc1::movieplayer
{
    using Microsoft::WRL::ComPtr;

    namespace
    {
        constexpr int kSlots = 8;
        struct Slot
        {
            ComPtr<ID3D11Texture2D> texture;
            HANDLE shared = nullptr;
            int picture = -1;
        };

        std::mutex g_mutex; // slots, g_at, g_drawing
        std::condition_variable g_moved;
        Slot g_slots[kSlots];
        int g_at = 0;      // the game's picture
        int g_drawing = 0; // the graphics engine's
        std::atomic<bool> g_run{false}, g_done{false};
        struct Thread : std::thread
        {
            using std::thread::operator=;
            ~Thread() { stop(); if (joinable()) join(); }
        } g_thread;
        std::chrono::steady_clock::time_point g_started;
        ComPtr<ID3D11Device> g_device;
        ComPtr<ID3D11DeviceContext> g_context;

        bool createDevice()
        {
            if (g_device)
                return true;
            const uint64_t wanted = pcsx2gs::Adapter(); // sharing works only on the same card
            if (!wanted)
                return false;
            ComPtr<IDXGIFactory1> factory;
            ComPtr<IDXGIAdapter1> adapter;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
                return false;
            for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i)
            {
                DXGI_ADAPTER_DESC1 d;
                adapter->GetDesc1(&d);
                if ((static_cast<uint64_t>(static_cast<uint32_t>(d.AdapterLuid.HighPart)) << 32 | d.AdapterLuid.LowPart) == wanted)
                    break;
                adapter.Reset();
            }
            if (!adapter)
                return false;
            for (const UINT flags : {static_cast<UINT>(D3D11_CREATE_DEVICE_VIDEO_SUPPORT), 0u})
                if (SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, nullptr, 0,
                                                D3D11_SDK_VERSION, &g_device, nullptr, &g_context)))
                    break;
            if (ComPtr<ID3D11Multithread> locks; g_context && SUCCEEDED(g_context.As(&locks)))
                locks->SetMultithreadProtected(TRUE);
            return g_device != nullptr;
        }

        bool createSlots(UINT width, UINT height)
        {
            for (Slot &s : g_slots)
            {
                const CD3D11_TEXTURE2D_DESC d(DXGI_FORMAT_NV12, width, height, 1, 1, D3D11_BIND_SHADER_RESOURCE,
                                              D3D11_USAGE_DEFAULT, 0, 1, 0, D3D11_RESOURCE_MISC_SHARED);
                ComPtr<IDXGIResource> r;
                if (FAILED(g_device->CreateTexture2D(&d, nullptr, &s.texture)) || FAILED(s.texture.As(&r)) ||
                    FAILED(r->GetSharedHandle(&s.shared)))
                    return false;
            }
            return true;
        }

        AVPixelFormat pickFormat(AVCodecContext *cc, const AVPixelFormat *formats)
        {
            for (const AVPixelFormat *f = formats; *f != AV_PIX_FMT_NONE; ++f)
                if (*f == AV_PIX_FMT_D3D11 && cc->hw_device_ctx)
                    return *f;
            for (const AVPixelFormat *f = formats; *f != AV_PIX_FMT_NONE; ++f)
                if (*f == AV_PIX_FMT_YUV420P || *f == AV_PIX_FMT_NV12)
                    return *f;
            return AV_PIX_FMT_NONE;
        }

        AVBufferRef *decoderDevice()
        {
            AVBufferRef *ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
            if (!ref)
                return nullptr;
            auto *d = static_cast<AVD3D11VADeviceContext *>(reinterpret_cast<AVHWDeviceContext *>(ref->data)->hwctx);
            d->device = g_device.Get();
            d->device->AddRef(); // FFmpeg releases it
            if (av_hwdevice_ctx_init(ref) < 0)
                av_buffer_unref(&ref);
            return ref;
        }

        struct Movie
        {
            AVFormatContext *file = nullptr;
            AVCodecContext *codec = nullptr;
            AVPacket *packet = av_packet_alloc();
            AVFrame *frame = av_frame_alloc();
            SwsContext *convert = nullptr;
            std::vector<uint8_t> nv12;
            ComPtr<ID3D11Query> done;
            int count = 0;

            ~Movie()
            {
                sws_freeContext(convert);
                av_frame_free(&frame);
                av_packet_free(&packet);
                avcodec_free_context(&codec);
                avformat_close_input(&file);
            }

            // False: stopped, or it cannot be shown.
            bool store()
            {
                const int index = count++;
                const UINT w = static_cast<UINT>(frame->width) & ~1u, h = static_cast<UINT>(frame->height) & ~1u;
                if (!g_slots[0].texture)
                {
                    std::printf("[dmc1] HD movie: %ux%u, ready after %lld ms, decoded %s\n", w, h,
                                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_started).count()),
                                frame->format == AV_PIX_FMT_D3D11 ? "on the graphics card" : "on the processor");
                    std::fflush(stdout);
                    if (!createSlots(w, h))
                        return false;
                }
                Slot &slot = g_slots[index % kSlots];
                {
                    std::unique_lock lock(g_mutex);
                    // the engine draws a picture up to one later than it is told, and the card a little after that
                    g_moved.wait(lock, [&] { return !g_run || index - kSlots < g_drawing - 2; });
                    if (!g_run)
                        return false;
                    if (index < g_at) // too late: catch up
                        return true;
                    slot.picture = -1;
                }
                if (frame->format == AV_PIX_FMT_D3D11)
                {
                    const D3D11_BOX box = {0, 0, 0, w, h, 1};
                    g_context->CopySubresourceRegion(slot.texture.Get(), 0, 0, 0, 0, reinterpret_cast<ID3D11Texture2D *>(frame->data[0]),
                                                     static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1])), &box);
                }
                else
                {
                    nv12.resize(static_cast<size_t>(w) * h * 3 / 2);
                    uint8_t *planes[2] = {nv12.data(), nv12.data() + static_cast<size_t>(w) * h};
                    const int strides[2] = {static_cast<int>(w), static_cast<int>(w)};
                    convert = sws_getCachedContext(convert, w, h, static_cast<AVPixelFormat>(frame->format), w, h, AV_PIX_FMT_NV12,
                                                   SWS_POINT, nullptr, nullptr, nullptr);
                    sws_scale(convert, frame->data, frame->linesize, 0, h, planes, strides);
                    g_context->UpdateSubresource(slot.texture.Get(), 0, nullptr, nv12.data(), w, 0);
                }
                // The other device sees it once the card has finished it.
                if (!done)
                {
                    const D3D11_QUERY_DESC q = {D3D11_QUERY_EVENT, 0};
                    if (FAILED(g_device->CreateQuery(&q, &done)))
                        return false;
                }
                g_context->End(done.Get());
                g_context->Flush();
                while (g_run && g_context->GetData(done.Get(), nullptr, 0, 0) == S_FALSE)
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                std::lock_guard lock(g_mutex);
                slot.picture = index;
                return true;
            }

            void play(const std::filesystem::path &path)
            {
                const auto name = path.u8string();
                if (avformat_open_input(&file, reinterpret_cast<const char *>(name.c_str()), nullptr, nullptr) < 0)
                    return; // avformat_find_stream_info is left out: it decodes pictures, and an .mp4 says everything itself
                const AVCodec *decoder = nullptr;
                const int stream = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
                if (stream < 0)
                    return;
                codec = avcodec_alloc_context3(decoder);
                avcodec_parameters_to_context(codec, file->streams[stream]->codecpar);
                codec->hw_device_ctx = decoderDevice();
                codec->get_format = pickFormat;
                codec->thread_count = 0;
                if (avcodec_open2(codec, decoder, nullptr) < 0)
                    return;
                bool more = true;
                while (more && g_run)
                {
                    more = av_read_frame(file, packet) >= 0;
                    if (more && packet->stream_index != stream)
                    {
                        av_packet_unref(packet);
                        continue;
                    }
                    avcodec_send_packet(codec, more ? packet : nullptr);
                    av_packet_unref(packet);
                    while (avcodec_receive_frame(codec, frame) == 0)
                        if (!store())
                            return;
                }
            }
        };
    }

    void start(const std::filesystem::path &file)
    {
        stop();
        if (g_thread.joinable())
            g_thread.join();
        g_at = g_drawing = 0;
        g_done = false;
        g_run = true;
        g_started = std::chrono::steady_clock::now();
        g_thread = std::thread([file] {
            if (createDevice())
                Movie().play(file);
            g_done = true;
            std::unique_lock lock(g_mutex);
            g_moved.wait(lock, [] { return !g_run; }); // the last pictures are still to be shown
            for (Slot &s : g_slots)
                s = {};
        });
    }

    bool playing() { return g_run; }

    void stop()
    {
        {
            std::lock_guard lock(g_mutex);
            g_run = false;
            g_at = 0;
        }
        g_moved.notify_all();
        // The thread clears up by itself: the game does not wait for it.
    }

    bool ready()
    {
        if (!g_run || g_done)
            return true;
        std::lock_guard lock(g_mutex);
        return g_slots[3].picture == 3;
    }

    void *picture(int index)
    {
        std::lock_guard lock(g_mutex);
        g_at = index;
        const Slot *best = nullptr;
        for (const Slot &s : g_slots)
            if (s.picture >= 0 && s.picture <= index && (!best || s.picture > best->picture))
                best = &s;
        static int late = 0;
        if ((!best || best->picture != index) && late++ < 20)
            std::printf("[dmc1] HD movie: picture %d is not ready (%d)\n", index, best ? best->picture : -1);
        return best ? best->shared : nullptr;
    }

    void drawing(int index)
    {
        {
            std::lock_guard lock(g_mutex);
            g_drawing = index;
        }
        g_moved.notify_all();
    }
}
