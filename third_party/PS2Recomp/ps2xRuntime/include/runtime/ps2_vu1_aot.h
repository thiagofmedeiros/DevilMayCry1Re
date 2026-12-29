#ifndef PS2_VU1_AOT_H
#define PS2_VU1_AOT_H

// Runtime support for ahead-of-time compiled VU1 microcode.
//
// tools/gen_vu1_aot.py turns a dumped VU1 code image into a C++ function made
// of one labelled block per instruction pair. The blocks use the helpers below,
// which implement exactly the semantics of ps2x::vu1fast::run() (same
// rounding, operand/result clamping, flag FIFO, Q latency, IALU->branch quirk
// and XGKICK snapshot), only with every register index and mask a constant.

#include <smmintrin.h>
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_vu1_fast.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>
#include <emmintrin.h>

class PS2Memory;

#if defined(_MSC_VER)
#define PS2X_AOT_INLINE __forceinline
#else
#define PS2X_AOT_INLINE inline __attribute__((always_inline))
#endif

namespace ps2x::vu1aot
{
    struct FlagEntry
    {
        uint64_t ready;
        uint32_t mac;
        uint32_t status;
        uint32_t clip;
        uint8_t kind; // 1 = mac/status, 2 = clip
    };

    struct Ctx
    {
        VU1State *st = nullptr;
        uint8_t *data = nullptr;
        uint32_t dataMask = 0;
        uint32_t dataSize = 0;
        PS2Memory *memory = nullptr;
        std::vector<uint8_t> *kickSink = nullptr;
        uint64_t cyc = 0;
        uint64_t budget = 0;
        uint64_t vfReady[32][4]{};
        uint64_t viReady[16]{};
        FlagEntry fifo[16]{};
        uint32_t fifoHead = 0;
        uint32_t fifoTail = 0;
        uint32_t workingClip = 0;
        bool qPending = false;
        uint64_t qReady = 0;
        float qValue = 0.0f;
        uint32_t qDi = 0;
        bool backupValid = false;
        uint8_t backupReg = 0;
        int32_t backupVal = 0;
    };

    using Fn = ps2x::vu1fast::Result (*)(Ctx &, uint32_t pc);

    // Registration of compiled images, keyed by the FNV-1a hash of the 16 KiB
    // VU1 code memory.
    void registerImage(uint64_t hash, Fn fn);
    // An overlay: `count` bytes at `offset`, over base code that fills [0, offset). Whatever a longer overlay
    // left behind it does not matter. `hash` is hashCode() of [0, offset + count).
    void registerOverlay(uint32_t offset, uint32_t count, uint64_t hash, Fn fn);
    // The compiled version of the code in VU1 memory, or null.
    Fn findImage(const uint8_t *code, uint32_t size);
    uint64_t hashCode(const uint8_t *code, uint32_t size);
    void submitKick(Ctx &c, uint32_t qwAddr);

    struct Registrar
    {
        Registrar(uint64_t hash, Fn fn) { registerImage(hash, fn); }
        Registrar(uint32_t offset, uint32_t count, uint64_t hash, Fn fn) { registerOverlay(offset, count, hash, fn); }
    };

    // ------------------------------------------------------------ helpers
    PS2X_AOT_INLINE float nop(float v)
    {
        uint32_t b;
        std::memcpy(&b, &v, 4);
        const uint32_t e = (b >> 23) & 0xFFu;
        if (e == 0u)
            b &= 0x80000000u;
        else if (e == 0xFFu)
            b = (b & 0x80000000u) | 0x7F7FFFFFu;
        std::memcpy(&v, &b, 4);
        return v;
    }

    PS2X_AOT_INLINE uint32_t nres(float &v)
    {
        uint32_t b;
        std::memcpy(&b, &v, 4);
        const uint32_t sign = b & 0x80000000u;
        const uint32_t mag = b & 0x7FFFFFFFu;
        const uint32_t e = (b >> 23) & 0xFFu;
        uint32_t f = sign ? 0x2u : 0u;
        if (mag == 0u)
            f |= 0x1u;
        else if (e == 0u)
        {
            f |= 0x5u;
            b = sign;
        }
        else if (e == 0xFFu)
        {
            f |= 0x8u;
            b = sign | 0x7F7FFFFFu;
        }
        std::memcpy(&v, &b, 4);
        return f;
    }

    PS2X_AOT_INLINE int32_t ftoi(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    PS2X_AOT_INLINE void commit(Ctx &c)
    {
        while (c.fifoHead != c.fifoTail && c.fifo[c.fifoHead & 15u].ready <= c.cyc)
        {
            const FlagEntry &e = c.fifo[c.fifoHead & 15u];
            if (e.kind == 1u)
            {
                c.st->mac = e.mac;
                const uint32_t cur = e.status & 0xFu;
                c.st->status = (c.st->status & 0xFF0u) | cur | (cur << 6);
            }
            else
                c.st->clip = e.clip;
            ++c.fifoHead;
        }
        if (c.qPending && c.qReady <= c.cyc)
        {
            c.st->q = c.qValue;
            c.st->status = (c.st->status & 0xFCFu) | c.qDi | (c.qDi << 6);
            c.qPending = false;
        }
    }

    inline void commitAll(Ctx &c)
    {
        const uint64_t saved = c.cyc;
        c.cyc = ~0ull;
        commit(c);
        c.cyc = saved;
    }

    PS2X_AOT_INLINE void pushFlag(Ctx &c, uint32_t mac, uint32_t status, uint32_t clip, uint8_t kind)
    {
        if (c.fifoTail - c.fifoHead >= 16u)
        {
            const uint64_t saved = c.cyc;
            c.cyc = c.fifo[c.fifoHead & 15u].ready;
            commit(c);
            c.cyc = saved;
        }
        c.fifo[c.fifoTail & 15u] = {c.cyc + 4u, mac, status, clip, kind};
        ++c.fifoTail;
    }

    // Normalise the lanes selected by Dest and push the MAC/status entry.
    template <int Dest, bool Push = true>
    PS2X_AOT_INLINE void fmacFlags(Ctx &c, float r[4])
    {
        uint32_t mac = 0u, status = 0u;
        if constexpr ((Dest & 8) != 0)
        {
            const uint32_t f = nres(r[0]);
            mac |= ((f & 1u) ? 0x8u : 0u) | ((f & 2u) ? 0x80u : 0u) | ((f & 4u) ? 0x800u : 0u) | ((f & 8u) ? 0x8000u : 0u);
            status |= f;
        }
        if constexpr ((Dest & 4) != 0)
        {
            const uint32_t f = nres(r[1]);
            mac |= ((f & 1u) ? 0x4u : 0u) | ((f & 2u) ? 0x40u : 0u) | ((f & 4u) ? 0x400u : 0u) | ((f & 8u) ? 0x4000u : 0u);
            status |= f;
        }
        if constexpr ((Dest & 2) != 0)
        {
            const uint32_t f = nres(r[2]);
            mac |= ((f & 1u) ? 0x2u : 0u) | ((f & 2u) ? 0x20u : 0u) | ((f & 4u) ? 0x200u : 0u) | ((f & 8u) ? 0x2000u : 0u);
            status |= f;
        }
        if constexpr ((Dest & 1) != 0)
        {
            const uint32_t f = nres(r[3]);
            mac |= ((f & 1u) ? 0x1u : 0u) | ((f & 2u) ? 0x10u : 0u) | ((f & 4u) ? 0x100u : 0u) | ((f & 8u) ? 0x1000u : 0u);
            status |= f;
        }
        if constexpr (Dest != 0 && Push)
            pushFlag(c, mac, status, 0u, 1u);
        (void)mac;
        (void)status;
    }

    // Lane writes are one 16-byte blend + store: separate 4-byte stores followed by the next
    // instruction's 16-byte load of the same register would defeat store forwarding.
    template <int Dest>
    constexpr int blendMask()
    {
        return ((Dest >> 3) & 1) | (((Dest >> 2) & 1) << 1) | (((Dest >> 1) & 1) << 2) | ((Dest & 1) << 3);
    }

    template <int Dest>
    PS2X_AOT_INLINE void store(float *dst, const float *r)
    {
        if constexpr (Dest == 15)
            _mm_storeu_ps(dst, _mm_loadu_ps(r));
        else if constexpr (Dest != 0)
            _mm_storeu_ps(dst, _mm_blend_ps(_mm_loadu_ps(dst), _mm_loadu_ps(r), blendMask<Dest>()));
    }

    template <int Dest>
    PS2X_AOT_INLINE void storeWords(uint8_t *dst, const void *src)
    {
        float *d = reinterpret_cast<float *>(dst);
        const float *sp = static_cast<const float *>(src);
        if constexpr (Dest == 15)
            _mm_storeu_ps(d, _mm_loadu_ps(sp));
        else if constexpr (Dest != 0)
            _mm_storeu_ps(d, _mm_blend_ps(_mm_loadu_ps(d), _mm_loadu_ps(sp), blendMask<Dest>()));
    }

    template <int Dest>
    PS2X_AOT_INLINE void load(Ctx &c, uint32_t qw, float *dst)
    {
        const uint8_t *src = c.data + ((qw * 16u) & c.dataMask);
        if constexpr ((Dest & 8) != 0) std::memcpy(&dst[0], src + 0, 4);
        if constexpr ((Dest & 4) != 0) std::memcpy(&dst[1], src + 4, 4);
        if constexpr ((Dest & 2) != 0) std::memcpy(&dst[2], src + 8, 4);
        if constexpr ((Dest & 1) != 0) std::memcpy(&dst[3], src + 12, 4);
    }

    template <int Dest>
    PS2X_AOT_INLINE void loadD(const uint8_t *data, uint32_t mask, uint32_t qw, float *dst)
    {
        const uint8_t *src = data + ((qw * 16u) & mask);
        if constexpr (Dest == 15)
            std::memcpy(dst, src, 16);
        else
        {
            if constexpr ((Dest & 8) != 0) std::memcpy(&dst[0], src + 0, 4);
            if constexpr ((Dest & 4) != 0) std::memcpy(&dst[1], src + 4, 4);
            if constexpr ((Dest & 2) != 0) std::memcpy(&dst[2], src + 8, 4);
            if constexpr ((Dest & 1) != 0) std::memcpy(&dst[3], src + 12, 4);
        }
    }

    template <int Dest>
    constexpr uint32_t firstLane()
    {
        return (Dest & 8) ? 0u : (Dest & 4) ? 1u : (Dest & 2) ? 2u : 3u;
    }

    PS2X_AOT_INLINE int32_t branchVi(const Ctx &c, uint8_t r)
    {
        if (r == 0u)
            return 0;
        if (c.backupValid && c.backupReg == r)
            return c.backupVal;
        return c.st->vi[r];
    }

    // ---- 4-wide (SSE2) operand/result normalisation, identical to nop()/nres() per lane.
    // Compiled VU1 code runs with MXCSR DAZ|FTZ (see vu1fast::run): denormal inputs read as
    // signed zero and denormal results flush to signed zero, as on the VU. What is left of the
    // VU operand rule is exponent 0xFF (inf/NaN) -> +-max magnitude, keeping the sign.
    PS2X_AOT_INLINE __m128 nop4(__m128 v)
    {
        const __m128 signMask = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(0x80000000u)));
        const __m128 maxMag = _mm_castsi128_ps(_mm_set1_epi32(0x7F7FFFFF));
        // minps returns the second operand when the first is NaN: NaN magnitudes become max.
        const __m128 mag = _mm_min_ps(_mm_andnot_ps(signMask, v), maxMag);
        return _mm_or_ps(mag, _mm_and_ps(v, signMask));
    }

    // movemask gives lane x in bit 0; VU flag masks keep x in bit 3.
    constexpr uint8_t kRev4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};

    template <int Dest, bool Push>
    PS2X_AOT_INLINE __m128 nres4(Ctx &c, __m128 v)
    {
        if constexpr (!(Dest != 0 && Push))
            return nop4(v); // results: only overflow to inf needs clamping (FTZ handles underflow)
        else
        {
        const __m128i b = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i sign = _mm_and_si128(b, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        const __m128i mag = _mm_and_si128(b, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i e = _mm_and_si128(b, expMask);
        const __m128i zero = _mm_cmpeq_epi32(mag, _mm_setzero_si128());
        const __m128i den = _mm_andnot_si128(zero, _mm_cmpeq_epi32(e, _mm_setzero_si128()));
        const __m128i ov = _mm_cmpeq_epi32(e, expMask);
        __m128i r = _mm_or_si128(_mm_andnot_si128(den, b), _mm_and_si128(den, sign));
        r = _mm_or_si128(_mm_andnot_si128(ov, r),
                         _mm_and_si128(ov, _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF))));
        if constexpr (Dest != 0 && Push)
        {
            const uint32_t z = kRev4[_mm_movemask_ps(_mm_castsi128_ps(_mm_or_si128(zero, den)))] & Dest;
            const uint32_t sg = kRev4[_mm_movemask_ps(_mm_castsi128_ps(sign))] & Dest;
            const uint32_t u = kRev4[_mm_movemask_ps(_mm_castsi128_ps(den))] & Dest;
            const uint32_t o = kRev4[_mm_movemask_ps(_mm_castsi128_ps(ov))] & Dest;
            const uint32_t mac = z | (sg << 4) | (u << 8) | (o << 12);
            const uint32_t status = (z ? 1u : 0u) | (sg ? 2u : 0u) | (u ? 4u : 0u) | (o ? 8u : 0u);
            pushFlag(c, mac, status, 0u, 1u);
        }
        return _mm_castsi128_ps(r);
        }
    }

    // Upper FMAC-style arithmetic. Kind: 0 ADD 1 SUB 2 MADD 3 MSUB 4 MUL 5 MAX
    // 6 MINI 7 OPMSUB 8 OPMULA. Src: 0 vt, 1 vt[bc], 2 Q, 3 I.
    // Clean: bit 0 vs, bit 1 vt, bit 2 acc already hold normalised values (no denormal/inf/NaN
    // in the lanes that matter), so nop4() on them is the identity and is skipped.
    template <int Kind, int Src, int Bc, int Dest, int Fs, int Ft, bool Flags = true, int Clean = 0>
    PS2X_AOT_INLINE void arith(Ctx &c, float r[4])
    {
        const VU1State &s = *c.st;
        const __m128 vsRaw = _mm_loadu_ps(s.vf[Fs]);
        const __m128 vs = (Clean & 1) ? vsRaw : nop4(vsRaw);
        __m128 vt = _mm_setzero_ps();
        if constexpr (Src <= 1 || Kind >= 7)
        {
            const __m128 vtRaw = _mm_loadu_ps(s.vf[Ft]);
            vt = (Clean & 2) ? vtRaw : nop4(vtRaw);
        }
        __m128 bv;
        if constexpr (Src == 0)
            bv = vt;
        else if constexpr (Src == 1)
            bv = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(Bc, Bc, Bc, Bc));
        else if constexpr (Src == 2)
            bv = nop4(_mm_set1_ps(s.q));
        else
            bv = nop4(_mm_set1_ps(s.i));

        __m128 res;
        if constexpr (Kind == 0) res = _mm_add_ps(vs, bv);
        else if constexpr (Kind == 1) res = _mm_sub_ps(vs, bv);
        else if constexpr (Kind == 2) res = _mm_add_ps((Clean & 4) ? _mm_loadu_ps(s.acc) : nop4(_mm_loadu_ps(s.acc)), _mm_mul_ps(vs, bv));
        else if constexpr (Kind == 3) res = _mm_sub_ps((Clean & 4) ? _mm_loadu_ps(s.acc) : nop4(_mm_loadu_ps(s.acc)), _mm_mul_ps(vs, bv));
        else if constexpr (Kind == 4) res = _mm_mul_ps(vs, bv);
        else if constexpr (Kind == 5) res = _mm_max_ps(vs, bv);   // vs > b ? vs : b
        else if constexpr (Kind == 6) res = _mm_min_ps(vs, bv);   // vs < b ? vs : b
        else
        {
            const __m128 a = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1)); // vs.y vs.z vs.x
            const __m128 t = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2)); // vt.z vt.x vt.y
            res = _mm_mul_ps(a, t);
            if constexpr (Kind == 7)
                res = _mm_sub_ps((Clean & 4) ? _mm_loadu_ps(s.acc) : nop4(_mm_loadu_ps(s.acc)), res);
            res = _mm_and_ps(res, _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1))); // w = 0
        }
        if constexpr (Kind != 5 && Kind != 6)
            res = nres4<Dest, Flags>(c, res);
        else
        {
            // MAX/MINI hand back an operand: flush a denormal one explicitly.
            const __m128i b = _mm_castps_si128(res);
            const __m128i den = _mm_cmpeq_epi32(_mm_and_si128(b, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
            res = _mm_castsi128_ps(_mm_andnot_si128(_mm_andnot_si128(_mm_set1_epi32(static_cast<int>(0x80000000u)), den), b));
        }
        _mm_storeu_ps(r, res);
    }

    template <int Scale, int Fs>
    PS2X_AOT_INLINE void itof(Ctx &c, float r[4])
    {
        // Powers of two: multiplying by the reciprocal is exact, like the division.
        constexpr float kInv[4] = {1.0f, 1.0f / 16.0f, 1.0f / 4096.0f, 1.0f / 32768.0f};
        const __m128 f = _mm_cvtepi32_ps(_mm_loadu_si128(reinterpret_cast<const __m128i *>(c.st->vf[Fs])));
        _mm_storeu_ps(r, Scale == 0 ? f : _mm_mul_ps(f, _mm_set1_ps(kInv[Scale])));
    }

    template <int Scale, int Fs>
    PS2X_AOT_INLINE void ftoiOp(Ctx &c, float r[4])
    {
        constexpr float kMul[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
        __m128 v = nop4(_mm_loadu_ps(c.st->vf[Fs]));
        if constexpr (Scale != 0)
            v = _mm_mul_ps(v, _mm_set1_ps(kMul[Scale])); // exact (power of two); overflow -> inf saturates below
        // cvttps gives 0x80000000 for out-of-range; positive overflow must give 0x7FFFFFFF.
        const __m128i t = _mm_cvttps_epi32(v);
        const __m128i posOv = _mm_castps_si128(_mm_cmpge_ps(v, _mm_set1_ps(2147483648.0f)));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(r), _mm_xor_si128(t, posOv)); // 0x80000000 ^ ~0 = 0x7FFFFFFF
    }

    template <int Fs>
    PS2X_AOT_INLINE void absOp(Ctx &c, float r[4])
    {
        const __m128 v = nop4(_mm_loadu_ps(c.st->vf[Fs]));
        _mm_storeu_ps(r, _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))));
    }

    template <int Fs, int Ft>
    PS2X_AOT_INLINE void clip(Ctx &c)
    {
        const float *vs = c.st->vf[Fs];
        uint32_t wBits;
        std::memcpy(&wBits, &c.st->vf[Ft][3], 4);
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        auto exceeds = [limit](float v, uint32_t signMask)
        {
            uint32_t bits;
            std::memcpy(&bits, &v, 4);
            bits ^= signMask;
            int32_t ordered;
            std::memcpy(&ordered, &bits, 4);
            return ordered > limit;
        };
        uint32_t f = 0u;
        if (exceeds(vs[0], 0u)) f |= 0x01u;
        if (exceeds(vs[0], 0x80000000u)) f |= 0x02u;
        if (exceeds(vs[1], 0u)) f |= 0x04u;
        if (exceeds(vs[1], 0x80000000u)) f |= 0x08u;
        if (exceeds(vs[2], 0u)) f |= 0x10u;
        if (exceeds(vs[2], 0x80000000u)) f |= 0x20u;
        c.workingClip = ((c.workingClip << 6) | f) & 0xFFFFFFu;
        pushFlag(c, 0u, 0u, c.workingClip, 2u);
    }

    // ---- Register-value forms. Block functions keep the VF registers and ACC they use in __m128
    // locals for the whole block (written back at its end): with no type-based alias analysis in
    // MSVC, every store through a pointer forced the register file to be reloaded from memory.
    template <int Dest>
    PS2X_AOT_INLINE __m128 blendV(__m128 old, __m128 val)
    {
        if constexpr (Dest == 15)
            return val;
        else if constexpr (Dest == 0)
            return old;
        else
            return _mm_blend_ps(old, val, blendMask<Dest>());
    }

    template <int Lane>
    PS2X_AOT_INLINE float laneV(__m128 v)
    {
        return _mm_cvtss_f32(_mm_shuffle_ps(v, v, _MM_SHUFFLE(Lane, Lane, Lane, Lane)));
    }

    template <int Kind, int Src, int Bc, int Dest, bool Flags = true, int Clean = 0>
    PS2X_AOT_INLINE __m128 arithV(Ctx &c, __m128 vsRaw, __m128 vtRaw, __m128 accRaw)
    {
        const VU1State &s = *c.st;
        const __m128 vs = (Clean & 1) ? vsRaw : nop4(vsRaw);
        __m128 vt = _mm_setzero_ps();
        if constexpr (Src <= 1 || Kind >= 7)
            vt = (Clean & 2) ? vtRaw : nop4(vtRaw);
        __m128 bv;
        if constexpr (Src == 0)
            bv = vt;
        else if constexpr (Src == 1)
            bv = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(Bc, Bc, Bc, Bc));
        else if constexpr (Src == 2)
            bv = nop4(_mm_set1_ps(s.q));
        else
            bv = nop4(_mm_set1_ps(s.i));
        const __m128 acc = (Clean & 4) ? accRaw : nop4(accRaw);

        __m128 res;
        if constexpr (Kind == 0) res = _mm_add_ps(vs, bv);
        else if constexpr (Kind == 1) res = _mm_sub_ps(vs, bv);
        else if constexpr (Kind == 2) res = _mm_add_ps(acc, _mm_mul_ps(vs, bv));
        else if constexpr (Kind == 3) res = _mm_sub_ps(acc, _mm_mul_ps(vs, bv));
        else if constexpr (Kind == 4) res = _mm_mul_ps(vs, bv);
        else if constexpr (Kind == 5) res = _mm_max_ps(vs, bv);
        else if constexpr (Kind == 6) res = _mm_min_ps(vs, bv);
        else
        {
            const __m128 a = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));
            const __m128 t = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
            res = _mm_mul_ps(a, t);
            if constexpr (Kind == 7)
                res = _mm_sub_ps(acc, res);
            res = _mm_and_ps(res, _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1)));
        }
        if constexpr (Kind != 5 && Kind != 6)
            res = nres4<Dest, Flags>(c, res);
        else
        {
            const __m128i b = _mm_castps_si128(res);
            const __m128i den = _mm_cmpeq_epi32(_mm_and_si128(b, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
            res = _mm_castsi128_ps(_mm_andnot_si128(_mm_andnot_si128(_mm_set1_epi32(static_cast<int>(0x80000000u)), den), b));
        }
        return res;
    }

    template <int Scale>
    PS2X_AOT_INLINE __m128 itofV(__m128 v)
    {
        constexpr float kInv[4] = {1.0f, 1.0f / 16.0f, 1.0f / 4096.0f, 1.0f / 32768.0f};
        const __m128 f = _mm_cvtepi32_ps(_mm_castps_si128(v));
        return Scale == 0 ? f : _mm_mul_ps(f, _mm_set1_ps(kInv[Scale]));
    }

    template <int Scale>
    PS2X_AOT_INLINE __m128 ftoiV(__m128 raw)
    {
        constexpr float kMul[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
        __m128 v = nop4(raw);
        if constexpr (Scale != 0)
            v = _mm_mul_ps(v, _mm_set1_ps(kMul[Scale]));
        const __m128i t = _mm_cvttps_epi32(v);
        const __m128i posOv = _mm_castps_si128(_mm_cmpge_ps(v, _mm_set1_ps(2147483648.0f)));
        return _mm_castsi128_ps(_mm_xor_si128(t, posOv));
    }

    PS2X_AOT_INLINE __m128 absV(__m128 raw)
    {
        return _mm_and_ps(nop4(raw), _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    }

    PS2X_AOT_INLINE void clipV(Ctx &c, __m128 fs, __m128 ft)
    {
        float vs[4], vt[4];
        _mm_storeu_ps(vs, fs);
        _mm_storeu_ps(vt, ft);
        uint32_t wBits;
        std::memcpy(&wBits, &vt[3], 4);
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        auto exceeds = [limit](float v, uint32_t signMask)
        {
            uint32_t bits;
            std::memcpy(&bits, &v, 4);
            bits ^= signMask;
            int32_t ordered;
            std::memcpy(&ordered, &bits, 4);
            return ordered > limit;
        };
        uint32_t f = 0u;
        if (exceeds(vs[0], 0u)) f |= 0x01u;
        if (exceeds(vs[0], 0x80000000u)) f |= 0x02u;
        if (exceeds(vs[1], 0u)) f |= 0x04u;
        if (exceeds(vs[1], 0x80000000u)) f |= 0x08u;
        if (exceeds(vs[2], 0u)) f |= 0x10u;
        if (exceeds(vs[2], 0x80000000u)) f |= 0x20u;
        c.workingClip = ((c.workingClip << 6) | f) & 0xFFFFFFu;
        pushFlag(c, 0u, 0u, c.workingClip, 2u);
    }

    template <int Dest>
    PS2X_AOT_INLINE __m128 loadV(const uint8_t *data, uint32_t mask, uint32_t qw, __m128 old)
    {
        return blendV<Dest>(old, _mm_loadu_ps(reinterpret_cast<const float *>(data + ((qw * 16u) & mask))));
    }

    template <int Dest>
    PS2X_AOT_INLINE void storeV(uint8_t *dst, __m128 v)
    {
        float *d = reinterpret_cast<float *>(dst);
        if constexpr (Dest == 15)
            _mm_storeu_ps(d, v);
        else if constexpr (Dest != 0)
            _mm_storeu_ps(d, _mm_blend_ps(_mm_loadu_ps(d), v, blendMask<Dest>()));
    }

    inline void divOp(Ctx &c, int kind /*0 DIV 1 SQRT 2 RSQRT*/, float numRaw, float radRaw)
    {
        const float num = nop(numRaw);
        const float radicand = nop(radRaw);
        float q;
        uint32_t di = 0u;
        uint32_t latency = 7u;
        if (kind == 1)
        {
            q = std::sqrt(std::fabs(radicand));
            di = radicand < 0.0f ? 0x10u : 0u;
        }
        else
        {
            const float den = kind == 0 ? radicand : std::sqrt(std::fabs(radicand));
            di = (kind == 2 && radicand < 0.0f) ? 0x10u : 0u;
            if (kind == 2)
                latency = 13u;
            if (den == 0.0f)
            {
                di = num == 0.0f ? 0x10u : 0x20u;
                const bool neg = kind == 0 ? (std::signbit(num) != std::signbit(den)) : std::signbit(num);
                q = neg ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
            }
            else
                q = num / den;
            nres(q);
        }
        c.qPending = true;
        c.qReady = c.cyc + latency;
        c.qValue = q;
        c.qDi = di;
    }
}

#define PS2X_VU1_AOT_REGISTER(hash, fn) \
    static ::ps2x::vu1aot::Registrar g_vu1aot_registrar_##fn(hash, fn)
#define PS2X_VU1_AOT_REGISTER_OVERLAY(offset, count, hash, fn) \
    static ::ps2x::vu1aot::Registrar g_vu1aot_registrar_##fn(offset, count, hash, fn)

#endif
