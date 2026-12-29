#include "gs_gpu_pipeline.h"
#include "gs_gpu_sprite_layers.h"

#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

namespace gsgpu
{
    namespace
    {
        // ---- helpers mirrored from gs_cpu_backend.cpp ----

        uint8_t clampU8(int v)
        {
            return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
        }

        float fabsQ(float q)
        {
            return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
        }

        constexpr float kColorEps = 1.0f / 64.0f;

        uint32_t Rgba5551ToRgba8888(uint16_t c)
        {
            const uint32_t r = ((c >> 0) & 0x1Fu) << 3;
            const uint32_t g = ((c >> 5) & 0x1Fu) << 3;
            const uint32_t b = ((c >> 10) & 0x1Fu) << 3;
            const uint32_t a = ((c >> 15) & 0x01u) << 7;
            return r | (g << 8) | (b << 16) | (a << 24);
        }

        uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
        {
            if (psm == GS_PSM_CT32)
                return texel;
            const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
            const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
            const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
            const bool rgbZero = r == 0u && g == 0u && b == 0u;
            uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);
            switch (psm)
            {
            case GS_PSM_CT24:
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
                break;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
                if ((a & 0x80u) != 0u)
                    a = texa.ta1;
                else
                    a = (texa.aem && rgbZero) ? 0u : texa.ta0;
                break;
            default:
                break;
            }
            return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
        }

        bool isFourBitIndexedPsm(uint8_t psm)
        {
            return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
        }

        bool isEightBitIndexedPsm(uint8_t psm)
        {
            return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
        }

        uint32_t lookupClut(const GSDrawState &state, const uint16_t clut[512], uint8_t index, uint8_t cpsm, uint8_t csm,
                            uint8_t csa, uint8_t sourcePsm)
        {
            const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
            const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
            const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
            const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm) ? (static_cast<uint32_t>(index) & 0x0Fu)
                                                                         : static_cast<uint32_t>(index);
            uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
            if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
            {
                const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
                clutIndex = block + (sourceIndex & 0x0Fu);
            }
            switch (cpsm)
            {
            case GS_PSM_CT32:
            {
                const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
                return applyTexa(state.texa, cpsm, raw);
            }
            case GS_PSM_CT24:
            {
                const uint32_t raw = static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u);
                return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
            }
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
                return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(clut[clutIndex]));
            default:
                break;
            }
            return 0xFFFF00FFu;
        }

        // ---- page masks ----

        void psmPageShift(uint32_t psm, uint32_t &widthShift, uint32_t &heightShift)
        {
            switch (psm)
            {
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                widthShift = 6u;
                heightShift = 6u;
                break;
            case GS_PSM_T8:
                widthShift = 7u;
                heightShift = 6u;
                break;
            case GS_PSM_T4:
                widthShift = 7u;
                heightShift = 7u;
                break;
            default:
                widthShift = 6u;
                heightShift = 5u;
                break;
            }
        }

        void setPage(uint64_t pages[8], uint64_t page)
        {
            const uint32_t p = static_cast<uint32_t>(page % 512u);
            pages[p >> 6] |= 1ull << (p & 63u);
        }

        // Marks every page a buffer touches for pixels in [x0, x1] x [y0, y1]. A base block that is not page
        // aligned spills its blocks into the following page, so that page is marked too.
        void markPages(uint64_t pages[8], uint32_t baseBlock, uint32_t bw, uint32_t psm, int x0, int y0, int x1, int y1)
        {
            if (x1 < x0 || y1 < y0)
                return;
            x0 = std::max(x0, 0);
            y0 = std::max(y0, 0);
            if (x1 < 0 || y1 < 0)
                return;
            uint32_t ws = 6u, hs = 5u;
            psmPageShift(psm, ws, hs);
            const uint64_t stride = (static_cast<uint64_t>(bw) * 64u) >> ws;
            const uint32_t c0 = static_cast<uint32_t>(x0) >> ws, c1 = static_cast<uint32_t>(x1) >> ws;
            const uint32_t r0 = static_cast<uint32_t>(y0) >> hs, r1 = static_cast<uint32_t>(y1) >> hs;
            const bool spill = (baseBlock % 32u) != 0u;
            if (static_cast<uint64_t>(c1 - c0 + 1u) * (r1 - r0 + 1u) > 4096u)
            {
                for (int i = 0; i < 8; ++i)
                    pages[i] = ~0ull;
                return;
            }
            for (uint32_t r = r0; r <= r1; ++r)
            {
                for (uint32_t c = c0; c <= c1; ++c)
                {
                    const uint64_t page = baseBlock / 32u + r * stride + c;
                    setPage(pages, page);
                    if (spill)
                        setPage(pages, page + 1u);
                }
            }
        }

        // Scissored pixel bounding box of a primitive, as the CPU rasterizer would visit it.
        bool primitiveBounds(const GSPrimitiveBatch &batch, int &bx0, int &by0, int &bx1, int &by1)
        {
            const GSDrawState &state = batch.state;
            const auto &ctx = state.context;
            const int ofx = ctx.xyoffset.ofx >> 4;
            const int ofy = ctx.xyoffset.ofy >> 4;
            const int sx0 = ctx.scissor.x0, sx1 = ctx.scissor.x1, sy0 = ctx.scissor.y0, sy1 = ctx.scissor.y1;
            const GSVertex *v = batch.vertices.data();
            int x0, y0, x1, y1;
            switch (state.prim.type)
            {
            case GS_PRIM_TRIANGLE:
            case GS_PRIM_TRISTRIP:
            case GS_PRIM_TRIFAN:
            {
                if (batch.vertexCount < 3)
                    return false;
                float mnx = v[0].x, mxx = v[0].x, mny = v[0].y, mxy = v[0].y;
                for (int i = 1; i < 3; ++i)
                {
                    mnx = std::min(mnx, v[i].x);
                    mxx = std::max(mxx, v[i].x);
                    mny = std::min(mny, v[i].y);
                    mxy = std::max(mxy, v[i].y);
                }
                x0 = static_cast<int>(std::floor(mnx - static_cast<float>(ofx)));
                x1 = static_cast<int>(std::ceil(mxx - static_cast<float>(ofx)));
                y0 = static_cast<int>(std::floor(mny - static_cast<float>(ofy)));
                y1 = static_cast<int>(std::ceil(mxy - static_cast<float>(ofy)));
                break;
            }
            case GS_PRIM_SPRITE:
            {
                if (batch.vertexCount < 2)
                    return false;
                x0 = static_cast<int>(v[0].x) - ofx;
                y0 = static_cast<int>(v[0].y) - ofy;
                x1 = static_cast<int>(v[1].x) - ofx;
                y1 = static_cast<int>(v[1].y) - ofy;
                if (x0 > x1)
                    std::swap(x0, x1);
                if (y0 > y1)
                    std::swap(y0, y1);
                x1 = x0 + std::max(1, x1 - x0) - 1;
                y1 = y0 + std::max(1, y1 - y0) - 1;
                break;
            }
            case GS_PRIM_LINE:
            case GS_PRIM_LINESTRIP:
            {
                if (batch.vertexCount < 2)
                    return false;
                const int ax = static_cast<int>(v[0].x) - ofx, ay = static_cast<int>(v[0].y) - ofy;
                const int bx = static_cast<int>(v[1].x) - ofx, by = static_cast<int>(v[1].y) - ofy;
                x0 = std::min(ax, bx);
                x1 = std::max(ax, bx);
                y0 = std::min(ay, by);
                y1 = std::max(ay, by);
                break;
            }
            case GS_PRIM_POINT:
                if (batch.vertexCount < 1)
                    return false;
                x0 = x1 = static_cast<int>(v[0].x) - ofx;
                y0 = y1 = static_cast<int>(v[0].y) - ofy;
                break;
            default:
                return false;
            }
            if (x1 < sx0 || x0 > sx1 || y1 < sy0 || y0 > sy1)
                return false;
            bx0 = std::max(x0, sx0);
            by0 = std::max(y0, sy0);
            bx1 = std::min(x1, sx1);
            by1 = std::min(y1, sy1);
            return true;
        }

        // ---- vertex emission ----

        uint32_t packState(uint32_t stateIndex, uint32_t mode)
        {
            return (stateIndex & kStateIndexMask) | (mode << 28);
        }

        uint32_t truncateZ(double z)
        {
            if (!(z > 0.0))
                return 0u;
            if (z >= 4294967295.0)
                return 0xFFFFFFFFu;
            return static_cast<uint32_t>(z);
        }

        void emitPixel(std::vector<GpuVertex> &out, uint32_t state, int x, int y, uint32_t z, uint8_t r, uint8_t g, uint8_t b,
                       uint8_t a, uint8_t fog)
        {
            GpuVertex base{};
            base.r = r;
            base.g = g;
            base.b = b;
            base.a = a;
            base.fog = fog;
            base.state = state;
            base.pad[0] = z;
            const float fx0 = static_cast<float>(x), fy0 = static_cast<float>(y);
            const float fx1 = fx0 + 1.0f, fy1 = fy0 + 1.0f;
            const float corners[6][2] = {{fx0, fy0}, {fx1, fy0}, {fx0, fy1}, {fx1, fy0}, {fx1, fy1}, {fx0, fy1}};
            for (const auto &c : corners)
            {
                GpuVertex vtx = base;
                vtx.x = c[0];
                vtx.y = c[1];
                out.push_back(vtx);
            }
        }

        // Texel rectangle of an opaque cut-out triangle (alpha test, no blending), for the shader's edge test.
        void cutoutBounds(const GSDrawState &state, const GSVertex *const vs[3], uint32_t bounds[2])
        {
            const uint64_t test = state.context.test;
            const uint32_t atst = static_cast<uint32_t>(test >> 1u) & 7u;
            if (!state.prim.tme || state.prim.abe || (test & 1u) == 0u || (atst != 5u && atst != 6u) || ((test >> 12u) & 3u) != 0u)
                return;
            double lo[2], hi[2];
            for (int i = 0; i < 3; ++i)
            {
                const GSVertex &v = *vs[i];
                double uv[2];
                if (state.prim.fst)
                {
                    uv[0] = v.u / 16.0;
                    uv[1] = v.v / 16.0;
                }
                else
                {
                    if (std::fabs(v.q) < 1.0e-8f)
                        return;
                    uv[0] = static_cast<double>(v.s) / v.q * state.textureWidth;
                    uv[1] = static_cast<double>(v.t) / v.q * state.textureHeight;
                }
                for (int k = 0; k < 2; ++k)
                {
                    lo[k] = i == 0 ? uv[k] : std::min(lo[k], uv[k]);
                    hi[k] = i == 0 ? uv[k] : std::max(hi[k], uv[k]);
                }
            }
            for (int k = 0; k < 2; ++k)
                if (!(lo[k] > -4000.0 && hi[k] < 4000.0))
                    return;
            for (int k = 0; k < 2; ++k)
            {
                // Rounded to the nearest 1/8: borders in shared sheets are whole texels.
                const auto a = static_cast<int16_t>(std::lround(lo[k] * 8.0)), b = static_cast<int16_t>(std::lround(hi[k] * 8.0));
                bounds[k] = static_cast<uint16_t>(a) | (static_cast<uint32_t>(static_cast<uint16_t>(b)) << 16u);
            }
        }

        bool emitTriangle(const GSPrimitiveBatch &batch, uint32_t stateIndex, std::vector<GpuVertex> &out)
        {
            const GSDrawState &state = batch.state;
            const auto &ctx = state.context;
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const GSVertex &v2 = batch.vertices[2];
            const int ofx = ctx.xyoffset.ofx >> 4;
            const int ofy = ctx.xyoffset.ofy >> 4;
            const float fx[3] = {v0.x - static_cast<float>(ofx), v1.x - static_cast<float>(ofx), v2.x - static_cast<float>(ofx)};
            const float fy[3] = {v0.y - static_cast<float>(ofy), v1.y - static_cast<float>(ofy), v2.y - static_cast<float>(ofy)};

            const float denom = (fy[1] - fy[2]) * (fx[0] - fx[2]) + (fx[2] - fx[1]) * (fy[0] - fy[2]);
            if (std::fabs(denom) < 0.001f)
                return false;

            // Z relative to an integer base keeps Z24/Z32 precision through float interpolation:
            // result = base + floor(delta + 0.5) == (u32)(z + 0.5) as in DrawTriangle.
            const double zBaseD = std::floor(v2.z);
            const uint32_t zBase = truncateZ(zBaseD);
            const double zBaseExact = static_cast<double>(zBase);

            const GSVertex *vs[3] = {&v0, &v1, &v2};
            const bool iip = state.prim.iip;
            float attr[3][12];
            for (int i = 0; i < 3; ++i)
            {
                const GSVertex &v = *vs[i];
                const GSVertex &c = iip ? v : v2;
                attr[i][0] = static_cast<float>(v.z - zBaseExact);
                attr[i][1] = v.q;
                attr[i][2] = c.r;
                attr[i][3] = c.g;
                attr[i][4] = c.b;
                attr[i][5] = c.a;
                attr[i][6] = v.s;
                attr[i][7] = v.t;
                attr[i][8] = v.u;
                attr[i][9] = v.v;
                attr[i][10] = v.fog;
                attr[i][11] = 0.0f;
            }

            // The exact GS vertices: the GPU then gives every pixel on an edge shared by two triangles to one
            // of them, like the GS. Growing the triangles blended those pixels twice (dotted lines in skies).
            const uint32_t packed = packState(stateIndex, kModeTriangle);
            uint32_t bounds[2] = {0u, 0u};
            cutoutBounds(state, vs, bounds);
            for (int i = 0; i < 3; ++i)
            {
                const float *a = attr[i];
                GpuVertex vtx{};
                vtx.x = fx[i];
                vtx.y = fy[i];
                vtx.z = a[0];
                vtx.q = a[1];
                vtx.r = a[2];
                vtx.g = a[3];
                vtx.b = a[4];
                vtx.a = a[5];
                vtx.s = a[6];
                vtx.t = a[7];
                vtx.u = a[8];
                vtx.v = a[9];
                vtx.fog = a[10];
                vtx.state = packed;
                vtx.pad[0] = zBase;
                vtx.pad[1] = 0u;
                vtx.bounds[0] = bounds[0];
                vtx.bounds[1] = bounds[1];
                out.push_back(vtx);
            }
            return true;
        }

        bool emitSprite(const GSPrimitiveBatch &batch, uint32_t stateIndex, std::vector<GpuVertex> &out)
        {
            const GSDrawState &state = batch.state;
            const auto &ctx = state.context;
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const int ofx = ctx.xyoffset.ofx >> 4;
            const int ofy = ctx.xyoffset.ofy >> 4;
            int x0 = static_cast<int>(v0.x) - ofx;
            int y0 = static_cast<int>(v0.y) - ofy;
            int x1 = static_cast<int>(v1.x) - ofx;
            int y1 = static_cast<int>(v1.y) - ofy;
            if (x0 > x1)
                std::swap(x0, x1);
            if (y0 > y1)
                std::swap(y0, y1);
            const int spanX = std::max(1, x1 - x0);
            const int spanY = std::max(1, y1 - y0);
            const int ux1 = x0 + spanX - 1;
            const int uy1 = y0 + spanY - 1;
            if (ux1 < ctx.scissor.x0 || x0 > ctx.scissor.x1 || uy1 < ctx.scissor.y0 || y0 > ctx.scissor.y1)
                return false;
            const int drawX0 = std::clamp(x0, static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.x1));
            const int drawY0 = std::clamp(y0, static_cast<int>(ctx.scissor.y0), static_cast<int>(ctx.scissor.y1));
            const int drawX1 = std::clamp(ux1, static_cast<int>(ctx.scissor.x0), static_cast<int>(ctx.scissor.x1));
            const int drawY1 = std::clamp(uy1, static_cast<int>(ctx.scissor.y0), static_cast<int>(ctx.scissor.y1));

            float u0f = 0.0f, v0f = 0.0f, u1f = 0.0f, v1f = 0.0f;
            if (state.prim.tme)
            {
                const float texW = static_cast<float>(state.textureWidth);
                const float texH = static_cast<float>(state.textureHeight);
                if (state.prim.fst)
                {
                    u0f = static_cast<float>(v0.u >> 4);
                    v0f = static_cast<float>(v0.v >> 4);
                    u1f = static_cast<float>(v1.u >> 4);
                    v1f = static_cast<float>(v1.v >> 4);
                }
                else
                {
                    const float q0 = fabsQ(v0.q);
                    const float q1 = fabsQ(v1.q);
                    u0f = (v0.s / q0) * texW;
                    v0f = (v0.t / q0) * texH;
                    u1f = (v1.s / q1) * texW;
                    v1f = (v1.t / q1) * texH;
                }
            }

            // Texture coordinates come from the flat origin/span in the shader, so the quad can be the
            // scissored rectangle.
            GpuVertex base{};
            base.z = static_cast<float>(x0);
            base.q = static_cast<float>(y0);
            base.r = v1.r;
            base.g = v1.g;
            base.b = v1.b;
            base.a = v1.a;
            base.s = u0f;
            base.t = v0f;
            base.u = u1f;
            base.v = v1f;
            base.fog = v1.fog;
            base.state = packState(stateIndex, kModeSprite);
            base.pad[0] = static_cast<uint32_t>(v1.z); // DrawSprite: u32 z1 = static_cast<u32>(v1.z)
            base.pad[1] = static_cast<uint32_t>(spanX & 0xFFFF) | (static_cast<uint32_t>(spanY & 0xFFFF) << 16);
            const float fx0 = static_cast<float>(drawX0), fy0 = static_cast<float>(drawY0);
            const float fx1 = static_cast<float>(drawX1 + 1), fy1 = static_cast<float>(drawY1 + 1);
            const float corners[6][2] = {{fx0, fy0}, {fx1, fy0}, {fx0, fy1}, {fx1, fy0}, {fx1, fy1}, {fx0, fy1}};
            for (const auto &c : corners)
            {
                GpuVertex vtx = base;
                vtx.x = c[0];
                vtx.y = c[1];
                out.push_back(vtx);
            }
            return true;
        }

        bool insideScissor(const GSDrawState &state, int x, int y)
        {
            const auto &s = state.context.scissor;
            return x >= s.x0 && x <= s.x1 && y >= s.y0 && y <= s.y1;
        }

        bool emitLine(const GSPrimitiveBatch &batch, uint32_t stateIndex, std::vector<GpuVertex> &out)
        {
            const GSDrawState &state = batch.state;
            const auto &ctx = state.context;
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const int ofx = ctx.xyoffset.ofx >> 4;
            const int ofy = ctx.xyoffset.ofy >> 4;
            int x0 = static_cast<int>(v0.x) - ofx;
            int y0 = static_cast<int>(v0.y) - ofy;
            const int x1 = static_cast<int>(v1.x) - ofx;
            const int y1 = static_cast<int>(v1.y) - ofy;
            const int dx = std::abs(x1 - x0);
            const int dy = -std::abs(y1 - y0);
            const int sx = (x0 < x1) ? 1 : -1;
            const int sy = (y0 < y1) ? 1 : -1;
            int err = dx + dy;
            int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
            if (totalSteps == 0)
                totalSteps = 1;
            int step = 0;
            const uint32_t packed = packState(stateIndex, kModePixel);
            bool any = false;
            for (;;)
            {
                if (insideScissor(state, x0, y0))
                {
                    // Same arithmetic as DrawLine.
                    const float t = static_cast<float>(step) / static_cast<float>(totalSteps);
                    uint8_t r, g, b, a;
                    if (state.prim.iip)
                    {
                        r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t + kColorEps));
                        g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t + kColorEps));
                        b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t + kColorEps));
                        a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t + kColorEps));
                    }
                    else
                    {
                        r = v1.r;
                        g = v1.g;
                        b = v1.b;
                        a = v1.a;
                    }
                    const double z = (v0.z + (v1.z - v0.z) * t);
                    const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t + kColorEps));
                    emitPixel(out, packed, x0, y0, truncateZ(z), r, g, b, a, fog);
                    any = true;
                }
                if (x0 == x1 && y0 == y1)
                    break;
                const int e2 = 2 * err;
                if (e2 >= dy)
                {
                    err += dy;
                    x0 += sx;
                }
                if (e2 <= dx)
                {
                    err += dx;
                    y0 += sy;
                }
                ++step;
            }
            return any;
        }

        // ---- shader text ----

        constexpr uint8_t kBlockTableZ32[4][8] = {
            {24, 25, 28, 29, 8, 9, 12, 13},
            {26, 27, 30, 31, 10, 11, 14, 15},
            {16, 17, 20, 21, 0, 1, 4, 5},
            {18, 19, 22, 23, 2, 3, 6, 7},
        };

        template <typename Get>
        std::string glslTable(const char *name, int count, Get &&get)
        {
            std::string s = "const uint ";
            s += name;
            s += "[" + std::to_string(count) + "] = uint[" + std::to_string(count) + "](";
            for (int i = 0; i < count; ++i)
            {
                if (i)
                    s += (i % 32 == 0) ? ",\n    " : ",";
                s += std::to_string(get(i)) + "u";
            }
            s += ");\n";
            return s;
        }

        std::string buildTables()
        {
            std::string s;
            // Block tables of the 8 layouts, 32 entries each, indexed [by * blockWidth + bx]:
            // 0 C32, 1 Z32, 2 C16, 3 C16S, 4 Z16, 5 Z16S, 6 P8, 7 P4.
            s += glslTable("BLOCK_TABLE", 256, [](int i) -> uint32_t
                           {
                               const int cls = i / 32, n = i % 32;
                               switch (cls)
                               {
                               case 0: return GSPSMCT32::blockTable32[n / 8][n % 8];
                               case 1: return kBlockTableZ32[n / 8][n % 8];
                               case 2: return GSPSMCT16::blockTable16[n / 4][n % 4];
                               case 3: return GSPSMCT16::blockTable16S[n / 4][n % 4];
                               case 4: return GSPSMCT16::blockTableZ16[n / 4][n % 4];
                               case 5: return GSPSMCT16::blockTableZ16S[n / 4][n % 4];
                               case 6: return GSPSMT8::blockTable8[n / 8][n % 8];
                               default: return GSPSMT4::blockTable4[n / 4][n % 4];
                               } });
            // Column tables in pixels within a block, indexed [cy * columnWidth + cx].
            s += glslTable("COL32", 64, [](int i) -> uint32_t { return GSPSMCT32::columnTable32[i / 8][i % 8]; });
            s += glslTable("COL16", 128, [](int i) -> uint32_t
                           {
                               const int y = i / 16, x = i % 16;
                               return GSPSMCT16::columnTable16[y & 1][x] + static_cast<uint32_t>(y >> 1) * 32u; });
            s += glslTable("COL8", 256, [](int i) -> uint32_t { return GSPSMT8::columnTable8[i / 16][i % 16]; });
            s += glslTable("COL4", 512, [](int i) -> uint32_t { return GSPSMT4::columnTable4[i / 32][i % 32]; });
            return s;
        }

        const char *kVertexShader = R"GLSL(#version 450 core
#extension GL_ARB_shader_viewport_layer_array : enable
// GS window pixel coordinates -> clip space of the 2048x2048 viewport, so window coordinate == GS pixel
// coordinate and GL fragment centres (x + 0.5) are where DrawTriangle samples.
layout(location = 0) in vec4 aPos;
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec4 aTex;
layout(location = 3) in float aFog;
layout(location = 4) in uint aState;
layout(location = 5) in uvec2 aExtra;
layout(location = 6) in uvec2 aBounds;
flat out uvec2 vBounds;

noperspective out vec2 vZQ;
noperspective out vec4 vColor;
noperspective out vec4 vTex;
noperspective out float vFog;
flat out vec2 vOrigin;
flat out vec4 vColorFlat;
flat out vec4 vTexFlat;
flat out float vFogFlat;
flat out uint vState;
flat out uvec2 vExtra;
flat out uint vPlane;
flat out vec2 vJitter;
flat out ivec2 vTile;
out float gl_ClipDistance[4];

// Multi-plane rendering for high resolutions: instance i renders the whole GS emulation into its own
// copy of GS memory (plane i) with the geometry moved by a sub-pixel jitter, into its own 2048x2048
// tile of the framebuffer. Plane 0 is unjittered and stays the exact native image.
uniform int uGrid;    // jitter grid N (planes = N*N)
uniform int uCols;    // tiles per framebuffer row
uniform vec2 uHalf;   // framebuffer size / 2
layout(std430, binding = 1) readonly buffer States { uint stateWords[]; };

void main()
{
    int plane = gl_InstanceID;
    vec2 jitter = vec2(float(plane % uGrid), float(plane / uGrid)) / float(uGrid);
    ivec2 tile = ivec2((plane % uCols) * 2048, (plane / uCols) * 2048);
    vec2 p = aPos.xy - jitter;
    // Up to 16 planes, each plane has its own hardware scissor rectangle (IssueDraw) and the clip planes
    // below stay disabled: they cut every triangle on its own, so two triangles sharing an edge got
    // slightly different vertices on it and left a dotted line of gaps and double-blended pixels (skies).
    // Clip to the GS scissor (inclusive pixels x0..x1, y0..y1; a fragment's centre is x + 0.5), so
    // geometry reaching past it never makes fragments the fragment shader only throws away: the
    // game's full-screen triangles otherwise rasterise the whole 2048x2048 tile of every plane.
    uint stateBase = (aState & 0x0FFFFFFFu) * 32u;
    uint scissorX = stateWords[stateBase + 7u], scissorY = stateWords[stateBase + 8u];
#ifdef GL_ARB_shader_viewport_layer_array
    gl_ViewportIndex = plane % 16;
#endif
    gl_ClipDistance[0] = p.x - float(scissorX & 0xFFFFu);
    gl_ClipDistance[1] = min(float(scissorX >> 16u) + 1.0, 2048.0) - p.x;
    gl_ClipDistance[2] = p.y - float(scissorY & 0xFFFFu);
    gl_ClipDistance[3] = min(float(scissorY >> 16u) + 1.0, 2048.0) - p.y;
    gl_Position = vec4((p + vec2(tile)) / uHalf - 1.0, 0.0, 1.0);
    vPlane = uint(plane);
    vJitter = jitter;
    vTile = tile;
    vZQ = aPos.zw;
    vColor = aColor;
    vTex = aTex;
    vFog = aFog;
    vOrigin = aPos.zw;
    vColorFlat = aColor;
    vTexFlat = aTex;
    vFogFlat = aFog;
    vState = aState;
    vExtra = aExtra;
    vBounds = aBounds;
}
)GLSL";

        const char *kFragmentHead = R"GLSL(#version 450 core
)GLSL";
        const char *kFragmentInterlock = R"GLSL(#extension GL_ARB_fragment_shader_interlock : require
layout(pixel_interlock_ordered) in;
)GLSL";
        const char *kFragmentInputs = R"GLSL(
layout(std430, binding = 0) coherent buffer Vram { uint vram[]; };
// The same buffer for texture reads, which may use the GPU's caches: a draw call never samples what it
// writes (Submit splits those), and a barrier follows every draw.
layout(std430, binding = 5) readonly restrict buffer VramTexels { uint vramTexels[]; };
#define TEXEL_WORDS vramTexels
#define DECODED_TEXELS
layout(std430, binding = 1) readonly buffer States { uint stateWords[]; };
layout(std430, binding = 2) readonly buffer Cluts { uint clut[]; };
// 1 when no state of this draw call can lower a stored depth (no ZTST ALWAYS with depth writes, no
// frame drawn over a depth buffer): depth then only rises, so a depth value read before the interlock
// is a lower bound and a fragment failing against it fails for certain.
uniform uint uEarlyDepth;

noperspective in vec2 vZQ;
noperspective in vec4 vColor;
noperspective in vec4 vTex;
noperspective in float vFog;
flat in vec2 vOrigin;
flat in vec4 vColorFlat;
flat in vec4 vTexFlat;
flat in float vFogFlat;
flat in uint vState;
flat in uvec2 vExtra;
flat in uvec2 vBounds;
flat in uint vPlane;
flat in vec2 vJitter;
flat in ivec2 vTile;

const uint MODE_TRIANGLE = 0u;
const uint MODE_SPRITE = 1u;
const uint MODE_PIXEL = 2u;
const float kColorEps = 1.0 / 64.0;
)GLSL";

        const char *kFragmentBody1 = R"GLSL(
uint gBase;
// Which copy of GS memory (multi-plane rendering) this invocation works on.
uint gPlane = 0u;
const uint kPlaneWords = 1048576u;
uint S(uint i) { return stateWords[gBase + i]; }

int clampU8(int v) { return clamp(v, 0, 255); }

// GSMem::PixelStorageTraits per format: layout class, unpacked bits, bit offset, field bits, packed bytes.
bool psmLayout(uint psm, out uint cls, out uint ubits, out uint boff, out uint fbits, out uint bytes)
{
    cls = 0u; ubits = 32u; boff = 0u; fbits = 32u; bytes = 4u;
    switch (psm & 0x3Fu)
    {
    case 0u:  return true;                                              // CT32
    case 1u:  fbits = 24u; return true;                                 // CT24
    case 2u:  cls = 2u; ubits = 16u; fbits = 16u; bytes = 2u; return true; // CT16
    case 10u: cls = 3u; ubits = 16u; fbits = 16u; bytes = 2u; return true; // CT16S
    case 19u: cls = 6u; ubits = 8u; fbits = 8u; bytes = 1u; return true;   // T8
    case 20u: cls = 7u; ubits = 4u; fbits = 4u; bytes = 1u; return true;   // T4
    case 27u: boff = 24u; fbits = 8u; bytes = 1u; return true;          // T8H
    case 36u: boff = 24u; fbits = 4u; bytes = 1u; return true;          // T4HL
    case 44u: boff = 28u; fbits = 4u; bytes = 1u; return true;          // T4HH
    case 48u: cls = 1u; return true;                                    // Z32
    case 49u: cls = 1u; fbits = 24u; return true;                       // Z24
    case 50u: cls = 4u; ubits = 16u; fbits = 16u; bytes = 2u; return true; // Z16
    case 58u: cls = 5u; ubits = 16u; fbits = 16u; bytes = 2u; return true; // Z16S
    }
    return false;
}

// PixelStorageTraits::Address: page * pixelsPerPage + (block % 32 + blockId) * pixelsPerBlock + columnId.
uint pixelAddress(uint cls, uint bp, uint bw, uint x, uint y)
{
    // Every size is a power of two, kept as its log2: dividing by variables cost more than the texel reads.
    uint pw, ph, cw, ch, ppb, col; // page, column block and block size
    if (cls <= 1u)      { pw = 6u; ph = 5u; cw = 3u; ch = 3u; ppb = 6u; }
    else if (cls <= 5u) { pw = 6u; ph = 6u; cw = 4u; ch = 3u; ppb = 7u; }
    else if (cls == 6u) { pw = 7u; ph = 6u; cw = 4u; ch = 4u; ppb = 8u; }
    else                { pw = 7u; ph = 7u; cw = 5u; ch = 4u; ppb = 9u; }
    uint bwid = pw - cw;                     // blocks per page row (log2)
    uint inX = x & ((1u << pw) - 1u), inY = y & ((1u << ph) - 1u);
    uint page = (bp >> 5u) + (y >> ph) * ((bw << 6u) >> pw) + (x >> pw);
    uint blk = BLOCK_TABLE[(cls << 5u) + ((inY >> ch) << bwid) + (inX >> cw)];
    uint cx = x & ((1u << cw) - 1u);
    uint cy = y & ((1u << ch) - 1u);
    if (cls <= 1u)      col = COL32[(cy << 3u) + cx];
    else if (cls <= 5u) col = COL16[(cy << 4u) + cx];
    else if (cls == 6u) col = COL8[(cy << 4u) + cx];
    else                col = COL4[(cy << 5u) + cx];
    return (page << (ppb + 5u)) + (((bp & 31u) + blk) << ppb) + col;
}

bool locatePixel(uint psm, uint bp, uint bw, uint x, uint y, out uint word, out uint shift, out uint mask)
{
    uint cls, ubits, boff, fbits, bytes;
    word = 0u; shift = 0u; mask = 0u;
    if (!psmLayout(psm, cls, ubits, boff, fbits, bytes))
        return false;
    uint bits = pixelAddress(cls, bp, bw, x, y) * ubits + boff;
    uint byteAddr = (bits >> 3u) & (0x3FFFFFu & ~(bytes - 1u));
    word = byteAddr >> 2u;
    shift = (byteAddr & 3u) * 8u + (bits & 7u);
    mask = (fbits == 32u) ? 0xFFFFFFFFu : ((1u << fbits) - 1u);
    return true;
}

// Unsupported formats read 0 and ignore writes (ReadNull / WriteNull / FetchNothing).
uint readPixel(uint psm, uint bp, uint bw, uint x, uint y)
{
    uint word, shift, mask;
    if (!locatePixel(psm, bp, bw, x, y, word, shift, mask))
        return 0u;
    return (vram[gPlane * kPlaneWords + word] >> shift) & mask;
}

// Formats narrower than a word change only their own bits with one atomic, so pixels sharing the word
// (16/8/4-bit formats, the top byte of 24-bit ones) are never clobbered from another interlock region.
void writePixel(uint psm, uint bp, uint bw, uint x, uint y, uint value)
{
    uint word, shift, mask;
    if (!locatePixel(psm, bp, bw, x, y, word, shift, mask))
        return;
    if (mask == 0xFFFFFFFFu)
    {
        vram[gPlane * kPlaneWords + word] = value;
        return;
    }
    uint current = (vram[gPlane * kPlaneWords + word] >> shift) & mask;
    uint diff = (current ^ value) & mask;
    if (diff != 0u)
        atomicXor(vram[gPlane * kPlaneWords + word], diff << shift);
}

uint rgba5551ToRgba8888(uint c)
{
    uint r = ((c >> 0u) & 0x1Fu) << 3u;
    uint g = ((c >> 5u) & 0x1Fu) << 3u;
    uint b = ((c >> 10u) & 0x1Fu) << 3u;
    uint a = ((c >> 15u) & 0x01u) << 7u;
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

uint rgba8888ToRgba5551(uint c)
{
    uint r = ((c >> 0u) & 0xFFu) >> 3u;
    uint g = ((c >> 8u) & 0xFFu) >> 3u;
    uint b = ((c >> 16u) & 0xFFu) >> 3u;
    uint a = ((c >> 24u) & 0xFFu) >> 7u;
    return r | (g << 5u) | (b << 10u) | (a << 15u);
}

bool isPsm16(uint psm) { return psm == 2u || psm == 10u || psm == 50u || psm == 58u; }

uint applyTexa(uint psm, uint texel)
{
    if (psm == 0u)
        return texel;
    uint texa = S(19u);
    uint ta0 = texa & 0xFFu;
    bool aem = ((texa >> 8u) & 1u) != 0u;
    uint ta1 = (texa >> 16u) & 0xFFu;
    bool rgbZero = (texel & 0x00FFFFFFu) == 0u;
    uint a = texel >> 24u;
    if (psm == 1u)
        a = (aem && rgbZero) ? 0u : ta0;
    else if (psm == 2u || psm == 10u)
        a = ((a & 0x80u) != 0u) ? ta1 : ((aem && rgbZero) ? 0u : ta0);
    return (texel & 0x00FFFFFFu) | (a << 24u);
}

bool isIndexedPsm(uint psm) { return psm == 19u || psm == 20u || psm == 27u || psm == 36u || psm == 44u; }

// SampleTexel + ConvertTexel.
uint gTexBp = 0u, gTexBw = 0u;
bool gBaseLevel = true;
#ifdef DECODED_TEXELS
layout(std430, binding = 10) readonly restrict buffer Decoded { uint decodedTexels[]; }; // gs_gpu_texture_cache.h
#endif
#ifndef TEXEL_WORDS
#define TEXEL_WORDS vram
#endif
uint fetchTexel(int u, int v)
{
#ifdef DECODED_TEXELS
    uint decoded = S(18u) >> 12u;
    if (decoded != 0u && gBaseLevel)
        return decodedTexels[(decoded - 1u) * 64u + uint(v) * (S(13u) & 0xFFFFu) + uint(u)];
#endif
    uint psm = S(11u);
    uint word, shift, mask;
    uint raw = 0u;
    if (locatePixel(psm, gTexBp, gTexBw, uint(u), uint(v), word, shift, mask))
        raw = (TEXEL_WORDS[gPlane * kPlaneWords + word] >> shift) & mask;
    if (isIndexedPsm(psm))
        return clut[S(31u) * 256u + (raw & 0xFFu)];
    switch (psm)
    {
    case 0u: case 48u: case 1u: case 49u:
        return applyTexa(psm, raw);
    case 2u: case 10u: case 50u: case 58u:
        return applyTexa(psm, rgba5551ToRgba8888(raw));
    }
    return 0xFFFF00FFu;
}

int wrapCoord(int c, int size, uint mode, int rmin, int rmax)
{
    switch (mode & 3u)
    {
    case 0u: return int(uint(c) & uint(size - 1));
    case 1u: return clamp(c, 0, size - 1);
    case 2u: return min(max(c, rmin), rmax);
    }
    return int((uint(c) & uint(rmin)) | uint(rmax));
}

// PrepareTextureAxis: returns (c0, c1) and frac.
ivec2 prepareAxis(float coordinate, int size, uint mode, int rmin, int rmax, bool bilinear, out float frac)
{
    frac = 0.0;
    if (!bilinear)
        return ivec2(wrapCoord(int(coordinate), size, mode, rmin, rmax), 0);
    precise float sampleCoord = coordinate - 0.5;
    int c0 = int(floor(sampleCoord));
    frac = sampleCoord - float(c0);
    return ivec2(wrapCoord(c0, size, mode, rmin, rmax), wrapCoord(c0 + 1, size, mode, rmin, rmax));
}

int lerpChannel(uint c00, uint c10, uint c01, uint c11, float fx, float fy)
{
    precise float top = float(c00) + (float(c10) - float(c00)) * fx;
    precise float bottom = float(c01) + (float(c11) - float(c01)) * fx;
    precise float value = top + (bottom - top) * fy;
    // std::lround: half away from zero.
    float rounded = (value < 0.0) ? -floor(-value + 0.5) : floor(value + 0.5);
    return clampU8(int(rounded));
}

// MIPTBP1/MIPTBP2: TBPn (14 bits) and TBWn (6 bits) packed every 20 bits.
void selectMipLevel(int level)
{
    gBaseLevel = level <= 0;
    if (level <= 0) { gTexBp = S(9u); gTexBw = S(10u); return; }
    uint lo = (level <= 3) ? S(25u) : S(27u);
    uint hi = (level <= 3) ? S(26u) : S(28u);
    uint shift = uint((level - 1) % 3) * 20u;
    uint pk = (shift == 0u) ? lo : (shift == 20u) ? ((lo >> 20u) | (hi << 12u)) : (hi >> 8u);
    gTexBp = pk & 0x3FFFu;
    gTexBw = (pk >> 14u) & 0x3Fu;
}

uint sampleTextureAxes(ivec2 u, ivec2 v, float fx, float fy, bool bilinear)
{
    if (!bilinear)
        return fetchTexel(u.x, v.x);
    uint c00 = fetchTexel(u.x, v.x);
    uint c10 = fetchTexel(u.y, v.x);
    uint c01 = fetchTexel(u.x, v.y);
    uint c11 = fetchTexel(u.y, v.y);
    uint result = 0u;
    for (uint sh = 0u; sh < 32u; sh += 8u)
    {
        int c = lerpChannel((c00 >> sh) & 0xFFu, (c10 >> sh) & 0xFFu, (c01 >> sh) & 0xFFu, (c11 >> sh) & 0xFFu, fx, fy);
        result |= uint(c) << sh;
    }
    return result;
}
)GLSL";

        const char *kFragmentBody2 = R"GLSL(
// combineTexture (TFX / TCC).
ivec4 combineTexture(ivec4 vc, uvec4 tc)
{
    uint misc = S(12u);
    bool tcc = ((misc >> 16u) & 0xFFu) != 0u;
    uint tfx = (misc >> 24u) & 0xFFu;
    ivec4 t = ivec4(tc);
    ivec4 o = ivec4(t.rgb, tcc ? t.a : vc.a);
    switch (tfx)
    {
    case 0u: // MODULATE
        o.r = clampU8((t.r * vc.r) >> 7);
        o.g = clampU8((t.g * vc.g) >> 7);
        o.b = clampU8((t.b * vc.b) >> 7);
        o.a = tcc ? clampU8((t.a * vc.a) >> 7) : vc.a;
        break;
    case 1u: // DECAL
        break;
    case 2u: // HIGHLIGHT
        o.r = clampU8(((t.r * vc.r) >> 7) + vc.a);
        o.g = clampU8(((t.g * vc.g) >> 7) + vc.a);
        o.b = clampU8(((t.b * vc.b) >> 7) + vc.a);
        o.a = tcc ? clampU8(t.a + vc.a) : vc.a;
        break;
    case 3u: // HIGHLIGHT2
        o.r = clampU8(((t.r * vc.r) >> 7) + vc.a);
        o.g = clampU8(((t.g * vc.g) >> 7) + vc.a);
        o.b = clampU8(((t.b * vc.b) >> 7) + vc.a);
        break;
    }
    return o;
}

bool passesAlphaTest(uint test, int alpha)
{
    if ((test & 1u) == 0u)
        return true;
    int aref = int((test >> 4u) & 0xFFu);
    switch ((test >> 1u) & 7u)
    {
    case 0u: return false;
    case 1u: return true;
    case 2u: return alpha < aref;
    case 3u: return alpha <= aref;
    case 4u: return alpha == aref;
    case 5u: return alpha >= aref;
    case 6u: return alpha > aref;
    }
    return alpha != aref;
}

// classifyAlphaTest: bit0 rgb, bit1 alpha, bit2 depth.
uint classifyAlphaTest(uint test, int alpha, uint framePsm)
{
    if (passesAlphaTest(test, alpha))
        return 7u;
    switch ((test >> 12u) & 3u)
    {
    case 1u: return 3u;                              // FB_ONLY
    case 2u: return 4u;                              // ZB_ONLY
    case 3u: return (framePsm == 0u) ? 1u : 3u;      // RGB_ONLY
    }
    return 0u;                                       // KEEP
}

uint clampDepthForPsm(uint zpsm, uint z)
{
    if ((zpsm & 0x2u) != 0u)
        return min(z, 0xFFFFu);
    if ((zpsm & 0xFu) == 1u)
        return min(z, 0xFFFFFFu);
    return z;
}

int pickRGB(uint sel, int cs, int cd)
{
    if (sel == 0u) return cs;
    if (sel == 1u) return cd;
    return 0;
}

// Where the frame and depth pixels live, worked out before the ordered section: it must only load, blend
// and store, because layers stacked on a pixel wait for each other there.
uint gFrameWord, gFrameShift, gFrameMask, gDepthWord, gDepthShift, gDepthMask;
// Depth fraction (1/16 units) of the surface each depth pixel holds, one word per 16 bits of GS memory. GS
// memory itself keeps the exact GS value; the fraction only decides between surfaces whose GS depths tie.
layout(std430, binding = 8) coherent buffer DepthFractions { uint depthFraction[]; };
uint gFractionIndex, gFraction;
const uint kFractionSlack = 1u; // surfaces meant to coincide still count as equal
// The GS depth test (ztst 2 GEQUAL, 3 GREATER), ties broken by the fraction.
bool passesDepth(uint ztst, uint z)
{
    uint stored = (vram[gDepthWord] >> gDepthShift) & gDepthMask;
    if (z != stored)
        return z > stored;
    return ztst == 2u && gFraction + kFractionSlack >= depthFraction[gFractionIndex];
}
void storeField(uint word, uint shift, uint mask, uint value)
{
    if (mask == 0xFFFFFFFFu)
    {
        vram[word] = value;
        return;
    }
    uint diff = ((vram[word] >> shift) ^ value) & mask;
    if (diff != 0u)
        atomicXor(vram[word], diff << shift);
}

// Whether blending needs the pixel's stored value (blendPixel's raw).
bool readsFrame(uint writeMask)
{
    uint fpsm = S(2u), test = S(22u);
    bool dateNeedsRead = ((test >> 14u) & 1u) != 0u && (fpsm == 0u || fpsm == 2u || fpsm == 10u);
    bool preserveDestinationAlpha = (writeMask & 3u) == 1u && fpsm == 0u;
    return dateNeedsRead || ((writeMask & 3u) != 0u && (S(3u) != 0u || (S(30u) & 8u) != 0u || preserveDestinationAlpha));
}

// The frame half of WritePixelFor: destination alpha test, blending and masks. raw is the stored field, and
// becomes the new one; false when the destination alpha test fails.
bool blendPixel(ivec4 c, uint writeMask, inout uint raw)
{
    uint fpsm = S(2u), fbmsk = S(3u), test = S(22u);
    bool abe = (S(30u) & 8u) != 0u;
    bool writeRgb = (writeMask & 1u) != 0u;
    bool writeAlpha = (writeMask & 2u) != 0u;
    bool framebuffer16 = isPsm16(fpsm);
    uint fbrgba = raw;
    if (framebuffer16)
        fbrgba = rgba5551ToRgba8888(raw);
    else if (fpsm == 1u)
        fbrgba |= 0x80000000u; // RGB24 blends with destination alpha 0x80

    if (((test >> 14u) & 1u) != 0u)
    {
        bool datm = ((test >> 15u) & 1u) != 0u;
        if (fpsm == 0u && (((raw >> 31u) & 1u) != 0u) != datm)
            return false;
        if ((fpsm == 2u || fpsm == 10u) && (((raw >> 15u) & 1u) != 0u) != datm)
            return false;
    }
    if (!writeRgb && !writeAlpha)
        return true;
    int r = c.r, g = c.g, b = c.b, a = c.a;
    bool pabe = S(24u) != 0u;
    if (abe && !(pabe && (a & 0x80) == 0))
    {
        int dr = int(fbrgba & 0xFFu);
        int dg = int((fbrgba >> 8u) & 0xFFu);
        int db = int((fbrgba >> 16u) & 0xFFu);
        int da = int((fbrgba >> 24u) & 0xFFu);
        uint alphaSel = S(20u);
        uint asel = alphaSel & 3u, bsel = (alphaSel >> 2u) & 3u, csel = (alphaSel >> 4u) & 3u, dsel = (alphaSel >> 6u) & 3u;
        int cAlpha = (csel == 0u) ? a : ((csel == 1u) ? da : int(S(21u) & 0xFFu));
        r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
        g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
        b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
    }
    if (writeAlpha && (S(23u) & 1u) != 0u && fpsm != 1u)
        a = a | 0x80;
    uint pixel = uint(r) | (uint(g) << 8u) | (uint(b) << 16u) | (uint(a & 0xFF) << 24u);
    if (fbmsk != 0u)
        pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
    if (writeRgb && !writeAlpha && fpsm == 0u)
        pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
    if (framebuffer16)
        pixel = rgba8888ToRgba5551(pixel);
    raw = pixel & gFrameMask;
    return true;
}

// Read-modify-write half of WritePixelFor (after scissor, fog, depth clamp and alpha test).
void writePixelRmw(uint z, ivec4 c, uint writeMask)
{
    uint test = S(22u);

    // Depth first: an occluded fragment (most of a deep stack of layers) then reads nothing else.
    uint ztst = (test >> 17u) & 3u;
    if (ztst >= 2u && uEarlyDepth != 2u)
    {
        if (!passesDepth(ztst, z))
            return;
    }
    else if (ztst == 0u)
        return;

    uint raw = readsFrame(writeMask) ? (vram[gFrameWord] >> gFrameShift) & gFrameMask : 0u;
    if (!blendPixel(c, writeMask, raw))
        return;
    if ((writeMask & 3u) != 0u)
        storeField(gFrameWord, gFrameShift, gFrameMask, raw);

    if ((writeMask & 4u) != 0u && S(6u) == 0u)
    {
        storeField(gDepthWord, gDepthShift, gDepthMask, z);
        depthFraction[gFractionIndex] = gFraction;
    }
}

vec2 spriteTexCoord(ivec2 pos, vec2 origin, uint size, vec4 tex)
{
    float texUf, texVf;
    int texW = int(S(13u) & 0xFFFFu), texH = int(S(13u) >> 16u);
    // DrawSprite: texel coordinate from the column/row centre within the unclipped rectangle.
    int originX = int(round(origin.x));
    int originY = int(round(origin.y));
    float spriteW = float(size & 0xFFFFu);
    float spriteH = float(size >> 16u);
    precise float tx = (float(pos.x - originX) + 0.5 + vJitter.x) / spriteW;
    precise float ty = (float(pos.y - originY) + 0.5 + vJitter.y) / spriteH;
    precise float su = tex.x + (tex.z - tex.x) * tx;
    precise float sv = tex.y + (tex.w - tex.y) * ty;
    if ((S(30u) & 16u) != 0u)
    {
        texUf = float(clamp(int((su * 16.0) + 0.5), 0, 0xFFFF)) / 16.0;
        texVf = float(clamp(int((sv * 16.0) + 0.5), 0, 0xFFFF)) / 16.0;
    }
    else
    {
        precise float nu = (su / float(texW)) * 1.0 * float(texW);
        precise float nv = (sv / float(texH)) * 1.0 * float(texH);
        texUf = nu;
        texVf = nv;
    }
    return vec2(texUf, texVf);
}

// The texture at (texUf, texVf) with TEX1's level of detail; q is the interpolated |Q| (1 without perspective).
uint sampleTexture(float texUf, float texVf, float q, out bool filt, out int level0)
{
    uint texSize = S(13u);
    int texW = int(texSize & 0xFFFFu);
    int texH = int(texSize >> 16u);
    uint wrap = S(14u);
    uint clampU = S(15u), clampV = S(16u);
    // TEX1: LOD = (LCM ? K : log2(1/|Q|) * 2^L + K), MXL levels, MMAG / MMIN filters.
    uint tex1Lo = S(17u);
    int mxl = int((tex1Lo >> 2u) & 7u);
    float kLod = float(int(S(18u) << 20u) >> 20) / 16.0;
    float lod = kLod;
    if ((tex1Lo & 1u) == 0u)
    {
        lod = -log2(max(q, 1.0e-30)) * float(1u << ((tex1Lo >> 19u) & 3u)) + kLod;
    }
    uint mmin = (tex1Lo >> 6u) & 7u;
    bool minify = lod > 0.0;
    filt = minify ? (mmin == 1u || mmin >= 4u) : ((tex1Lo & 32u) != 0u);
    level0 = 0;
    int level1 = 0;
    float levelFrac = 0.0;
    if (minify && mxl > 0 && mmin >= 2u)
    {
        float l = min(lod, float(mxl));
        if (mmin == 3u || mmin == 5u)
        {
            level0 = int(floor(l));
            level1 = min(level0 + 1, mxl);
            levelFrac = l - float(level0);
        }
        else
        {
            level0 = min(int(floor(l + 0.5)), mxl);
            level1 = level0;
        }
    }
    uint texel = 0u;
    for (int pass = 0; pass < 2; ++pass)
    {
        int level = (pass == 0) ? level0 : level1;
        selectMipLevel(level);
        float scale = 1.0 / float(1 << level);
        int lw = max(texW >> level, 1), lh = max(texH >> level, 1);
        float fx, fy;
        ivec2 au = prepareAxis(texUf * scale, lw, wrap & 3u, int(clampU & 0xFFFFu) >> level, int(clampU >> 16u) >> level, filt, fx);
        ivec2 av = prepareAxis(texVf * scale, lh, (wrap >> 2u) & 3u, int(clampV & 0xFFFFu) >> level, int(clampV >> 16u) >> level, filt, fy);
        uint t = sampleTextureAxes(au, av, fx, fy, filt);
        if (pass == 0)
        {
            texel = t;
            if (level1 == level0)
                break;
        }
        else
        {
            uint mixed = 0u;
            for (uint sh = 0u; sh < 32u; sh += 8u)
            {
                float a = float((texel >> sh) & 0xFFu), b = float((t >> sh) & 0xFFu);
                mixed |= uint(clamp(int(floor(a + (b - a) * levelFrac + 0.5)), 0, 255)) << sh;
            }
            texel = mixed;
        }
    }
    return texel;
}

ivec4 applyFog(ivec4 color, uint f)
{
    uint fogColor = S(29u);
    uint inv = 255u - f;
    color.r = int((((f * uint(color.r)) >> 8u) + ((inv * (fogColor & 0xFFu)) >> 8u)) & 0xFFu);
    color.g = int((((f * uint(color.g)) >> 8u) + ((inv * ((fogColor >> 8u) & 0xFFu)) >> 8u)) & 0xFFu);
    color.b = int((((f * uint(color.b)) >> 8u) + ((inv * ((fogColor >> 16u) & 0xFFu)) >> 8u)) & 0xFFu);
    return color;
}

uvec4 unpackTexel(uint t) { return uvec4(t & 0xFFu, (t >> 8u) & 0xFFu, (t >> 16u) & 0xFFu, t >> 24u); }
)GLSL";

        const char *kFragmentMain = R"GLSL(
void main()
{
    uint mode = vState >> 28u;
    gBase = (vState & 0x0FFFFFFFu) * 32u;
    gPlane = vPlane;
    int x = int(floor(gl_FragCoord.x)) - vTile.x;
    int y = int(floor(gl_FragCoord.y)) - vTile.y;
    uint scissorX = S(7u), scissorY = S(8u);
    bool live = x >= int(scissorX & 0xFFFFu) && x <= int(scissorX >> 16u) &&
                y >= int(scissorY & 0xFFFFu) && y <= int(scissorY >> 16u);

    uint prim = S(30u);
    bool iip = (prim & 1u) != 0u;
    bool tme = (prim & 2u) != 0u;
    bool fge = (prim & 4u) != 0u;
    bool fst = (prim & 16u) != 0u;
    bool bilinear = (prim & 32u) != 0u;

    // Colour, fog and Z exactly as the CPU rasterizer derives them per pixel.
    ivec4 color;
    int fog;
    uint z = vExtra.x;
    uint zFraction = 0u;
    if (mode == MODE_TRIANGLE)
    {
        vec4 src = iip ? vColor : vColorFlat;
        color = ivec4(clampU8(int(src.r + kColorEps)), clampU8(int(src.g + kColorEps)),
                      clampU8(int(src.b + kColorEps)), clampU8(int(src.a + kColorEps)));
        fog = clampU8(int(vFog + kColorEps));
        // Truncated like the GS; the fraction only breaks ties .
        int z16 = int(floor(vZQ.x * 16.0 + 0.5));
        z = vExtra.x + uint(z16 >> 4);
        zFraction = uint(z16 & 15);
    }
    else
    {
        color = ivec4(clampU8(int(vColorFlat.r + kColorEps)), clampU8(int(vColorFlat.g + kColorEps)),
                      clampU8(int(vColorFlat.b + kColorEps)), clampU8(int(vColorFlat.a + kColorEps)));
        fog = clampU8(int(vFogFlat + kColorEps));
    }

    z = clampDepthForPsm(S(5u), z);
    if (live)
    {
        // An unsupported format has mask 0: it reads 0 and its writes change nothing.
        locatePixel(S(2u), S(0u), S(1u), uint(x), uint(y), gFrameWord, gFrameShift, gFrameMask);
        locatePixel(S(5u), S(4u), S(1u), uint(x), uint(y), gDepthWord, gDepthShift, gDepthMask);
        gFrameWord += gPlane * kPlaneWords;
        gDepthWord += gPlane * kPlaneWords;
        gFractionIndex = gDepthWord * 2u + (gDepthShift >> 4u);
        gFraction = zFraction;
    }

    // Occluded fragments leave before the texture reads, the largest cost of a pixel.
    if (live && uEarlyDepth != 0u)
    {
        uint ztstEarly = (S(22u) >> 17u) & 3u;
        if (ztstEarly >= 2u)
        {
            if (!passesDepth(ztstEarly, z))
                discard;
        }
    }

    if (live && tme && mode != MODE_PIXEL)
    {
        uint texSize = S(13u);
        int texW = int(texSize & 0xFFFFu);
        int texH = int(texSize >> 16u);
        float texUf, texVf;
        if (mode == MODE_TRIANGLE)
        {
            if (fst)
            {
                uint iu = uint(int(vTex.z)) & 0xFFFFu;
                uint iv = uint(int(vTex.w)) & 0xFFFFu;
                texUf = float(iu) / 16.0;
                texVf = float(iv) / 16.0;
            }
            else
            {
                // S/T/Q interpolated linearly, divided per pixel.
                float iq = vZQ.y;
                precise float invQ = 1.0 / ((abs(iq) > 1.0e-8) ? iq : 1.0);
                precise float tu = vTex.x * invQ * float(texW);
                precise float tv = vTex.y * invQ * float(texH);
                texUf = tu;
                texVf = tv;
            }
        }
        else
        {
            vec2 uv = spriteTexCoord(ivec2(x, y), vOrigin, vExtra.y, vTexFlat);
            texUf = uv.x;
            texVf = uv.y;
        }
        // A texture the GPU drew (render target) holds this plane's jittered image already: texel t of
        // it was sampled at t + jitter, so the jittered coordinate is moved back by the jitter.
        if ((prim & (1u << 20u)) != 0u)
        {
            texUf -= vJitter.x;
            texVf -= vJitter.y;
        }
        uint wrap = S(14u);
        uint clampU = S(15u), clampV = S(16u);
        bool filt;
        int level0;
        uint texel = sampleTexture(texUf, texVf, (mode == MODE_TRIANGLE && !fst) ? abs(vZQ.y) : 1.0, filt, level0);
        // An opaque cut-out: bilinear filtering at the triangle's border mixes in texels past it (the next
        // strip of a texture sheet), which can pass the alpha test alone and leave thin lines. The pixel must
        // also pass with the nearest texels inside the triangle.
        if (filt && (vBounds.x | vBounds.y) != 0u && ((S(12u) >> 16u) & 0xFFu) != 0u)
        {
            float scale = 1.0 / float(1 << level0);
            vec2 lo = vec2(float(int(vBounds.x << 16u) >> 16), float(int(vBounds.y << 16u) >> 16)) * scale / 8.0 + 0.5;
            vec2 hi = vec2(float(int(vBounds.x) >> 16), float(int(vBounds.y) >> 16)) * scale / 8.0 - 0.5;
            vec2 at = vec2(texUf, texVf) * scale;
            vec2 inside = mix(clamp(at, lo, max(lo, hi)), (lo + hi) * 0.5, greaterThan(lo, hi));
            if (any(notEqual(inside, at)))
            {
                selectMipLevel(level0);
                float fx, fy;
                ivec2 au = prepareAxis(inside.x, max(texW >> level0, 1), wrap & 3u, int(clampU & 0xFFFFu) >> level0, int(clampU >> 16u) >> level0, true, fx);
                ivec2 av = prepareAxis(inside.y, max(texH >> level0, 1), (wrap >> 2u) & 3u, int(clampV & 0xFFFFu) >> level0, int(clampV >> 16u) >> level0, true, fy);
                uint t = sampleTextureAxes(au, av, fx, fy, true);
                if (!passesAlphaTest(S(22u), combineTexture(color, unpackTexel(t)).a))
                    discard;
            }
        }
        color = combineTexture(color, unpackTexel(texel));
    }

    if (fge)
    {
        color = applyFog(color, uint(fog));
    }

    uint writeMask = classifyAlphaTest(S(22u), color.a, S(2u));
    if (writeMask == 0u)
        live = false;

    // Fragments that write nothing (alpha test, scissor) skip the ordered section entirely.
    if (!live)
        discard;
    beginInvocationInterlockARB();
    writePixelRmw(z, color, writeMask);
    endInvocationInterlockARB();
}
)GLSL";
    }

    GpuDrawState makeDrawState(const GSDrawState &state, uint32_t clutSlot)
    {
        static const bool s_noFog = std::getenv("PS2X_NO_FOG") != nullptr;
        const auto &ctx = state.context;
        GpuDrawState d{};
        d.w[kWFrameBlock] = ctx.frame.fbp << 5u;
        d.w[kWFrameWidth] = std::max<uint32_t>(ctx.frame.fbw, 1u);
        d.w[kWFramePsm] = ctx.frame.psm;
        d.w[kWFrameMask] = ctx.frame.fbmsk;
        d.w[kWZBlock] = ctx.zbuf.zbp << 5u;
        d.w[kWZPsm] = ctx.zbuf.psm;
        d.w[kWZMask] = ctx.zbuf.zmask ? 1u : 0u;
        d.w[kWScissorX] = static_cast<uint32_t>(ctx.scissor.x0) | (static_cast<uint32_t>(ctx.scissor.x1) << 16);
        d.w[kWScissorY] = static_cast<uint32_t>(ctx.scissor.y0) | (static_cast<uint32_t>(ctx.scissor.y1) << 16);
        d.w[kWTexBlock] = ctx.tex0.tbp0;
        d.w[kWTexWidth] = ctx.tex0.tbw;
        d.w[kWTexPsm] = ctx.tex0.psm;
        d.w[kWTexMisc] = static_cast<uint32_t>(ctx.tex0.tw) | (static_cast<uint32_t>(ctx.tex0.th) << 8) |
                         (static_cast<uint32_t>(ctx.tex0.tcc) << 16) | (static_cast<uint32_t>(ctx.tex0.tfx) << 24);
        d.w[kWTexSize] = static_cast<uint32_t>(state.textureWidth) | (static_cast<uint32_t>(state.textureHeight) << 16);
        const uint64_t clamp = ctx.clamp;
        d.w[kWClampMode] = static_cast<uint32_t>(clamp & 0xFu);
        d.w[kWClampU] = static_cast<uint32_t>((clamp >> 4) & 0x3FFu) | (static_cast<uint32_t>((clamp >> 14) & 0x3FFu) << 16);
        d.w[kWClampV] = static_cast<uint32_t>((clamp >> 24) & 0x3FFu) | (static_cast<uint32_t>((clamp >> 34) & 0x3FFu) << 16);
        d.w[kWTex1Lo] = static_cast<uint32_t>(ctx.tex1);
        d.w[kWTex1Hi] = static_cast<uint32_t>(ctx.tex1 >> 32) & 0xFFFu; // K; TextureCache uses the bits above
        d.w[kWTexa] = static_cast<uint32_t>(state.texa.ta0) | ((state.texa.aem ? 1u : 0u) << 8) |
                      (static_cast<uint32_t>(state.texa.ta1) << 16);
        d.w[kWAlpha] = static_cast<uint32_t>(ctx.alpha & 0xFFu);
        d.w[kWAlphaFix] = static_cast<uint32_t>((ctx.alpha >> 32) & 0xFFu);
        d.w[kWTest] = static_cast<uint32_t>(ctx.test);
        if (((ctx.test >> 16) & 1u) == 0u)
            d.w[kWTest] = (d.w[kWTest] & ~(3u << 17)) | (1u << 17); // ZTE = 0: no depth test (ALWAYS)
        {
            // Debug: PS2X_DBG_NOZTEST forces ZTST=ALWAYS, PS2X_DBG_NOATEST turns the alpha test off.
            static const bool noZ = std::getenv("PS2X_DBG_NOZTEST") != nullptr;
            static const bool noA = std::getenv("PS2X_DBG_NOATEST") != nullptr;
            if (noZ && ((d.w[kWTest] >> 17) & 3u) != 0u)
                d.w[kWTest] = (d.w[kWTest] & ~(3u << 17)) | (1u << 17);
            if (noA)
                d.w[kWTest] &= ~1u;
        }
        d.w[kWFba] = static_cast<uint32_t>(ctx.fba & 1u);
        d.w[kWPabe] = state.pabe ? 1u : 0u;
        if (((ctx.tex1 >> 2) & 7u) != 0u)
        {
            d.w[kWMip1Lo] = static_cast<uint32_t>(ctx.miptbp1);
            d.w[kWMip1Hi] = static_cast<uint32_t>(ctx.miptbp1 >> 32);
            d.w[kWMip2Lo] = static_cast<uint32_t>(ctx.miptbp2);
            d.w[kWMip2Hi] = static_cast<uint32_t>(ctx.miptbp2 >> 32);
        }
        d.w[kWFogColor] = static_cast<uint32_t>(state.fogR) | (static_cast<uint32_t>(state.fogG) << 8) |
                          (static_cast<uint32_t>(state.fogB) << 16);
        const bool fge = state.prim.fge && !s_noFog;
        static const bool s_noBlend = std::getenv("PS2X_DBG_NOBLEND") != nullptr;
        d.w[kWPrim] = (state.prim.iip ? 1u : 0u) | (state.prim.tme ? 2u : 0u) | (fge ? 4u : 0u) | ((state.prim.abe && !(s_noBlend && state.prim.type != GS_PRIM_SPRITE)) ? 8u : 0u) |
                      (state.prim.fst ? 16u : 0u) | (state.linearFilter ? 32u : 0u) |
                      (static_cast<uint32_t>(state.prim.type) << 8);
        d.w[kWClutSlot] = clutSlot;
        return d;
    }

    bool primitiveCulled(const GSPrimitiveBatch &batch)
    {
        const GSDrawState &state = batch.state;
        if (((state.context.test >> 16) & 1u) != 0u && ((state.context.test >> 17) & 3u) == 0u)
            return true;
        int bx0, by0, bx1, by1;
        if (!primitiveBounds(batch, bx0, by0, bx1, by1))
            return true;
        if (state.prim.type == GS_PRIM_TRIANGLE || state.prim.type == GS_PRIM_TRISTRIP || state.prim.type == GS_PRIM_TRIFAN)
        {
            // Exactly emitTriangle's test, same float operations.
            const GSVertex &v0 = batch.vertices[0], &v1 = batch.vertices[1], &v2 = batch.vertices[2];
            const int ofx = state.context.xyoffset.ofx >> 4;
            const int ofy = state.context.xyoffset.ofy >> 4;
            const float fx[3] = {v0.x - static_cast<float>(ofx), v1.x - static_cast<float>(ofx), v2.x - static_cast<float>(ofx)};
            const float fy[3] = {v0.y - static_cast<float>(ofy), v1.y - static_cast<float>(ofy), v2.y - static_cast<float>(ofy)};
            const float denom = (fy[1] - fy[2]) * (fx[0] - fx[2]) + (fx[2] - fx[1]) * (fy[0] - fy[2]);
            if (std::fabs(denom) < 0.001f)
                return true;
        }
        return false;
    }

    bool emitPrimitive(const GSPrimitiveBatch &batch, uint32_t stateIndex, std::vector<GpuVertex> &out)
    {
        const GSDrawState &state = batch.state;
        // ZTST = NEVER fails every pixel in WritePixelFor (only with the depth test enabled, ZTE = 1).
        if (((state.context.test >> 16) & 1u) != 0u && ((state.context.test >> 17) & 3u) == 0u)
            return false;
        int bx0, by0, bx1, by1;
        if (!primitiveBounds(batch, bx0, by0, bx1, by1))
            return false;

        switch (state.prim.type)
        {
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
            return emitTriangle(batch, stateIndex, out);
        case GS_PRIM_SPRITE:
            return emitSprite(batch, stateIndex, out);
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP:
            return emitLine(batch, stateIndex, out);
        case GS_PRIM_POINT:
        {
            const GSVertex &v = batch.vertices[0];
            const auto &ctx = state.context;
            const int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
            const int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
            if (!insideScissor(state, px, py))
                return false;
            emitPixel(out, packState(stateIndex, kModePixel), px, py, truncateZ(v.z), v.r, v.g, v.b, v.a, v.fog);
            return true;
        }
        default:
            return false;
        }
    }

    bool needsClut(const GSDrawState &state)
    {
        const uint8_t psm = state.context.tex0.psm;
        return state.prim.tme && (isFourBitIndexedPsm(psm) || isEightBitIndexedPsm(psm));
    }

    void expandClut(const GSDrawState &state, const uint16_t clut[512], uint32_t out[256])
    {
        const auto &tex = state.context.tex0;
        for (uint32_t index = 0; index < 256u; ++index)
            out[index] = lookupClut(state, clut, static_cast<uint8_t>(index), tex.cpsm, tex.csm, tex.csa, tex.psm);
    }

    void primitivePages(const GSPrimitiveBatch &batch, uint64_t writePages[8], uint64_t texturePages[8])
    {
        for (int i = 0; i < 8; ++i)
        {
            writePages[i] = 0u;
            texturePages[i] = 0u;
        }
        const GSDrawState &state = batch.state;
        const auto &ctx = state.context;
        int x0, y0, x1, y1;
        if (!primitiveBounds(batch, x0, y0, x1, y1))
            return;

        const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        markPages(writePages, ctx.frame.fbp << 5u, fbw, ctx.frame.psm, x0, y0, x1, y1);
        const uint32_t ztst = ((ctx.test >> 16) & 1u) ? static_cast<uint32_t>((ctx.test >> 17) & 3u) : 1u;
        if (ztst >= 2u || !ctx.zbuf.zmask)
            markPages(writePages, ctx.zbuf.zbp << 5u, fbw, ctx.zbuf.psm, x0, y0, x1, y1);

        const bool textured = state.prim.tme && (state.prim.type == GS_PRIM_TRIANGLE || state.prim.type == GS_PRIM_TRISTRIP ||
                                                 state.prim.type == GS_PRIM_TRIFAN || state.prim.type == GS_PRIM_SPRITE);
        if (!textured)
            return;
        // Texel range each axis can address after wrapping.
        auto axisRange = [](uint32_t mode, int size, int rmin, int rmax, int &lo, int &hi)
        {
            switch (mode & 3u)
            {
            case 0:
            case 1:
                lo = 0;
                hi = std::max(size, 1) - 1;
                break;
            case 2:
                lo = std::min(rmin, rmax);
                hi = std::max(rmin, rmax);
                break;
            default:
                lo = rmax;
                hi = rmin | rmax;
                break;
            }
        };
        const uint64_t clamp = ctx.clamp;
        int u0, u1, v0, v1;
        axisRange(static_cast<uint32_t>(clamp & 3u), state.textureWidth, static_cast<int>((clamp >> 4) & 0x3FFu),
                  static_cast<int>((clamp >> 14) & 0x3FFu), u0, u1);
        axisRange(static_cast<uint32_t>((clamp >> 2) & 3u), state.textureHeight, static_cast<int>((clamp >> 24) & 0x3FFu),
                  static_cast<int>((clamp >> 34) & 0x3FFu), v0, v1);
        markPages(texturePages, ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, u0, v0, u1, v1);
    }

    const char *vertexShaderSource()
    {
        return kVertexShader;
    }

    const char *localCopyShaderSource()
    {
        static const std::string source = std::string(R"GLSL(#version 450 core
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 0) coherent buffer Vram { uint vram[]; };
layout(std430, binding = 1) readonly buffer States { uint stateWords[]; };
layout(std430, binding = 2) readonly buffer Cluts { uint clut[]; };
const float kColorEps = 1.0 / 64.0;
)GLSL") + buildTables() + kFragmentBody1 + R"GLSL(
uniform uvec4 uSrc;
uniform uvec4 uDst;
uniform uvec4 uPos;
uniform uvec2 uSize;
void main()
{
    gPlane = gl_WorkGroupID.z;
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x >= uSize.x || p.y >= uSize.y)
        return;
    uint value = readPixel(uSrc.z, uSrc.x, uSrc.y, uPos.x + p.x, uPos.y + p.y);
    writePixel(uDst.z, uDst.x, uDst.y, uPos.z + p.x, uPos.w + p.y, value);
}
)GLSL";
        return source.c_str();
    }

    // Decodes the first level of state uJob.x's texture to uJob.y (texels), uJob.z texels per row.
    const char *textureDecodeShaderSource()
    {
        static const std::string source = std::string(R"GLSL(#version 450 core
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 0) coherent buffer Vram { uint vram[]; };
layout(std430, binding = 5) readonly restrict buffer VramTexels { uint vramTexels[]; };
#define TEXEL_WORDS vramTexels
layout(std430, binding = 1) readonly buffer States { uint stateWords[]; };
layout(std430, binding = 2) readonly buffer Cluts { uint clut[]; };
layout(std430, binding = 10) writeonly restrict buffer Decoded { uint decodedTexels[]; };
const float kColorEps = 1.0 / 64.0;
)GLSL") + buildTables() + kFragmentBody1 + R"GLSL(
uniform uvec4 uJob;
void main()
{
    uvec2 p = gl_GlobalInvocationID.xy;
    if (p.x >= uJob.z || p.y >= uJob.w)
        return;
    gBase = uJob.x * 32u;
    selectMipLevel(0);
    decodedTexels[uJob.y + p.y * uJob.z + p.x] = fetchTexel(int(p.x), int(p.y));
}
)GLSL";
        return source.c_str();
    }

    void texturePages(const GpuDrawState &state, uint32_t width, uint32_t height, uint64_t pages[8])
    {
        for (int i = 0; i < 8; ++i)
            pages[i] = 0u;
        markPages(pages, state.w[kWTexBlock], state.w[kWTexWidth], state.w[kWTexPsm], 0, 0, static_cast<int>(width) - 1, static_cast<int>(height) - 1);
    }

    const char *hostUploadShaderSource()
    {
        static const std::string source = std::string(R"GLSL(#version 450 core
layout(local_size_x = 64) in;
layout(std430, binding = 0) coherent buffer Vram { uint vram[]; };
layout(std430, binding = 1) readonly buffer States { uint stateWords[]; };
layout(std430, binding = 2) readonly buffer Cluts { uint clut[]; };
layout(std430, binding = 3) readonly buffer Upload { uint uploadWords[]; };
const float kColorEps = 1.0 / 64.0;
)GLSL") + buildTables() + kFragmentBody1 + R"GLSL(
uniform uvec4 uDst;
uniform uvec4 uPos;
uniform uint uCount;
uint uploadByte(uint k) { return (uploadWords[k >> 2u] >> ((k & 3u) * 8u)) & 0xFFu; }
void main()
{
    gPlane = gl_WorkGroupID.z;
    uint i = gl_GlobalInvocationID.x;
    if (i >= uCount)
        return;
    uint value = 0u;
    if (uDst.w == 0u)
        value = (uploadByte(i >> 1u) >> ((i & 1u) * 4u)) & 0xFu;
    else
        for (uint b = 0u; b < uDst.w; ++b)
            value |= uploadByte(i * uDst.w + b) << (8u * b);
    uint pixel = uPos.w + i;
    writePixel(uDst.z, uDst.x, uDst.y, uPos.x + pixel % uPos.z, uPos.y + pixel / uPos.z, value);
}
)GLSL";
        return source.c_str();
    }

    // Palette loads whose source the GPU drew run on the GPU, in stream order with the draws, into a GPU
    // copy of the CLUT buffer (one 16-bit entry per word): the same steps as GSCpuBackend::LoadClutUnlocked.
    const char *clutLoadShaderSource()
    {
        static const std::string source = std::string(R"GLSL(#version 450 core
layout(local_size_x = 256) in;
layout(std430, binding = 0) coherent buffer Vram { uint vram[]; };
layout(std430, binding = 1) readonly buffer States { uint stateWords[]; };
layout(std430, binding = 2) readonly buffer Cluts { uint clut[]; };
layout(std430, binding = 6) buffer RawClut { uint rawClut[]; };
const float kColorEps = 1.0 / 64.0;
)GLSL") + buildTables() + kFragmentBody1 + R"GLSL(
uniform uvec4 uC; // cbp, cpsm, csm, csa
uniform uvec4 uT; // cbw, cou, cov, fourBit
void main()
{
    uint e = gl_LocalInvocationID.x;
    uint cpsm = uC.y;
    bool sixteen = cpsm == 2u || cpsm == 10u;
    bool fourBit = uT.w != 0u;
    uint entryCount = fourBit ? 16u : 256u;
    uint destBase = (uC.w & (sixteen ? 0x1Fu : 0x0Fu)) << 4u;
    bool suffix = uC.z == 0u && !sixteen && !fourBit;
    uint first = suffix ? destBase : 0u;
    if (e < first || e >= entryCount)
        return;
    uint sx, sy, w = 1u;
    if (uC.z == 0u)
    {
        uint si = (e & ~0x18u) | ((e & 0x08u) << 1u) | ((e & 0x10u) >> 1u);
        sx = si & 0x0Fu;
        sy = si >> 4u;
    }
    else
    {
        w = max(uT.x, 1u);
        sx = (uT.y << 4u) + e;
        sy = uT.z;
    }
    gPlane = 0u;
    uint raw = readPixel(cpsm, uC.x, w, sx, sy);
    uint dest = (suffix ? e : destBase + e) & (sixteen ? 0x1FFu : 0x0FFu);
    rawClut[dest] = raw & 0xFFFFu;
    if (!sixteen)
        rawClut[dest + 256u] = raw >> 16u;
}
)GLSL";
        return source.c_str();
    }

    // Expands the GPU CLUT copy into the 256-entry palettes of draw states (lookupClut/applyTexa).
    // Job y: x = palette slot, y = cpsm | csm << 8 | csa << 16 | texture psm << 24, z = ta0 | aem << 8 | ta1 << 16.
    const char *clutExpandShaderSource()
    {
        static const std::string source = R"GLSL(#version 450 core
layout(local_size_x = 256) in;
layout(std430, binding = 2) writeonly buffer Cluts { uint clut[]; };
layout(std430, binding = 6) readonly buffer RawClut { uint rawClut[]; };
layout(std430, binding = 7) readonly buffer Jobs { uvec4 jobs[]; };
void main()
{
    uvec4 job = jobs[gl_WorkGroupID.y];
    uint index = gl_LocalInvocationID.x;
    uint cpsm = job.y & 0xFFu, csm = (job.y >> 8u) & 0xFFu, csa = (job.y >> 16u) & 0xFFu, psm = job.y >> 24u;
    uint ta0 = job.z & 0xFFu, ta1 = (job.z >> 16u) & 0xFFu;
    bool aem = ((job.z >> 8u) & 1u) != 0u;
    bool sixteen = cpsm == 2u || cpsm == 10u;
    bool fourBitPsm = psm == 20u || psm == 36u || psm == 44u;
    bool eightBitPsm = psm == 19u || psm == 27u;
    uint clutBase = (csa & (sixteen ? 0x1Fu : 0x0Fu)) << 4u;
    uint srcIdx = fourBitPsm ? (index & 0x0Fu) : index;
    uint ci = (clutBase + srcIdx) & (sixteen ? 0x1FFu : 0x0FFu);
    if (!sixteen && csm == 0u && eightBitPsm)
        ci = min((srcIdx & 0xF0u) + clutBase, 240u) + (srcIdx & 0x0Fu);
    uint value = 0xFFFF00FFu;
    if (cpsm == 0u)
        value = rawClut[ci] | (rawClut[ci + 256u] << 16u);
    else if (cpsm == 1u)
    {
        uint t = (rawClut[ci] | (rawClut[ci + 256u] << 16u)) & 0x00FFFFFFu;
        uint a = (aem && t == 0u) ? 0u : ta0;
        value = t | (a << 24u);
    }
    else if (sixteen)
    {
        uint c = rawClut[ci];
        uint t = (((c >> 0u) & 0x1Fu) << 3u) | ((((c >> 5u) & 0x1Fu) << 3u) << 8u) | ((((c >> 10u) & 0x1Fu) << 3u) << 16u);
        uint a = (c & 0x8000u) != 0u ? ta1 : ((aem && t == 0u) ? 0u : ta0);
        value = t | (a << 24u);
    }
    clut[job.x * 256u + index] = value;
}
)GLSL";
        return source.c_str();
    }

    const char *composeShaderSource()
    {
        // Builds the high-resolution display image: output pixel (X, Y) is native pixel (X/N, Y/N) as
        // sampled by plane (X%N) + (Y%N)*N. The native presented frame decides what is shown: where it
        // is exactly the display buffer's plane-0 pixel the plane sample is used, elsewhere (blended
        // circuits, borders, background) the native pixel is kept.
        static const std::string source = std::string(R"GLSL(#version 450 core
layout(local_size_x = 8, local_size_y = 8) in;
layout(std430, binding = 0) coherent buffer Vram { uint vram[]; };
layout(std430, binding = 1) readonly buffer States { uint stateWords[]; };
layout(std430, binding = 2) readonly buffer Cluts { uint clut[]; };
layout(std430, binding = 4) readonly buffer Frame { uint frame[]; };
layout(rgba8, binding = 0) writeonly uniform image2D outImage;
const float kColorEps = 1.0 / 64.0;
)GLSL") + buildTables() + kFragmentBody1 + R"GLSL(
uniform uvec4 uSrc;    // block, width/64, psm, grid N
uniform ivec4 uRect;   // dest x, dest y, source x, source y
uniform uvec4 uSize;   // source w, source h, frame stride (pixels), unused
uniform uvec2 uOut;    // output size
uvec3 displayRgb(uint psm, uint c)
{
    if (psm == 2u || psm == 10u)
    {
        uvec3 v = uvec3(c & 31u, (c >> 5u) & 31u, (c >> 10u) & 31u);
        return (v << 3u) | (v >> 2u);
    }
    return uvec3(c & 0xFFu, (c >> 8u) & 0xFFu, (c >> 16u) & 0xFFu);
}
void main()
{
    uvec2 o = gl_GlobalInvocationID.xy;
    if (o.x >= uOut.x || o.y >= uOut.y)
        return;
    uint n = uSrc.w;
    uint x = o.x / n, y = o.y / n;
    uint f = frame[y * uSize.z + x];
    uvec4 c = uvec4(f & 0xFFu, (f >> 8u) & 0xFFu, (f >> 16u) & 0xFFu, f >> 24u);
    int rx = int(x) - uRect.x, ry = int(y) - uRect.y;
    if (rx >= 0 && ry >= 0 && rx < int(uSize.x) && ry < int(uSize.y))
    {
        uint sx = uint(uRect.z + rx), sy = uint(uRect.w + ry);
        gPlane = 0u;
        if (all(equal(displayRgb(uSrc.z, readPixel(uSrc.z, uSrc.x, uSrc.y, sx, sy)), c.rgb)))
        {
            // Plane samples lie up to (N-1)/N pixel right of and below the native one. In the picture's
            // last column and row those half a pixel or further out fall past the edge of what the game
            // draws and hold stale memory, so the outermost sample inside the picture is repeated there.
            uint subX = o.x % n, subY = o.y % n;
            if (rx == int(uSize.x) - 1)
                subX = min(subX, (n - 1u) / 2u);
            if (ry == int(uSize.y) - 1)
                subY = min(subY, (n - 1u) / 2u);
            gPlane = subX + subY * n;
            c.rgb = displayRgb(uSrc.z, readPixel(uSrc.z, uSrc.x, uSrc.y, sx, sy));
        }
        else if (uSize.w != 0u)
            c.rgb = uvec3(255u, 0u, 255u);
    }
    imageStore(outImage, ivec2(o), vec4(c) / 255.0);
}
)GLSL";
        return source.c_str();
    }

    const char *fragmentShaderSource()
    {
        static const std::string source = std::string(kFragmentHead) + kFragmentInterlock + kFragmentInputs + buildTables() + kFragmentBody1 + kFragmentBody2 + kFragmentMain;
        return source.c_str();
    }

    const char *layerShaderSource()
    {
        static const std::string source = std::string(kFragmentHead) + kFragmentInputs + buildTables() + kFragmentBody1 + kFragmentBody2 + kLayerFragmentMain;
        return source.c_str();
    }
}
