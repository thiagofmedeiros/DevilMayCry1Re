#pragma once

// GPU (OpenGL 4.5) port of GSCpuBackend's rasterizer. This file only prepares data and shader text;
// the host owns every GL call.
//
// Host contract:
//  - SSBO 0: coherent uint vram[1048576] (GS local memory), SSBO 1: GpuDrawState[], SSBO 2: uint clut[256 * slots].
//  - FBO without attachments, 2048x2048, glViewport(0, 0, 2048, 2048), no depth test, blending or culling.
//  - Vertex attributes (stride 64 = sizeof(GpuVertex)):
//      loc0 vec4  offset 0  (x, y, z, q)
//      loc1 vec4  offset 16 (r, g, b, a)
//      loc2 vec4  offset 32 (s, t, u, v)
//      loc3 float offset 48 (fog)
//      loc4 uint  offset 52 (state)      glVertexAttribIPointer
//      loc5 uvec2 offset 56 (pad[0..1])  glVertexAttribIPointer
//  - Provoking vertex does not matter: every flat value is identical on all vertices of a primitive.
//  - Draw as GL_TRIANGLES in submission order (fragment shader interlock orders overlapping pixels).
//
// GpuVertex semantics depend on the mode in state bits 28..31 (see kMode* below):
//  Triangle: x, y = GS window pixel coordinates (vertex x/16 - OFX>>4), slightly pushed outwards so GL covers
//            what the CPU's w >= -1e-4 edge test covers; z = vertex Z - pad[0] (float delta); q = Q;
//            r, g, b, a = colour 0..255 (all three = last vertex when IIP=0); s, t = S, T; u, v = raw UV
//            (1/16 texel units); fog = 0..255; pad[0] = Z base (uint); pad[1] = 0.
//  Sprite:   x, y = corners of the scissored rectangle; z, q = unclipped rectangle origin (X0, Y0);
//            r, g, b, a = colour of vertex 1; s, t = texel U, V at the origin edge, u, v = at the far edge;
//            fog = vertex 1 fog; pad[0] = Z; pad[1] = width | height << 16 of the unclipped rectangle.
//  Pixel:    one 1x1 quad per line/point pixel with its exact colour, fog and pad[0] = Z (no texturing,
//            as DrawLine / the point path never texture).

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <vector>

namespace gsgpu
{
    struct GpuVertex
    {
        float x, y, z, q;
        float r, g, b, a;
        float s, t, u, v;
        float fog;
        uint32_t state; // bits 0..27 draw state index, bits 28..31 mode
        uint32_t pad[2];
        uint32_t bounds[2]; // triangle's texel rectangle, 1/8 texels: s16 min | s16 max << 16 of u, v; 0 = none
    };
    static_assert(sizeof(GpuVertex) == 72, "GpuVertex must be 72 bytes");

    constexpr uint32_t kModeTriangle = 0u;
    constexpr uint32_t kModeSprite = 1u;
    constexpr uint32_t kModePixel = 2u;
    constexpr uint32_t kStateIndexMask = 0x0FFFFFFFu;

    // Word layout of GpuDrawState (std430 uint[32] per element).
    enum GpuStateWord : uint32_t
    {
        kWFrameBlock = 0,  // FRAME.FBP << 5 (block address)
        kWFrameWidth = 1,  // max(FBW, 1), also used for the depth buffer
        kWFramePsm = 2,
        kWFrameMask = 3,   // FBMSK
        kWZBlock = 4,      // ZBUF.ZBP << 5
        kWZPsm = 5,
        kWZMask = 6,
        kWScissorX = 7,    // x0 | x1 << 16
        kWScissorY = 8,    // y0 | y1 << 16
        kWTexBlock = 9,    // TBP0
        kWTexWidth = 10,   // TBW (raw)
        kWTexPsm = 11,
        kWTexMisc = 12,    // TW | TH << 8 | TCC << 16 | TFX << 24
        kWTexSize = 13,    // textureWidth | textureHeight << 16
        kWClampMode = 14,  // WMS | WMT << 2
        kWClampU = 15,     // MINU | MAXU << 16
        kWClampV = 16,     // MINV | MAXV << 16
        kWTex1Lo = 17,
        kWTex1Hi = 18,
        kWTexa = 19,       // TA0 | AEM << 8 | TA1 << 16
        kWAlpha = 20,      // A | B << 2 | C << 4 | D << 6
        kWAlphaFix = 21,
        kWTest = 22,       // TEST bits 0..31
        kWFba = 23,
        kWPabe = 24,
        kWMip1Lo = 25,     // MIPTBP1 (levels 1..3)
        kWMip1Hi = 26,
        kWMip2Lo = 27,     // MIPTBP2 (levels 4..6)
        kWMip2Hi = 28,
        kWFogColor = 29,   // R | G << 8 | B << 16
        kWPrim = 30,       // IIP | TME << 1 | FGE << 2 | ABE << 3 | FST << 4 | linearFilter << 5 | type << 8
        kWClutSlot = 31,
    };

    struct GpuDrawState
    {
        uint32_t w[32];
    };
    static_assert(sizeof(GpuDrawState) == 128, "GpuDrawState must be 128 bytes");

    GpuDrawState makeDrawState(const GSDrawState &state, uint32_t clutSlot);

    // True when emitPrimitive would certainly draw nothing (ZTST NEVER, outside the scissor, or a
    // zero-area triangle): such primitives need no page tracking, state or batching at all.
    bool primitiveCulled(const GSPrimitiveBatch &batch);

    // Appends GL triangles for one primitive; false when it can draw nothing.
    bool emitPrimitive(const GSPrimitiveBatch &batch, uint32_t stateIndex, std::vector<GpuVertex> &out);

    bool needsClut(const GSDrawState &state);

    // Port of GSCpuBackend::ExpandClut / LookupCLUT (clut = GSCpuBackend::m_clut layout).
    void expandClut(const GSDrawState &state, const uint16_t clut[512], uint32_t out[256]);

    // 512-bit page masks (8 KB pages): pages the primitive may write (frame, plus Z when tested or written)
    // and pages it may sample as texture.
    void primitivePages(const GSPrimitiveBatch &batch, uint64_t writePages[8], uint64_t texturePages[8]);

    const char *vertexShaderSource();
    const char *fragmentShaderSource();
    // The same functions with the merged sprites' main (gs_gpu_sprite_layers.h).
    const char *layerShaderSource();
    // Compute shader decoding a draw state's texture for TextureCache (gs_gpu_texture_cache.h), and the pages
    // (8 KB, 512-bit mask) of a width x height texture.
    const char *textureDecodeShaderSource();
    void texturePages(const GpuDrawState &state, uint32_t width, uint32_t height, uint64_t pages[8]);
    const char *composeShaderSource();
    const char *clutLoadShaderSource();
    const char *clutExpandShaderSource();
    // Compute shader copying a rectangle between two GS buffers (local->local transfer), using the same
    // readPixel/writePixel as the fragment shader. Uniforms: uvec4 uSrc (bp, bw, psm, 0), uvec4 uDst,
    // uvec4 uPos (ssax, ssay, dsax, dsay), uvec2 uSize (rrw, rrh). Work groups of 8x8.
    const char *localCopyShaderSource();
    // Compute shader writing host->local transfer pixels from a byte stream in SSBO binding 3.
    // Uniforms: uvec4 uDst (bp, bw, psm, bytesPerPixel; 0 = 4-bit), uvec4 uPos (dsax, dsay, rrw, firstPixel),
    // uint uCount. One invocation per pixel, groups of 64.
    const char *hostUploadShaderSource();
}
