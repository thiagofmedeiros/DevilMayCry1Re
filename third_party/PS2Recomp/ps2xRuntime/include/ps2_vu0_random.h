#pragma once
#include <cstdint>
#include <immintrin.h>

// VU0's R register: a 23-bit M-sequence shown as the mantissa of a float in [1, 2). The console has a
// single one, shared by every EE thread, so it lives outside the per-thread contexts (all guest code runs
// on one host thread).
inline uint32_t g_ps2Vu0R = 0x3F800000u;
static inline uint32_t ps2_vu0_lane_bits(__m128 v, int lane)
{
    alignas(16) uint32_t w[4];
    _mm_store_si128(reinterpret_cast<__m128i *>(w), _mm_castps_si128(v));
    return w[lane & 3];
}
static inline void ps2_vu0_rinit(uint32_t bits) { g_ps2Vu0R = 0x3F800000u | (bits & 0x007FFFFFu); }
static inline void ps2_vu0_rxor(uint32_t bits) { g_ps2Vu0R = 0x3F800000u | ((g_ps2Vu0R ^ bits) & 0x007FFFFFu); }
static inline __m128 ps2_vu0_rget() { return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(g_ps2Vu0R))); }
static inline __m128 ps2_vu0_rnext()
{
    const uint32_t feedback = ((g_ps2Vu0R >> 4) ^ (g_ps2Vu0R >> 22)) & 1u;
    g_ps2Vu0R = 0x3F800000u | (((g_ps2Vu0R << 1) | feedback) & 0x007FFFFFu);
    return ps2_vu0_rget();
}
