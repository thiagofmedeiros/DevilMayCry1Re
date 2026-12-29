#pragma once

// GPU rasterizer for the GS. GS local memory lives in a GL shader storage buffer and primitives are drawn
// straight into it by a fragment shader that runs the full GS pixel pipeline (gs_gpu_pipeline). The CPU
// copy (the backend's m_vram) stays the reference for everything else: pages the GPU drew are downloaded
// before the CPU reads them, and pages the CPU wrote are uploaded before the next draw.
//
// All methods except the constructor, RequestFullUpload and Available must run on the thread that called
// Init (the GS thread), which owns the GL context.

#include "runtime/gs/gs_types.h"

#include <atomic>
#include <bitset>
#include <intrin.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gsgpu
{
    struct GpuVertex;
    struct GpuDrawState;
}

// 512 GS memory pages as eight 64-bit words.
struct GpuPageSet
{
    uint64_t w[8]{};
    bool test(uint32_t p) const { return (w[p >> 6] >> (p & 63u)) & 1ull; }
    void set(uint32_t p) { w[p >> 6] |= 1ull << (p & 63u); }
    void reset(uint32_t p) { w[p >> 6] &= ~(1ull << (p & 63u)); }
    void set() { for (uint64_t &x : w) x = ~0ull; }
    void reset() { for (uint64_t &x : w) x = 0; }
    bool none() const { uint64_t a = 0; for (uint64_t x : w) a |= x; return a == 0; }
    bool any() const { return !none(); }
    size_t count() const { size_t n = 0; for (uint64_t x : w) n += static_cast<size_t>(__popcnt64(x)); return n; }
    GpuPageSet &operator|=(const GpuPageSet &o) { for (int i = 0; i < 8; ++i) w[i] |= o.w[i]; return *this; }
    GpuPageSet &operator&=(const GpuPageSet &o) { for (int i = 0; i < 8; ++i) w[i] &= o.w[i]; return *this; }
    GpuPageSet operator~() const { GpuPageSet r; for (int i = 0; i < 8; ++i) r.w[i] = ~w[i]; return r; }
    bool intersects(const GpuPageSet &o) const { uint64_t a = 0; for (int i = 0; i < 8; ++i) a |= w[i] & o.w[i]; return a != 0; }
};

// What the native presented frame was read from, for building the high-resolution image (main thread).
struct GpuHiResSource
{
    bool valid = false;
    int slot = -1;              // capture slot holding the planes of this frame
    uint32_t block = 0, width64 = 1, psm = 0;
    int destX = 0, destY = 0;   // where the source rectangle sits in the presented frame
    int srcX = 0, srcY = 0;     // first source pixel
    uint32_t w = 0, h = 0;
    bool halfLine = false;      // field rendered half a line up (XYOFFSET.OFY +0.5): present it half a line lower
};
extern GpuHiResSource g_gpuHiResSource;
// Field rendering: per frame page base, primitives drawn with an integer / half-line OFY since that
// buffer was last presented, and the resulting decision.
extern uint32_t g_fbpHalfCount[512][3];
bool fieldIsHalfLine(uint32_t fbp);

namespace gsgpu
{
    struct PrimRun;
    struct SpriteSpan;
}

class GpuDrawer
{
public:
    static constexpr uint32_t kPageCount = 512u;
    static constexpr uint32_t kPageBytes = 8192u;

    GpuDrawer();
    ~GpuDrawer();

    // Creates the hidden window that carries the GL context. Must run on the main (window) thread, after
    // the host window exists. Returns nullptr when GL 4.5 with fragment shader interlock is unavailable.
    static void *CreateContextWindow();

    // Makes the context current on the calling thread and builds the GL objects.
    bool Init(void *contextWindow);
    bool Available() const { return m_ready; }
    bool CanUpload() const;

    void Submit(const GSPrimitiveBatch &batch, const uint16_t *clut, uint64_t clutGeneration, uint8_t *vram);
    // The same for a run of primitives already converted (gs_prim_groups.h); `batches` and `vertices` are
    // its group's.
    void SubmitRun(const gsgpu::PrimRun &run, const GSPrimitiveBatch *batches, const gsgpu::GpuVertex *vertices,
                   const uint16_t *clut, uint64_t clutGeneration, uint8_t *vram);
    // Issues queued primitives to the GPU without waiting.
    void Kick(uint8_t *vram);

    // Makes the CPU copy current for the given pages (or all), waiting for the GPU.
    void DownloadPages(uint8_t *vram, uint32_t firstPage, uint32_t count);
    void DownloadAll(uint8_t *vram);
    bool HasGpuDirty(uint32_t firstPage, uint32_t count) const;

    // The CPU wrote these pages: they are uploaded before the next draw.
    void MarkCpuWritten(uint8_t *vram, uint32_t firstPage, uint32_t count);
    // Local->local transfer on the GPU. dst pages become GPU-owned.
    void CopyLocal(uint8_t *vram, const GSTransferCommand &command, uint32_t dstFirstPage, uint32_t dstPageCount);

    // Host->local transfer pixels [firstPixel, firstPixel + count) from `data` (bytesPerPixel 0 = 4-bit).
    void UploadLocal(uint8_t *vram, uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dsax, uint32_t dsay, uint32_t rrw,
                     uint32_t firstPixel, uint32_t count, uint32_t bytesPerPixel, const uint8_t *data, size_t bytes,
                     uint32_t dstFirstPage, uint32_t dstPageCount);

    // Snapshot of all GS memory for presentation, copied on the GPU and read back once the GPU is done.
    // Up to kCapturesInFlight snapshots are pending, so the GS thread queues the next frame's work while
    // the GPU still renders the last one. PollCapture returns the oldest (out and its display) when it is
    // ready, or waits for it when `wait`.
    // Only the planes' pages of the frames `display` can present are copied for the high-resolution compose.
    void BeginCapture(uint8_t *vram, const GSPresentationRequest &display);
    static constexpr int kCapturesInFlight = 2;
    bool PollCapture(std::vector<uint8_t> &out, GSPresentationRequest &display, bool wait);
    bool CapturePending() const { return m_captureCount != 0; }
    int CaptureCount() const { return m_captureCount; }

    // Resolution multiplier N: the GS is rendered N*N times with sub-pixel offsets (N*N planes of GS
    // memory). Must be set before Init; 1 = native only.
    static void SetResolutionScale(int n);
    static int ResolutionScale();
    // Slot of the planes copied with the last capture PollCapture returned (GS thread).
    int LastCaptureSlot() const { return m_publishedSlot; }
    // Reserves a published slot for the next ComposeHiRes (which releases it). Call it under the lock
    // that guards the published slot, so the GS thread cannot take the slot for a new capture between
    // the presenter choosing it and composing from it.
    static void PinCaptureSlot(int slot);

    // Main thread, raylib context current: builds the N-times image of a presented native frame (RGBA8,
    // `stridePx` pixels per row) from the captured planes. Returns a GL texture name usable in the main
    // context (0 = not available) and its size. dumpPath != nullptr also writes it as a PPM.
    static unsigned ComposeHiRes(const uint8_t *rgba, uint32_t stridePx, uint32_t width, uint32_t height,
                                 const GpuHiResSource &source, uint32_t &outWidth, uint32_t &outHeight,
                                 const char *dumpPath);

    // Palette load (CLD) on the GPU, in stream order. fromGpu: the source holds GPU-drawn pixels, so the
    // CPU palette is not updated for those entries; draws then get their palettes expanded on the GPU.
    // cpuClut is the CPU palette before the load. ClutOnGpu: some palette entries exist only on the GPU.
    bool CanLoadClut() const;
    void LoadClut(uint8_t *vram, const uint16_t *cpuClut, uint32_t cbp, uint32_t cpsm, uint32_t csm, uint32_t csa,
                  uint32_t cbw, uint32_t cou, uint32_t cov, bool fourBit, bool fromGpu);
    bool ClutOnGpu() const { return (m_clutOwned[0] | m_clutOwned[1] | m_clutOwned[2] | m_clutOwned[3] | m_clutOwned[4] |
                                     m_clutOwned[5] | m_clutOwned[6] | m_clutOwned[7]) != 0u; }

    // Any thread: the whole CPU copy changed (initialize/reset/foreign writes).
    void RequestFullUpload() { m_fullUpload.store(true, std::memory_order_release); }

private:
    struct Gl;

    void UploadCpuDirty(uint8_t *vram);
    void IssueDraw();
    // Ends the draw call when a primitive sampling `textures` cannot join it; returns its state's index.
    uint32_t PrepareDraw(const GSPrimitiveBatch &batch, const GpuPageSet &textures, const uint16_t *clut, uint64_t clutGeneration, uint8_t *vram);
    void NoteDrawn(uint32_t stateIndex, size_t firstVertex, float pixels, const GpuPageSet &writes);
    uint32_t StateIndexFor(const GSPrimitiveBatch &batch, const uint16_t *clut, uint64_t clutGeneration, bool renderTarget);

    std::unique_ptr<Gl> m_gl;
    struct PendingCapture
    {
        GpuPageSet pages; // the pages this capture copied
        void *fence = nullptr;
        int slot = -1;    // high-resolution plane slot, -1 at native resolution
        int readback = 0; // readback buffer holding plane 0
        GSPresentationRequest display{};
    };
    PendingCapture m_captures[kCapturesInFlight]; // oldest first
    int m_captureCount = 0;
    uint32_t m_planes = 1;
    uint32_t m_cols = 1;
    bool m_planeScissor = false; // one hardware scissor per plane instead of clip planes
    uint64_t m_clutOwned[8] = {};
    struct ClutJob { uint32_t slot, format, texa, pad; };
    std::vector<ClutJob> m_clutJobs;
    int m_publishedSlot = -1;
    GpuPageSet m_drawn; // pages whose contents the GPU rendered (per-plane jittered images)
    bool m_ready = false;
    std::atomic<bool> m_fullUpload{true};

    GpuPageSet m_gpuDirty;  // GPU copy newer than the CPU copy
    GpuPageSet m_cpuDirty;  // CPU copy newer than the GPU copy
    GpuPageSet m_batchWrites; // pages written by primitives queued in the current draw
    // A primitive of this draw call can lower stored depth (ZTST ALWAYS with depth writes); depth-tested
    // primitives after it start a new draw call so their early depth rejection stays valid.
    bool m_depthLowered = false;

    std::vector<gsgpu::GpuVertex> m_vertices;
    std::vector<gsgpu::GpuDrawState> m_states;
    std::vector<float> m_statePixels; // per state: pixels drawn with it
    std::vector<gsgpu::SpriteSpan> m_sprites;
    std::vector<uint32_t> m_cluts; // 256 words per slot
    // Palettes already expanded in this draw call: (CLUT generation, TEX0/TEXA fields) -> slot.
    struct ClutSlotKey
    {
        uint64_t generation;
        uint32_t tex;
        uint32_t texa;
        uint32_t slot;
    };
    ClutSlotKey m_clutSlotCache[8]{};
    uint32_t m_clutSlotCount = 0;
    uint32_t m_clutSlotNext = 0;
    struct ExpandedClut
    {
        uint64_t generation = ~0ull;
        uint32_t tex = 0;
        uint32_t texa = 0;
        uint32_t words[256]{};
    };
    static constexpr uint32_t kExpandedClutCache = 32;
    ExpandedClut m_expandedCluts[kExpandedClutCache]{};
    uint32_t m_expandedNext = 0;

    // Draw state dedupe: the previous primitive's inputs and the index they produced.
    GSDrawState m_lastState{};
    uint64_t m_lastClutGeneration = ~0ull;
    uint32_t m_lastStateIndex = ~0u;
    bool m_lastUsedClut = false;
    bool m_lastRenderTarget = false;
    uint32_t m_lastClutSlot = ~0u;
};
