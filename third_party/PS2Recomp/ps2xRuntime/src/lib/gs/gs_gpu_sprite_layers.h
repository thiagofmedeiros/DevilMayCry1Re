#pragma once

// Merging of stacked sprites. Effects such as sea foam are dozens of large blended sprites on top of each
// other; drawn one by one, every pixel waits in the fragment interlock once per layer, reading and writing
// GS memory each time. A run of consecutive sprites that share the frame and depth buffers and leave depth
// alone is drawn instead as one quad over their union, whose shader loads the pixel once, applies the
// layers in order and stores it once. Every layer goes through the same functions as a separate draw, so
// the result is identical. One quad covers each pixel once: no interlock, only barriers around the draw.

#include "gs_gpu_pipeline.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace gsgpu
{
    // Either plain geometry (layers == 0) or a merged run drawn by the quad at `first`.
    struct DrawRange
    {
        uint32_t first;
        uint32_t count;
        uint32_t layers;
    };

    // Consecutive sprites in the queued geometry: the only places to look for stacks.
    struct SpriteSpan
    {
        uint32_t first, end;
    };
    inline void noteSprites(std::vector<SpriteSpan> &spans, uint32_t first, uint32_t end)
    {
        if (!spans.empty() && spans.back().end == first)
            spans.back().end = end;
        else
            spans.push_back({first, end});
    }

    constexpr uint32_t kMaxLayers = 64u;
    constexpr float kMinLayerPixels = 60000.0f; // smaller runs do not repay the extra draw call

    inline bool canShareLayers(const GpuDrawState &a, const GpuDrawState &b)
    {
        for (uint32_t w : {kWFrameBlock, kWFrameWidth, kWFramePsm, kWZBlock, kWZPsm})
            if (a.w[w] != b.w[w])
                return false;
        return b.w[kWZMask] != 0u && b.w[kWFrameBlock] != b.w[kWZBlock];
    }

    // Splits the queued geometry into ranges in submission order; quads of merged runs are appended to
    // `vertices`. Leaves `ranges` empty when there is nothing to merge.
    inline void planSpriteLayers(std::vector<GpuVertex> &vertices, const std::vector<GpuDrawState> &states,
                                 const std::vector<SpriteSpan> &spans, std::vector<DrawRange> &ranges)
    {
        ranges.clear();
        static const bool s_off = std::getenv("PS2X_NO_SPRITE_MERGE") != nullptr;
        if (s_off)
            return;
        const uint32_t total = static_cast<uint32_t>(vertices.size());
        uint32_t plainFrom = 0u;
        for (const SpriteSpan &span : spans)
        for (uint32_t i = span.first; i + 18u <= span.end;)
        {
            const GpuDrawState &firstState = states[vertices[i].state & kStateIndexMask];
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, covered = 0.0f;
            uint32_t end = i, layers = 0u;
            while (end + 6u <= span.end && layers < kMaxLayers &&
                   canShareLayers(firstState, states[vertices[end].state & kStateIndexMask]))
            {
                const GpuVertex &a = vertices[end], &b = vertices[end + 4u];
                const float nx0 = std::min(x0, a.x), ny0 = std::min(y0, a.y), nx1 = std::max(x1, b.x), ny1 = std::max(y1, b.y);
                const float area = covered + (b.x - a.x) * (b.y - a.y);
                // Sprites that spread out instead of stacking would mostly test layers that miss the pixel.
                if (layers != 0u && (nx1 - nx0) * (ny1 - ny0) * static_cast<float>(layers + 1u) > area * 3.0f)
                    break;
                x0 = nx0, y0 = ny0, x1 = nx1, y1 = ny1, covered = area;
                ++layers;
                end += 6u;
            }
            if (layers < 3u || covered < kMinLayerPixels)
            {
                i = std::max(end, i + 6u);
                continue;
            }
            if (i > plainFrom)
                ranges.push_back({plainFrom, i - plainFrom, 0u});
            ranges.push_back({static_cast<uint32_t>(vertices.size()), 6u, layers});
            GpuVertex quad{};
            quad.state = vertices[i].state;
            quad.pad[0] = i;
            quad.pad[1] = layers;
            const float corners[6][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y0}, {x1, y1}, {x0, y1}};
            for (const auto &c : corners)
            {
                quad.x = c[0];
                quad.y = c[1];
                vertices.push_back(quad);
            }
            i = end;
            plainFrom = end;
        }
        if (!ranges.empty() && plainFrom < total)
            ranges.push_back({plainFrom, total - plainFrom, 0u});
    }

    // main() of the merged quads, appended to the fragment shader's shared functions. SSBO 9 is the vertex
    // buffer: layer i is the sprite whose first vertex is vExtra.x + 6 * i.
    inline constexpr const char *kLayerFragmentMain = R"GLSL(
layout(std430, binding = 9) readonly restrict buffer Vertices { uint vertexWords[]; };
const uint kVertexWords = 18u;
float VF(uint base, uint i) { return uintBitsToFloat(vertexWords[base + i]); }

void main()
{
    gBase = (vState & 0x0FFFFFFFu) * 32u;
    gPlane = vPlane;
    int x = int(floor(gl_FragCoord.x)) - vTile.x;
    int y = int(floor(gl_FragCoord.y)) - vTile.y;
    // Where the sprites' own quads would cover this pixel: its centre in unjittered coordinates.
    vec2 centre = vec2(float(x), float(y)) + 0.5 + vJitter;

    locatePixel(S(2u), S(0u), S(1u), uint(x), uint(y), gFrameWord, gFrameShift, gFrameMask);
    locatePixel(S(5u), S(4u), S(1u), uint(x), uint(y), gDepthWord, gDepthShift, gDepthMask);
    gFrameWord += gPlane * kPlaneWords;
    gDepthWord += gPlane * kPlaneWords;
    gFractionIndex = gDepthWord * 2u + (gDepthShift >> 4u);
    uint depth = (vram[gDepthWord] >> gDepthShift) & gDepthMask;
    bool depthTieWins = kFractionSlack >= depthFraction[gFractionIndex]; // sprites have no depth fraction
    uint raw = (vram[gFrameWord] >> gFrameShift) & gFrameMask;
    uint before = raw;

    for (uint layer = 0u; layer < vExtra.y; ++layer)
    {
        uint a = (vExtra.x + layer * 6u) * kVertexWords;
        uint b = a + 4u * kVertexWords; // the opposite corner
        if (centre.x < VF(a, 0u) || centre.y < VF(a, 1u) || centre.x >= VF(b, 0u) || centre.y >= VF(b, 1u))
            continue;
        gBase = (vertexWords[a + 13u] & 0x0FFFFFFFu) * 32u;
        uint scissorX = S(7u), scissorY = S(8u);
        if (x < int(scissorX & 0xFFFFu) || x > int(scissorX >> 16u) || y < int(scissorY & 0xFFFFu) || y > int(scissorY >> 16u))
            continue;
        uint z = clampDepthForPsm(S(5u), vertexWords[a + 14u]);
        uint ztst = (S(22u) >> 17u) & 3u;
        if (ztst == 0u || (ztst >= 2u && !(z > depth || (z == depth && ztst == 2u && depthTieWins))))
            continue;

        ivec4 color = ivec4(clampU8(int(VF(a, 4u) + kColorEps)), clampU8(int(VF(a, 5u) + kColorEps)),
                            clampU8(int(VF(a, 6u) + kColorEps)), clampU8(int(VF(a, 7u) + kColorEps)));
        uint prim = S(30u);
        if ((prim & 2u) != 0u)
        {
            vec2 uv = spriteTexCoord(ivec2(x, y), vec2(VF(a, 2u), VF(a, 3u)), vertexWords[a + 15u],
                                     vec4(VF(a, 8u), VF(a, 9u), VF(a, 10u), VF(a, 11u)));
            if ((prim & (1u << 20u)) != 0u)
                uv -= vJitter;
            bool filt;
            int level0;
            color = combineTexture(color, unpackTexel(sampleTexture(uv.x, uv.y, 1.0, filt, level0)));
        }
        if ((prim & 4u) != 0u)
            color = applyFog(color, uint(clampU8(int(VF(a, 12u) + kColorEps))));
        uint writeMask = classifyAlphaTest(S(22u), color.a, S(2u));
        if ((writeMask & 3u) != 0u)
            blendPixel(color, writeMask, raw);
    }
    if (raw != before)
        storeField(gFrameWord, gFrameShift, gFrameMask, raw);
}
)GLSL";
}
