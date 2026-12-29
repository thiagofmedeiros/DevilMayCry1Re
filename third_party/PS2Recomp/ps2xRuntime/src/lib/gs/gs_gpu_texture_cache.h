#pragma once

// Decoded textures. Reading a texel of GS memory means working out its swizzled address, loading the word
// and looking the index up in the palette; a bilinear sample does it four times, and at 4K every texture is
// sampled in 16 planes. A texture is decoded once instead, by a compute shader running the same fetchTexel,
// into a buffer of finished RGBA texels the draws read directly. Entries are keyed by the texture's layout
// and by its palette's contents, and are decoded again when a page they cover has been written since.
// Textures the GPU rendered differ per plane and are not cached, nor are mip levels past the first.

#include "gs_gpu_pipeline.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace gsgpu
{
    inline float scissorPixels(uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
    {
        return (static_cast<float>(x1) - static_cast<float>(x0) + 1.0f) * (static_cast<float>(y1) - static_cast<float>(y0) + 1.0f);
    }

    // Pixels some vertices of one draw state cover, near enough to tell whether decoding its texture pays off.
    inline float drawnPixels(const GpuVertex *vertices, size_t count, float scissor)
    {
        float pixels = 0.0f;
        for (size_t i = 0; i + 3u <= count;)
        {
            const GpuVertex &a = vertices[i], &b = vertices[i + 1u], &c = vertices[i + 2u];
            const uint32_t mode = a.state >> 28u;
            const float twice = std::fabs((b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y));
            if (mode == kModeTriangle)
                pixels += std::min(twice * 0.5f, scissor);
            else if (mode == kModeSprite)
                pixels += twice;
            i += mode == kModeTriangle ? 3u : 6u;
        }
        return pixels;
    }

    class TextureCache
    {
    public:
        static constexpr uint32_t kCapacityTexels = 24u << 20; // 96 MB
        static constexpr uint32_t kMaxTexels = 1u << 18;       // one texture
        static constexpr uint32_t kUnit = 64u;                 // allocation unit, texels
        static constexpr uint32_t kOffsetShift = 12u;          // kWTex1Hi bits 12..31: 1 + offset / kUnit

        struct Job
        {
            uint32_t state, offset, width, height;
        };

        // The page's contents changed: textures decoded from it are out of date.
        void PageWritten(uint32_t page) { m_written[page & 511u] = ++m_clock; }
        void PagesWritten(const uint64_t pages[8])
        {
            ++m_clock;
            for (uint32_t p = 0; p < 512u; ++p)
                if ((pages[p >> 6] >> (p & 63u)) & 1u)
                    m_written[p] = m_clock;
        }
        void AllWritten()
        {
            ++m_clock;
            for (uint64_t &w : m_written)
                w = m_clock;
        }

        // Points the states of a draw call at decoded textures and lists what has to be decoded first.
        // pixels: how much each state draws (drawnPixels). gpuPalettes: slots whose palette the CPU does not know.
        void Plan(const std::vector<float> &pixels, std::vector<GpuDrawState> &states, const std::vector<uint32_t> &palettes,
                  const std::vector<uint32_t> &gpuPalettes, uint32_t planes, std::vector<Job> &jobs)
        {
            jobs.clear();
            static const bool s_off = std::getenv("PS2X_NO_TEXTURE_CACHE") != nullptr;
            if (s_off)
                return;
            if (m_full)
            {
                m_entries.clear();
                m_used = 0u;
                m_full = false;
            }
            m_paletteHash.assign(palettes.size() / 256u, 0u);
            for (uint32_t slot : gpuPalettes)
                if (slot < m_paletteHash.size())
                    m_paletteHash[slot] = kUnknownPalette;
            for (uint32_t i = 0; i < states.size(); ++i)
                PlanState(i, states[i], pixels[i], palettes, planes, jobs);
        }

    private:
        static constexpr uint64_t kUnknownPalette = 1u;

        struct Key
        {
            uint64_t palette;
            uint32_t block, width, psm, size, texa;
            bool operator==(const Key &o) const
            {
                return palette == o.palette && block == o.block && width == o.width && psm == o.psm && size == o.size && texa == o.texa;
            }
        };
        struct KeyHash
        {
            size_t operator()(const Key &k) const
            {
                uint64_t h = k.palette;
                for (uint32_t v : {k.block, k.width | (k.psm << 8), k.size, k.texa})
                    h = (h ^ v) * 0x9E3779B97F4A7C15ull, h ^= h >> 29;
                return static_cast<size_t>(h);
            }
        };
        struct Entry
        {
            uint32_t offset = 0;
            uint64_t decodedAt = 0;
            uint64_t pages[8]{};
        };

        uint64_t PaletteHash(const std::vector<uint32_t> &palettes, uint32_t slot)
        {
            uint64_t &h = m_paletteHash[slot];
            if (h != 0u)
                return h;
            uint64_t v = 0x243F6A8885A308D3ull;
            const uint32_t *words = &palettes[static_cast<size_t>(slot) * 256u];
            for (uint32_t i = 0; i < 256u; i += 2u)
            {
                uint64_t pair;
                std::memcpy(&pair, words + i, sizeof(pair));
                v = (v ^ pair) * 0x9E3779B97F4A7C15ull;
                v ^= v >> 32;
            }
            return h = v | 2u; // never 0 or kUnknownPalette
        }

        // Whether every coordinate this wrap mode yields lies inside [0, size).
        static bool WrapsInside(uint32_t mode, uint32_t region, uint32_t size)
        {
            const uint32_t lo = region & 0xFFFFu, hi = region >> 16;
            return mode < 2u || (mode == 2u ? std::max(lo, hi) < size : (lo | hi) < size);
        }

        void PlanState(uint32_t index, GpuDrawState &s, float pixels, const std::vector<uint32_t> &palettes, uint32_t planes, std::vector<Job> &jobs)
        {
            s.w[kWTex1Hi] &= (1u << kOffsetShift) - 1u;
            const uint32_t prim = s.w[kWPrim], width = s.w[kWTexSize] & 0xFFFFu, height = s.w[kWTexSize] >> 16, texels = width * height;
            if ((prim & 2u) == 0u || (prim & (1u << 20)) != 0u || texels == 0u || texels > kMaxTexels ||
                pixels * static_cast<float>(planes) * 2.0f < static_cast<float>(texels) ||
                !WrapsInside(s.w[kWClampMode] & 3u, s.w[kWClampU], width) || !WrapsInside((s.w[kWClampMode] >> 2) & 3u, s.w[kWClampV], height))
                return;
            const uint32_t psm = s.w[kWTexPsm];
            const bool indexed = psm == 19u || psm == 20u || psm == 27u || psm == 36u || psm == 44u;
            Key key{0u, s.w[kWTexBlock], s.w[kWTexWidth], psm, s.w[kWTexSize], indexed ? 0u : s.w[kWTexa]};
            if (indexed)
            {
                if (s.w[kWClutSlot] >= m_paletteHash.size())
                    return;
                key.palette = PaletteHash(palettes, s.w[kWClutSlot]);
                if (key.palette == kUnknownPalette)
                    return;
            }
            auto [it, added] = m_entries.try_emplace(key);
            Entry &e = it->second;
            if (added)
            {
                const uint32_t size = (texels + kUnit - 1u) / kUnit;
                if (m_used + size > kCapacityTexels / kUnit)
                {
                    m_entries.erase(it);
                    m_full = true; // start over at the next draw call: this one's earlier states use the buffer
                    return;
                }
                e.offset = m_used;
                m_used += size;
                texturePages(s, width, height, e.pages);
            }
            uint64_t newest = 0u;
            for (uint32_t w = 0; w < 8u; ++w)
                for (uint64_t bits = e.pages[w]; bits != 0u; bits &= bits - 1u)
                    newest = std::max(newest, m_written[w * 64u + LowestBit(bits)]);
            if (added || newest > e.decodedAt)
            {
                e.decodedAt = m_clock;
                jobs.push_back({index, e.offset * kUnit, width, height});
            }
            s.w[kWTex1Hi] |= (e.offset + 1u) << kOffsetShift;
        }

        static uint32_t LowestBit(uint64_t v)
        {
            uint32_t n = 0u;
            while ((v & 0xFFu) == 0u)
                v >>= 8, n += 8u;
            while ((v & 1u) == 0u)
                v >>= 1, ++n;
            return n;
        }

        std::unordered_map<Key, Entry, KeyHash> m_entries;
        std::vector<uint64_t> m_paletteHash; // per palette slot of the draw call; 0 = not computed yet
        uint64_t m_written[512]{};           // m_clock when each GS page was last written
        uint64_t m_clock = 1u;
        uint32_t m_used = 0u; // units
        bool m_full = false;
    };
}
