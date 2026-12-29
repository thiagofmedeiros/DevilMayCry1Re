// Fast VU1 micro-mode executor. See include/runtime/ps2_vu1_fast.h.
//
// Semantics follow VU1Interpreter (ps2_vu1_upper.cpp / ps2_vu1_lower.cpp);
// only the bookkeeping differs: results are written immediately (the VU
// interlocks on data hazards, and the stall is modelled from per-register
// readiness), flags go through a small FIFO with the FMAC latency, and
// XGKICK packets are copied out at issue.
#include "runtime/ps2_vu1_fast.h"
#include "runtime/ps2_vu1_aot.h"
#include "runtime/ps2_vu1.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/ps2_gif_arbiter.h"

#include <algorithm>
#include <filesystem>
#include <unordered_map>
#include <cfenv>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace ps2x::vu1fast
{
namespace
{
    constexpr uint32_t kFmacLatency = 4u;

    inline uint8_t laneBit(uint32_t c) { return static_cast<uint8_t>(1u << (3u - c)); }

    inline float normalizeOperand(float v)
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

    // Clamp a result like VU1Interpreter::normalizeResult and return its
    // Z/S/U/O lane flags (bit0..3).
    inline uint32_t normalizeResult(float &v)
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

    inline int32_t floatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    inline int16_t imm11(uint32_t i) { return static_cast<int16_t>(static_cast<int32_t>(i << 21) >> 21); }

    // ---------------------------------------------------------------- decode
    enum UKind : uint8_t
    {
        U_NOP, U_ADD, U_SUB, U_MADD, U_MSUB, U_MUL, U_MAX, U_MINI, U_OPMSUB, U_OPMULA,
        U_ITOF, U_FTOI, U_ABS, U_CLIP, U_BAD
    };
    enum USrc : uint8_t { S_VT, S_BC, S_Q, S_I };

    enum LKind : uint8_t
    {
        L_NOP, L_LQ, L_SQ, L_ILW, L_ISW, L_IADDIU, L_ISUBIU,
        L_FCEQ, L_FCAND, L_FCOR, L_FSEQ, L_FSAND, L_FSOR, L_FMEQ, L_FMAND, L_FMOR, L_FCGET,
        L_B, L_BAL, L_JR, L_JALR, L_IBEQ, L_IBNE, L_IBLTZ, L_IBGTZ, L_IBLEZ, L_IBGEZ,
        L_IADD, L_ISUB, L_IADDI, L_IAND, L_IOR,
        L_MOVE, L_MR32, L_LQI, L_SQI, L_LQD, L_SQD, L_DIV, L_SQRT, L_RSQRT, L_WAITQ,
        L_MTIR, L_MFIR, L_ILWR, L_ISWR, L_XTOP, L_XITOP, L_XGKICK,
        L_BAD
    };

    struct VfRead
    {
        uint8_t reg;
        uint8_t lanes;
    };

    struct Pair
    {
        // upper
        UKind uk = U_NOP;
        USrc src = S_VT;
        bool toAcc = false;
        bool fmacFlags = false;
        uint8_t dest = 0, fs = 0, ft = 0, fd = 0, bc = 0, scale = 0;
        // lower
        LKind lk = L_NOP;
        uint8_t ldest = 0, lfs = 0, lft = 0, vis = 0, vit = 0, vid = 0, fsf = 0, ftf = 0;
        int32_t imm = 0;
        uint32_t imm24 = 0;
        bool ibit = false, ebit = false, dbit = false, tbit = false;
        float iValue = 0.0f;
        // timing
        VfRead reads[4]{};
        uint8_t nReads = 0;
        uint16_t viReads = 0;
        uint8_t vfWriteReg[2]{};
        uint8_t vfWriteLanes[2]{};
        uint8_t vfWriteLat[2]{};
        uint8_t viWriteReg = 0;
        uint8_t viWriteLat = 0;
        bool ialuBranchDelay = false;
        bool fdiv = false;
        bool waitq = false;
        uint8_t qLatency = 0;
        bool lowerReadsUpperDest = false;
        bool supported = true;
    };

    void addRead(Pair &p, uint8_t reg, uint8_t lanes)
    {
        if (reg == 0u || lanes == 0u || p.nReads >= 4u)
            return;
        p.reads[p.nReads++] = {reg, lanes};
    }

    void decodeUpper(Pair &p, uint32_t u)
    {
        p.dest = static_cast<uint8_t>((u >> 21) & 0xFu);
        p.ft = static_cast<uint8_t>((u >> 16) & 0x1Fu);
        p.fs = static_cast<uint8_t>((u >> 11) & 0x1Fu);
        p.fd = static_cast<uint8_t>((u >> 6) & 0x1Fu);
        const uint8_t op = static_cast<uint8_t>(u & 0x3Fu);
        p.ibit = (u >> 31) & 1u;
        p.ebit = (u >> 30) & 1u;
        p.dbit = (u >> 28) & 1u;
        p.tbit = (u >> 27) & 1u;

        auto arith = [&](UKind k, USrc s, uint8_t bc, bool acc)
        {
            p.uk = k;
            p.src = s;
            p.bc = bc;
            p.toAcc = acc;
            p.fmacFlags = (k != U_MAX && k != U_MINI);
            addRead(p, p.fs, (k == U_OPMSUB || k == U_OPMULA) ? 0xEu : p.dest);
            if (s == S_VT)
                addRead(p, p.ft, (k == U_OPMSUB || k == U_OPMULA) ? 0xEu : p.dest);
            else if (s == S_BC)
                addRead(p, p.ft, laneBit(bc));
            if (!acc)
            {
                p.vfWriteReg[0] = p.fd;
                p.vfWriteLanes[0] = p.dest;
                p.vfWriteLat[0] = kFmacLatency;
            }
        };

        if (op < 0x3Cu)
        {
            const uint8_t bc = op & 3u;
            if (op <= 0x03u) return arith(U_ADD, S_BC, bc, false);
            if (op <= 0x07u) return arith(U_SUB, S_BC, bc, false);
            if (op <= 0x0Bu) return arith(U_MADD, S_BC, bc, false);
            if (op <= 0x0Fu) return arith(U_MSUB, S_BC, bc, false);
            if (op <= 0x13u) return arith(U_MAX, S_BC, bc, false);
            if (op <= 0x17u) return arith(U_MINI, S_BC, bc, false);
            if (op <= 0x1Bu) return arith(U_MUL, S_BC, bc, false);
            switch (op)
            {
            case 0x1C: return arith(U_MUL, S_Q, 0, false);
            case 0x1D: return arith(U_MAX, S_I, 0, false);
            case 0x1E: return arith(U_MUL, S_I, 0, false);
            case 0x1F: return arith(U_MINI, S_I, 0, false);
            case 0x20: return arith(U_ADD, S_Q, 0, false);
            case 0x21: return arith(U_MADD, S_Q, 0, false);
            case 0x22: return arith(U_ADD, S_I, 0, false);
            case 0x23: return arith(U_MADD, S_I, 0, false);
            case 0x24: return arith(U_SUB, S_Q, 0, false);
            case 0x25: return arith(U_MSUB, S_Q, 0, false);
            case 0x26: return arith(U_SUB, S_I, 0, false);
            case 0x27: return arith(U_MSUB, S_I, 0, false);
            case 0x28: return arith(U_ADD, S_VT, 0, false);
            case 0x29: return arith(U_MADD, S_VT, 0, false);
            case 0x2A: return arith(U_MUL, S_VT, 0, false);
            case 0x2B: return arith(U_MAX, S_VT, 0, false);
            case 0x2C: return arith(U_SUB, S_VT, 0, false);
            case 0x2D: return arith(U_MSUB, S_VT, 0, false);
            case 0x2E: return arith(U_OPMSUB, S_VT, 0, false);
            case 0x2F: return arith(U_MINI, S_VT, 0, false);
            default:
                p.uk = U_BAD;
                return;
            }
        }

        const uint8_t sp = static_cast<uint8_t>((u & 3u) | ((u >> 4) & 0x7Cu));
        const uint8_t bc = sp & 3u;
        auto toFt = [&](UKind k, uint8_t scale)
        {
            p.uk = k;
            p.scale = scale;
            addRead(p, p.fs, p.dest);
            p.vfWriteReg[0] = p.ft;
            p.vfWriteLanes[0] = p.dest;
            p.vfWriteLat[0] = kFmacLatency;
        };
        if (sp <= 0x03u) return arith(U_ADD, S_BC, bc, true);
        if (sp <= 0x07u) return arith(U_SUB, S_BC, bc, true);
        if (sp <= 0x0Bu) return arith(U_MADD, S_BC, bc, true);
        if (sp <= 0x0Fu) return arith(U_MSUB, S_BC, bc, true);
        if (sp <= 0x13u) return toFt(U_ITOF, sp & 3u);
        if (sp <= 0x17u) return toFt(U_FTOI, sp & 3u);
        if (sp <= 0x1Bu) return arith(U_MUL, S_BC, bc, true);
        switch (sp)
        {
        case 0x1C: return arith(U_MUL, S_Q, 0, true);
        case 0x1D: return toFt(U_ABS, 0);
        case 0x1E: return arith(U_MUL, S_I, 0, true);
        case 0x1F:
            p.uk = U_CLIP;
            addRead(p, p.fs, 0xEu);
            addRead(p, p.ft, 0x1u);
            return;
        case 0x20: return arith(U_ADD, S_Q, 0, true);
        case 0x21: return arith(U_MADD, S_Q, 0, true);
        case 0x22: return arith(U_ADD, S_I, 0, true);
        case 0x23: return arith(U_MADD, S_I, 0, true);
        case 0x24: return arith(U_SUB, S_Q, 0, true);
        case 0x25: return arith(U_MSUB, S_Q, 0, true);
        case 0x26: return arith(U_SUB, S_I, 0, true);
        case 0x27: return arith(U_MSUB, S_I, 0, true);
        case 0x28: return arith(U_ADD, S_VT, 0, true);
        case 0x29: return arith(U_MADD, S_VT, 0, true);
        case 0x2A: return arith(U_MUL, S_VT, 0, true);
        case 0x2C: return arith(U_SUB, S_VT, 0, true);
        case 0x2D: return arith(U_MSUB, S_VT, 0, true);
        case 0x2E: return arith(U_OPMULA, S_VT, 0, true);
        case 0x2F:
        case 0x30:
            p.uk = U_NOP;
            return;
        default:
            p.uk = U_BAD;
            return;
        }
    }

    void decodeLower(Pair &p, uint32_t l)
    {
        p.ldest = static_cast<uint8_t>((l >> 21) & 0xFu);
        p.lft = static_cast<uint8_t>((l >> 16) & 0x1Fu);
        p.lfs = static_cast<uint8_t>((l >> 11) & 0x1Fu);
        p.vit = static_cast<uint8_t>((l >> 16) & 0xFu);
        p.vis = static_cast<uint8_t>((l >> 11) & 0xFu);
        p.vid = static_cast<uint8_t>((l >> 6) & 0xFu);
        p.fsf = static_cast<uint8_t>((l >> 21) & 3u);
        p.ftf = static_cast<uint8_t>((l >> 23) & 3u);
        p.imm = imm11(l);
        p.imm24 = l & 0xFFFFFFu;
        if (l == 0u || l == 0x8000033Cu)
        {
            p.lk = L_NOP;
            return;
        }
        auto rdVi = [&](uint8_t r) { if (r) p.viReads |= static_cast<uint16_t>(1u << r); };
        auto wrVi = [&](uint8_t r, uint8_t lat, bool delay)
        {
            p.viWriteReg = r;
            p.viWriteLat = lat;
            p.ialuBranchDelay = delay;
        };
        auto wrVf = [&](uint8_t r, uint8_t lanes)
        {
            p.vfWriteReg[1] = r;
            p.vfWriteLanes[1] = lanes;
            p.vfWriteLat[1] = 4u;
        };

        const uint8_t opHi = static_cast<uint8_t>((l >> 25) & 0x7Fu);
        switch (opHi)
        {
        case 0x00: p.lk = L_LQ; rdVi(p.vis); wrVf(p.lft, p.ldest); return;
        case 0x01: p.lk = L_SQ; rdVi(p.vit); addRead(p, p.lfs, p.ldest); return;
        case 0x04: p.lk = L_ILW; rdVi(p.vis); wrVi(p.vit, 4, false); return;
        case 0x05: p.lk = L_ISW; rdVi(p.vis); rdVi(p.vit); return;
        case 0x08:
        case 0x09:
            p.lk = opHi == 0x08 ? L_IADDIU : L_ISUBIU;
            p.imm = static_cast<int16_t>((l & 0x7FFu) | ((l >> 10) & 0x7800u));
            rdVi(p.vis);
            wrVi(p.vit, 1, true);
            return;
        case 0x10: p.lk = L_FCEQ; wrVi(1, 1, false); return;
        case 0x12: p.lk = L_FCAND; wrVi(1, 1, false); return;
        case 0x13: p.lk = L_FCOR; wrVi(1, 1, false); return;
        case 0x14:
        case 0x16:
        case 0x17:
            p.lk = opHi == 0x14 ? L_FSEQ : (opHi == 0x16 ? L_FSAND : L_FSOR);
            p.imm = static_cast<int32_t>((((l >> 21) & 0x1u) << 11) | (l & 0x7FFu));
            wrVi(p.vit, 1, false);
            return;
        case 0x18:
        case 0x1A:
        case 0x1B:
            p.lk = opHi == 0x18 ? L_FMEQ : (opHi == 0x1A ? L_FMAND : L_FMOR);
            rdVi(p.vis);
            wrVi(p.vit, 1, false);
            return;
        case 0x1C: p.lk = L_FCGET; wrVi(p.vit, 1, false); return;
        case 0x20: p.lk = L_B; return;
        case 0x21: p.lk = L_BAL; wrVi(p.vit, 1, false); return;
        case 0x24: p.lk = L_JR; rdVi(p.vis); return;
        case 0x25: p.lk = L_JALR; rdVi(p.vis); wrVi(p.vit, 1, false); return;
        case 0x28: p.lk = L_IBEQ; rdVi(p.vis); rdVi(p.vit); return;
        case 0x29: p.lk = L_IBNE; rdVi(p.vis); rdVi(p.vit); return;
        case 0x2C: p.lk = L_IBLTZ; rdVi(p.vis); return;
        case 0x2D: p.lk = L_IBGTZ; rdVi(p.vis); return;
        case 0x2E: p.lk = L_IBLEZ; rdVi(p.vis); return;
        case 0x2F: p.lk = L_IBGEZ; rdVi(p.vis); return;
        case 0x40: break;
        default: p.lk = L_BAD; return;
        }

        const uint8_t direct = static_cast<uint8_t>(l & 0x3Fu);
        switch (direct)
        {
        case 0x30: p.lk = L_IADD; rdVi(p.vis); rdVi(p.vit); wrVi(p.vid, 1, true); return;
        case 0x31: p.lk = L_ISUB; rdVi(p.vis); rdVi(p.vit); wrVi(p.vid, 1, true); return;
        case 0x32:
            p.lk = L_IADDI;
            p.imm = static_cast<int16_t>(static_cast<int32_t>(((l >> 6) & 0x1Fu) << 27) >> 27);
            rdVi(p.vis);
            wrVi(p.vit, 1, true);
            return;
        case 0x34: p.lk = L_IAND; rdVi(p.vis); rdVi(p.vit); wrVi(p.vid, 1, true); return;
        case 0x35: p.lk = L_IOR; rdVi(p.vis); rdVi(p.vit); wrVi(p.vid, 1, true); return;
        default:
            if (direct < 0x3Cu)
            {
                p.lk = L_BAD;
                return;
            }
        }

        const uint8_t sp = static_cast<uint8_t>((l & 3u) | ((l >> 4) & 0x7Cu));
        switch (sp)
        {
        case 0x30: p.lk = L_MOVE; addRead(p, p.lfs, p.ldest); wrVf(p.lft, p.ldest); return;
        case 0x31: p.lk = L_MR32; addRead(p, p.lfs, 0xFu); wrVf(p.lft, p.ldest); return;
        case 0x34:
        case 0x36:
            p.lk = sp == 0x34 ? L_LQI : L_LQD;
            rdVi(p.vis);
            wrVi(p.vis, 1, true);
            wrVf(p.lft, p.ldest);
            return;
        case 0x35:
        case 0x37:
            p.lk = sp == 0x35 ? L_SQI : L_SQD;
            rdVi(p.vit);
            wrVi(p.vit, 1, true);
            addRead(p, p.lfs, p.ldest);
            return;
        case 0x38:
            p.lk = L_DIV;
            p.fdiv = true;
            p.qLatency = 7;
            addRead(p, p.lfs, laneBit(p.fsf));
            addRead(p, p.lft, laneBit(p.ftf));
            return;
        case 0x39:
            p.lk = L_SQRT;
            p.fdiv = true;
            p.qLatency = 7;
            addRead(p, p.lft, laneBit(p.ftf));
            return;
        case 0x3A:
            p.lk = L_RSQRT;
            p.fdiv = true;
            p.qLatency = 13;
            addRead(p, p.lfs, laneBit(p.fsf));
            addRead(p, p.lft, laneBit(p.ftf));
            return;
        case 0x3B: p.lk = L_WAITQ; p.waitq = true; return;
        case 0x3C: p.lk = L_MTIR; addRead(p, p.lfs, laneBit(p.fsf)); wrVi(p.vit, 1, true); return;
        case 0x3D: p.lk = L_MFIR; rdVi(p.vis); wrVf(p.lft, p.ldest); return;
        case 0x3E: p.lk = L_ILWR; rdVi(p.vis); wrVi(p.vit, 4, false); return;
        case 0x3F: p.lk = L_ISWR; rdVi(p.vis); rdVi(p.vit); return;
        case 0x68: p.lk = L_XTOP; wrVi(p.vit, 1, false); return;
        case 0x69: p.lk = L_XITOP; wrVi(p.vit, 1, false); return;
        case 0x6C: p.lk = L_XGKICK; rdVi(p.vis); return;
        default: p.lk = L_BAD; return;
        }
    }

    Pair decodePair(const uint8_t *code, uint32_t pc)
    {
        uint32_t lower, upper;
        std::memcpy(&lower, code + pc, 4);
        std::memcpy(&upper, code + pc + 4, 4);
        Pair p;
        decodeUpper(p, upper);
        const uint8_t upperReads = p.nReads;
        if (p.ibit)
        {
            std::memcpy(&p.iValue, &lower, 4);
            p.iValue = normalizeOperand(p.iValue);
            p.lk = L_NOP;
        }
        else
        {
            decodeLower(p, lower);
        }
        p.supported = p.uk != U_BAD && p.lk != L_BAD;
        // The lower instruction must observe the pre-upper value of the
        // upper's destination register (VU1Interpreter's upperVfShadowReg).
        const uint8_t uw = p.vfWriteReg[0];
        if (uw != 0u && !p.ibit && !p.toAcc)
            for (uint8_t r = upperReads; r < p.nReads; ++r)
                if (p.reads[r].reg == uw)
                    p.lowerReadsUpperDest = true;
        return p;
    }

    // The program in VU1 memory, keyed by the VU1 code generation counter.
    struct Cache
    {
        const uint8_t *code = nullptr;
        uint64_t generation = ~0ull;
        uint32_t size = 0;
        bool decoded = false;
        std::vector<Pair> pairs; // only for the interpreter
        ps2x::vu1aot::Fn aot = nullptr;
    };
    Cache g_cache;

    // Tells code images apart in about a microsecond: games upload code many times per frame.
    uint64_t quickHash(const uint8_t *code, uint32_t size)
    {
        uint64_t h[4] = {0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull};
        for (uint32_t i = 0; i + 32u <= size; i += 32u)
        {
            uint64_t w[4];
            std::memcpy(w, code + i, 32);
            for (int k = 0; k < 4; ++k)
            {
                h[k] = (h[k] ^ w[k]) * 0x9FB21C651E98DF25ull;
                h[k] ^= h[k] >> 32;
            }
        }
        uint64_t r = size;
        for (const uint64_t v : h)
        {
            r = (r ^ v) * 0x9FB21C651E98DF25ull;
            r ^= r >> 29;
        }
        return r;
    }

    // PS2X_VU1_DUMP=1: write every VU1 code image without a compiled version to
    // vu1_dump/<hash>.bin (next to the exe) for tools/gen_vu1_aot.py.
    void dumpImageIfRequested(const uint8_t *code, uint32_t size, bool compiled)
    {
        static const bool dump = std::getenv("PS2X_VU1_DUMP") != nullptr;
        if (!dump || compiled)
            return;
        const uint64_t hash = ps2x::vu1aot::hashCode(code, size);
        std::error_code ec;
        std::filesystem::create_directories("vu1_dump", ec);
        char name[64];
        std::snprintf(name, sizeof(name), "vu1_dump/%016llx.bin", static_cast<unsigned long long>(hash));
        if (std::filesystem::exists(name, ec))
            return;
        if (FILE *f = std::fopen(name, "wb"))
        {
            std::fwrite(code, 1, size, f);
            std::fclose(f);
            std::fprintf(stderr, "[vu1] dumped code image %s\n", name);
        }
    }

    void updateCache(const uint8_t *code, uint32_t codeSize, PS2Memory *memory)
    {
        const uint64_t gen = memory ? memory->getVU1CodeGeneration() : ~0ull - 1;
        if (g_cache.code == code && g_cache.size == codeSize && g_cache.generation == gen && memory)
            return;
        g_cache.code = code;
        g_cache.size = codeSize;
        g_cache.generation = gen;
        g_cache.decoded = false;
        static std::unordered_map<uint64_t, ps2x::vu1aot::Fn> known;
        const auto [it, isNew] = known.try_emplace(quickHash(code, codeSize), nullptr);
        if (isNew)
        {
            it->second = ps2x::vu1aot::findImage(code, codeSize);
            if (!it->second)
                std::fprintf(stderr, "[vu1] code image without a compiled version: slow (PS2X_VU1_DUMP=1 writes it to vu1_dump)\n");
            dumpImageIfRequested(code, codeSize, it->second != nullptr);
        }
        g_cache.aot = it->second;
    }

    const Pair *decodedPairs()
    {
        if (!g_cache.decoded)
        {
            g_cache.decoded = true;
            g_cache.pairs.resize(g_cache.size / 8u);
            for (uint32_t i = 0; i < g_cache.size / 8u; ++i)
                g_cache.pairs[i] = decodePair(g_cache.code, i * 8u);
        }
        return g_cache.pairs.data();
    }

    struct FlagEntry
    {
        uint64_t ready;
        uint32_t mac;
        uint32_t status;
        uint32_t clip;
        uint8_t kind; // 1 = mac/status, 2 = clip
    };

    void submitKick(const uint8_t *data, uint32_t dataSize, uint32_t qwAddr, PS2Memory *memory,
                    std::vector<uint8_t> *sink);
}

void submitKickRaw(const uint8_t *data, uint32_t dataSize, uint32_t qwAddr, PS2Memory *memory,
                   std::vector<uint8_t> *sink)
{
    submitKick(data, dataSize, qwAddr, memory, sink);
}

namespace
{
    void submitKick(const uint8_t *data, uint32_t dataSize, uint32_t qwAddr, PS2Memory *memory,
                    std::vector<uint8_t> *sink)
    {
        // Copy `bytes` from VU memory at `src` (wrapping at dataSize) to dst.
        auto copyWrapped = [&](uint8_t *dst, uint32_t src, uint32_t bytes)
        {
            while (bytes)
            {
                const uint32_t chunk = std::min(bytes, dataSize - src);
                std::memcpy(dst, data + src, chunk);
                dst += chunk;
                bytes -= chunk;
                src = 0;
            }
        };
        static thread_local std::vector<uint8_t> packet(0x10000u);
        uint32_t size = 0;
        uint32_t src = (qwAddr * 16u) % dataSize;
        for (;;)
        {
            if (size + 16u > 0x10000u)
                break;
            copyWrapped(packet.data() + size, src, 16u);
            uint64_t tag;
            std::memcpy(&tag, packet.data() + size, 8);
            size += 16u;
            src = (src + 16u) % dataSize;
            const uint32_t nloop = static_cast<uint32_t>(tag & 0x7FFFu);
            const bool eop = ((tag >> 15) & 1u) != 0u;
            const uint32_t flg = static_cast<uint32_t>((tag >> 58) & 3u);
            uint32_t nreg = static_cast<uint32_t>((tag >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            uint64_t bytes = 0;
            if (flg == 0u)
                bytes = static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (flg == 1u)
                bytes = ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else
                bytes = static_cast<uint64_t>(nloop) * 16u;
            if (size + bytes > 0x10000u)
                break;
            copyWrapped(packet.data() + size, src, static_cast<uint32_t>(bytes));
            size += static_cast<uint32_t>(bytes);
            src = static_cast<uint32_t>((src + bytes) % dataSize);
            if (eop)
                break;
        }
        if (sink)
            sink->insert(sink->end(), packet.begin(), packet.begin() + size);
        else if (memory)
            memory->submitGifPacket(GifPathId::Path1, packet.data(), size);
    }
}

bool enabled()
{
    static const bool on = std::getenv("PS2X_VU1_EXACT") == nullptr;
    return on;
}
} // namespace ps2x::vu1fast

namespace ps2x::vu1aot
{
namespace
{
    struct Image
    {
        uint32_t end; // code bytes the hash covers; ~0: all
        uint64_t hash;
        Fn fn;
    };
    std::vector<Image> &registry()
    {
        static std::vector<Image> images;
        return images;
    }
}

void registerImage(uint64_t hash, Fn fn) { registry().push_back({~0u, hash, fn}); }
void registerOverlay(uint32_t offset, uint32_t count, uint64_t hash, Fn fn) { registry().push_back({offset + count, hash, fn}); }

Fn findImage(const uint8_t *code, uint32_t size)
{
    static const bool off = std::getenv("PS2X_VU1_NO_AOT") != nullptr;
    if (off)
        return nullptr;
    // The longest match: a whole image first, then overlays (one could begin like a shorter one).
    const Image *best = nullptr;
    for (const Image &image : registry())
        if ((image.end == ~0u || image.end <= size) && (!best || image.end > best->end) &&
            hashCode(code, std::min(image.end, size)) == image.hash)
            best = &image;
    return best ? best->fn : nullptr;
}

uint64_t hashCode(const uint8_t *code, uint32_t size)
{
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < size; ++i)
    {
        h ^= code[i];
        h *= 1099511628211ull;
    }
    return h;
}

void submitKick(Ctx &c, uint32_t qwAddr)
{
    ps2x::vu1fast::submitKickRaw(c.data, c.dataSize, qwAddr, c.memory, c.kickSink);
}
} // namespace ps2x::vu1aot

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <thread>
#include <mutex>
#include <map>
#include <atomic>
#include <string>
#include <vector>
#pragma comment(lib, "dbghelp.lib")
namespace
{
    // PS2X_VU1_SAMPLE=1: sample the VU1 thread's instruction pointer (1 kHz) and print the hottest
    // source lines every 10 s. Needs the PDB (DMC1_PROFILE_SYMBOLS=ON).
    // PS2X_THREAD_CPU=1: every 5 s print each tagged thread's CPU time per guest frame. Unlike fps,
    // this barely moves with other load on the machine, so it is the A/B number for speed work.
    void threadCpuNote(const char *tag)
    {
        static const bool on = std::getenv("PS2X_THREAD_CPU") != nullptr;
        if (!on)
            return;
        static std::mutex mu;
        static std::vector<std::pair<const char *, HANDLE>> threads;
        HANDLE th = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th, 0, FALSE, DUPLICATE_SAME_ACCESS);
        std::lock_guard<std::mutex> lock(mu);
        threads.push_back({tag, th});
        static bool started = false;
        if (started)
            return;
        started = true;
        std::thread([]()
        {
            extern std::atomic<uint64_t> g_ps2xGuestVsyncs;
            extern std::atomic<uint64_t> g_ps2xGsFlips;
            uint64_t lastFlips = g_ps2xGsFlips.load();
            auto cpuOf = [](HANDLE h) -> uint64_t
            {
                FILETIME a, b, k, u;
                if (!GetThreadTimes(h, &a, &b, &k, &u))
                    return 0;
                return ((uint64_t(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (uint64_t(u.dwHighDateTime) << 32 | u.dwLowDateTime)) / 10000u; // ms
            };
            std::map<HANDLE, uint64_t> last;
            uint64_t lastVs = g_ps2xGuestVsyncs.load();
            for (;;)
            {
                Sleep(5000);
                const uint64_t vs = g_ps2xGuestVsyncs.load();
                const uint64_t frames = vs - lastVs;
                lastVs = vs;
                const uint64_t flips = g_ps2xGsFlips.load();
                char fb[64];
                std::snprintf(fb, sizeof(fb), " flips/vsync=%.2f", frames ? double(flips - lastFlips) / frames : 0.0);
                lastFlips = flips;
                std::string line = "[perf:threadcpu] frames=" + std::to_string(frames) + fb;
                std::lock_guard<std::mutex> lock(mu);
                for (auto &[t, h] : threads)
                {
                    const uint64_t c = cpuOf(h), d = c - last[h];
                    last[h] = c;
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), " %s=%.2fms", t, frames ? double(d) / frames : 0.0);
                    line += buf;
                }
                std::fprintf(stderr, "%s\n", line.c_str());
            }
        }).detach();
    }

    void vu1SamplerNoteThreadTagged(const char *tag)
    {
        threadCpuNote(tag);
        static const bool on = std::getenv("PS2X_VU1_SAMPLE") != nullptr;
        if (!on)
            return;
        HANDLE th = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th, 0, FALSE, DUPLICATE_SAME_ACCESS);
        std::thread([th, tag]()
        {
            static std::once_flag symOnce;
            std::call_once(symOnce, []() {
                SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS);
                SymInitialize(GetCurrentProcess(), nullptr, TRUE); });
            std::map<uint64_t, uint64_t> hist;
            std::map<std::string, uint64_t> stacks;
            auto symName = [](DWORD64 ip) -> std::string
            {
                char buf[sizeof(SYMBOL_INFO) + 256]{};
                auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
                si->SizeOfStruct = sizeof(SYMBOL_INFO);
                si->MaxNameLen = 255;
                DWORD64 d = 0;
                std::string n = SymFromAddr(GetCurrentProcess(), ip, &d, si) ? si->Name : "?";
                return n.size() > 60 ? n.substr(0, 60) : n;
            };
            auto t0 = std::chrono::steady_clock::now();
            for (;;)
            {
                Sleep(1);
                if (SuspendThread(th) == (DWORD)-1)
                    continue;
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_FULL;
                // Copy the top of the stack while suspended; never allocate while the target is stopped.
                static thread_local uint8_t stackCopy[16384];
                bool okCtx = GetThreadContext(th, &ctx) != 0;
                SIZE_T got = 0;
                if (okCtx)
                    ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(ctx.Rsp), stackCopy, sizeof(stackCopy), &got);
                ResumeThread(th);
                static std::mutex symMu;
                if (okCtx)
                {
                    std::lock_guard<std::mutex> symLock(symMu);
                    ++hist[ctx.Rip];
                    struct Rd { static BOOL CALLBACK read(HANDLE, DWORD64 addr, PVOID buf, DWORD n, LPDWORD outN)
                    {
                        // served from the snapshot when inside it, else live memory
                        return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(addr), buf, n, reinterpret_cast<SIZE_T *>(outN)) ? TRUE : FALSE;
                    } };
                    STACKFRAME64 sf{};
                    sf.AddrPC.Offset = ctx.Rip; sf.AddrPC.Mode = AddrModeFlat;
                    sf.AddrFrame.Offset = ctx.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
                    sf.AddrStack.Offset = ctx.Rsp; sf.AddrStack.Mode = AddrModeFlat;
                    std::string key;
                    for (int k = 0; k < 7 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), th, &sf, &ctx, nullptr,
                                                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr); ++k)
                    {
                        key += (k ? " < " : "") + symName(sf.AddrPC.Offset);
                        if (k == 1)
                        {
                            // caller line: attributes CRT leaf frames (memcpy/memset) to a call site
                            IMAGEHLP_LINE64 li{};
                            li.SizeOfStruct = sizeof(li);
                            DWORD dd = 0;
                            if (SymGetLineFromAddr64(GetCurrentProcess(), sf.AddrPC.Offset - 1, &dd, &li))
                            {
                                const char *f = std::strrchr(li.FileName, '\\');
                                key += "@" + std::string(f ? f + 1 : li.FileName) + ":" + std::to_string(li.LineNumber);
                            }
                        }
                    }
                    ++stacks[key];
                }
                if (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10))
                    continue;
                t0 = std::chrono::steady_clock::now();
                std::lock_guard<std::mutex> symLock(symMu);
                std::map<std::string, uint64_t> byLine, byFn;
                uint64_t total = 0;
                for (auto &[ip, n] : hist)
                {
                    total += n;
                    char buf[sizeof(SYMBOL_INFO) + 256]{};
                    auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
                    si->SizeOfStruct = sizeof(SYMBOL_INFO);
                    si->MaxNameLen = 255;
                    DWORD64 d = 0;
                    std::string fn = SymFromAddr(GetCurrentProcess(), ip, &d, si) ? si->Name : "?";
                    byFn[fn] += n;
                    IMAGEHLP_LINE64 li{};
                    li.SizeOfStruct = sizeof(li);
                    DWORD dd = 0;
                    if (SymGetLineFromAddr64(GetCurrentProcess(), ip, &dd, &li))
                    {
                        const char *f = std::strrchr(li.FileName, '\\');
                        byLine[std::string(f ? f + 1 : li.FileName) + ":" + std::to_string(li.LineNumber)] += n;
                    }
                }
                auto top = [&](std::map<std::string, uint64_t> &m, const char *what, size_t k)
                {
                    std::vector<std::pair<uint64_t, std::string>> v;
                    for (auto &[name, n] : m) v.push_back({n, name});
                    std::sort(v.rbegin(), v.rend());
                    for (size_t i = 0; i < v.size() && i < k; ++i)
                        std::fprintf(stderr, "[sample:%s] %s %5.1f%% %s\n", tag, what, 100.0 * v[i].first / total, v[i].second.c_str());
                };
                top(byFn, "fn", 25);
                top(byLine, "line", 15);
                top(stacks, "stack", 12);
                if (std::getenv("PS2X_SAMPLE_RIP") && std::strcmp(tag, "vu1") == 0)
                {
                    std::vector<std::pair<uint64_t, uint64_t>> v;
                    for (auto &[ip, n] : hist) v.push_back({n, ip});
                    std::sort(v.rbegin(), v.rend());
                    for (size_t i = 0; i < v.size() && i < 80; ++i)
                    {
                        char buf[sizeof(SYMBOL_INFO) + 256]{};
                        auto *si = reinterpret_cast<SYMBOL_INFO *>(buf);
                        si->SizeOfStruct = sizeof(SYMBOL_INFO);
                        si->MaxNameLen = 255;
                        DWORD64 d = 0;
                        const bool ok = SymFromAddr(GetCurrentProcess(), v[i].second, &d, si);
                        std::fprintf(stderr, "[rip] %5.2f%% %s+0x%llx\n", 100.0 * v[i].first / total,
                                     ok ? si->Name : "?", (unsigned long long)d);
                    }
                }
                stacks.clear();
                hist.clear();
            }
        }).detach();
    }
    void vu1SamplerNoteThread()
    {
        static bool started = false;
        if (!started) { started = true; vu1SamplerNoteThreadTagged("vu1"); }
    }
}
void ps2xSamplerNoteThread(const char *tag) { vu1SamplerNoteThreadTagged(tag); }
#else
namespace { void vu1SamplerNoteThread() {} }
void ps2xSamplerNoteThread(const char *) {}
#endif

namespace ps2x::vu1fast
{

Result run(VU1State &st, const uint8_t *code, uint32_t codeSize,
           uint8_t *data, uint32_t dataSize, PS2Memory *memory,
           uint32_t maxCycles, std::vector<uint8_t> *kickSink)
{
    vu1SamplerNoteThread();
    updateCache(code, codeSize, memory);
    static const bool perf = std::getenv("PS2X_PERF") != nullptr;
    const auto perfStart = perf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint64_t pairsRun = 0;
    // The VU rounds toward zero; match VU1Interpreter::run().
    const int previousRounding = std::fegetround();
    std::fesetround(FE_TOWARDZERO);
    if (g_cache.aot && !st.branchPending)
    {
        ps2x::vu1aot::Ctx c;
        c.st = &st;
        c.data = data;
        c.dataSize = dataSize;
        c.dataMask = dataSize - 1u;
        c.memory = memory;
        c.kickSink = kickSink;
        c.budget = maxCycles;
        c.workingClip = st.clip & 0xFFFFFFu;
        static const bool aotPerf = std::getenv("PS2X_PERF") != nullptr;
        const auto t0 = aotPerf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        // DAZ|FTZ: denormals read and write as signed zero, as on the VU (see vu1aot::nop4).
        const unsigned int savedCsr = _mm_getcsr();
        _mm_setcsr(savedCsr | 0x8040u);
        const Result r = g_cache.aot(c, st.pc & (codeSize - 1u));
        _mm_setcsr(savedCsr);
        if (aotPerf)
        {
            static double ns = 0.0;
            static uint64_t cycles = 0, runs = 0;
            static auto window = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            ns += std::chrono::duration<double, std::nano>(now - t0).count();
            cycles += c.cyc;
            ++runs;
            const double w = std::chrono::duration<double>(now - window).count();
            if (w >= 2.0)
            {
                std::fprintf(stderr, "[perf:vu1aot] runs/s=%.0f cycles/s=%.2fM ns/cycle=%.1f busy=%.0f%%\n",
                             runs / w, cycles / w / 1e6, cycles ? ns / cycles : 0.0, 100.0 * ns / 1e9 / w);
                ns = 0.0; cycles = runs = 0; window = now;
            }
        }
        ps2x::vu1aot::commitAll(c);
        if (r == Result::Ended)
            st.ebit = false;
        st.cycles += c.cyc;
        std::fesetround(previousRounding);
        return r;
    }
    const Pair *pairs = decodedPairs();
    const uint32_t pcMask = 0x3FFFu & (codeSize - 1u);
    const uint32_t dataMask = dataSize - 1u;

    uint64_t vfReady[32][4];
    uint64_t viReady[16];
    std::memset(vfReady, 0, sizeof(vfReady));
    std::memset(viReady, 0, sizeof(viReady));

    FlagEntry fifo[16];
    uint32_t fifoHead = 0, fifoTail = 0;
    uint32_t workingClip = st.clip & 0xFFFFFFu;

    bool qPending = false;
    uint64_t qReady = 0;
    float qValue = 0.0f;
    uint32_t qDi = 0;

    bool backupValid = false;
    uint8_t backupReg = 0;
    int32_t backupVal = 0;

    uint64_t cyc = 0;
    Result result = Result::Budget;

    auto commitFlags = [&](uint64_t now)
    {
        while (fifoHead != fifoTail && fifo[fifoHead & 15u].ready <= now)
        {
            const FlagEntry &e = fifo[fifoHead & 15u];
            if (e.kind == 1u)
            {
                st.mac = e.mac;
                const uint32_t cur = e.status & 0xFu;
                st.status = (st.status & 0xFF0u) | cur | (cur << 6);
            }
            else
            {
                st.clip = e.clip;
            }
            ++fifoHead;
        }
        if (qPending && qReady <= now)
        {
            st.q = qValue;
            st.status = (st.status & 0xFCFu) | qDi | (qDi << 6);
            qPending = false;
        }
    };
    auto pushFlag = [&](const FlagEntry &e)
    {
        if (fifoTail - fifoHead >= 16u)
        {
            // should not happen (latency 4); commit the oldest to make room
            commitFlags(fifo[fifoHead & 15u].ready);
        }
        fifo[fifoTail & 15u] = e;
        ++fifoTail;
    };
    auto branchVi = [&](uint8_t r) -> int32_t
    {
        if (r == 0u)
            return 0;
        if (backupValid && backupReg == r)
            return backupVal;
        return st.vi[r];
    };

    while (cyc < maxCycles)
    {
        if (st.pc + 8u > codeSize)
        {
            result = Result::Ended;
            break;
        }
        const Pair &p = pairs[st.pc >> 3];
        if (!p.supported || ((p.dbit && st.dBitEnabled) || (p.tbit && st.tBitEnabled)))
        {
            result = Result::Unsupported;
            break;
        }

        // ---- stall until operands are ready
        uint64_t issue = cyc;
        for (uint8_t r = 0; r < p.nReads; ++r)
        {
            const VfRead &rd = p.reads[r];
            for (uint32_t c = 0; c < 4u; ++c)
                if (rd.lanes & laneBit(c))
                    issue = std::max(issue, vfReady[rd.reg][c]);
        }
        if (p.viReads)
            for (uint32_t r = 1; r < 16u; ++r)
                if (p.viReads & (1u << r))
                    issue = std::max(issue, viReady[r]);
        if ((p.fdiv || p.waitq) && qPending)
            issue = std::max(issue, qReady);
        cyc = issue;
        commitFlags(cyc);

        // ---- upper
        float upperNew[4];
        float shadowOld[4];
        const bool shadow = p.lowerReadsUpperDest;
        uint8_t upperTarget = 0;     // vf reg written by upper (0 = none/acc)
        bool upperToAcc = false;
        float upperRes[4];
        uint8_t upperDest = 0;

        if (p.uk != U_NOP)
        {
            const float *vsRaw = st.vf[p.fs];
            const float *vtRaw = st.vf[p.ft];
            float vs[4], vt[4], acc[4];
            for (uint32_t c = 0; c < 4u; ++c)
            {
                vs[c] = normalizeOperand(vsRaw[c]);
                vt[c] = normalizeOperand(vtRaw[c]);
                acc[c] = normalizeOperand(st.acc[c]);
            }
            float b[4];
            switch (p.src)
            {
            case S_VT: b[0] = vt[0]; b[1] = vt[1]; b[2] = vt[2]; b[3] = vt[3]; break;
            case S_BC: b[0] = b[1] = b[2] = b[3] = vt[p.bc]; break;
            case S_Q: b[0] = b[1] = b[2] = b[3] = normalizeOperand(st.q); break;
            case S_I: b[0] = b[1] = b[2] = b[3] = normalizeOperand(st.i); break;
            }
            float r[4]{};
            bool flags = p.fmacFlags;
            switch (p.uk)
            {
            case U_ADD: for (int c = 0; c < 4; ++c) r[c] = vs[c] + b[c]; break;
            case U_SUB: for (int c = 0; c < 4; ++c) r[c] = vs[c] - b[c]; break;
            case U_MADD: for (int c = 0; c < 4; ++c) r[c] = acc[c] + vs[c] * b[c]; break;
            case U_MSUB: for (int c = 0; c < 4; ++c) r[c] = acc[c] - vs[c] * b[c]; break;
            case U_MUL: for (int c = 0; c < 4; ++c) r[c] = vs[c] * b[c]; break;
            case U_MAX: for (int c = 0; c < 4; ++c) r[c] = vs[c] > b[c] ? vs[c] : b[c]; break;
            case U_MINI: for (int c = 0; c < 4; ++c) r[c] = vs[c] < b[c] ? vs[c] : b[c]; break;
            case U_OPMSUB:
                r[0] = acc[0] - vs[1] * vt[2];
                r[1] = acc[1] - vs[2] * vt[0];
                r[2] = acc[2] - vs[0] * vt[1];
                r[3] = 0.0f;
                break;
            case U_OPMULA:
                r[0] = vs[1] * vt[2];
                r[1] = vs[2] * vt[0];
                r[2] = vs[0] * vt[1];
                r[3] = 0.0f;
                break;
            case U_ITOF:
            {
                static constexpr float kDiv[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
                for (int c = 0; c < 4; ++c)
                {
                    int32_t iv;
                    std::memcpy(&iv, &vsRaw[c], 4);
                    r[c] = static_cast<float>(iv) / kDiv[p.scale];
                }
                flags = false;
                break;
            }
            case U_FTOI:
            {
                static constexpr float kMul[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
                for (int c = 0; c < 4; ++c)
                {
                    const int32_t iv = floatToInt(vs[c], kMul[p.scale]);
                    std::memcpy(&r[c], &iv, 4);
                }
                flags = false;
                break;
            }
            case U_ABS: for (int c = 0; c < 4; ++c) r[c] = std::fabs(vs[c]); flags = false; break;
            case U_CLIP:
            {
                uint32_t wBits;
                std::memcpy(&wBits, &vtRaw[3], 4);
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
                if (exceeds(vsRaw[0], 0u)) f |= 0x01u;
                if (exceeds(vsRaw[0], 0x80000000u)) f |= 0x02u;
                if (exceeds(vsRaw[1], 0u)) f |= 0x04u;
                if (exceeds(vsRaw[1], 0x80000000u)) f |= 0x08u;
                if (exceeds(vsRaw[2], 0u)) f |= 0x10u;
                if (exceeds(vsRaw[2], 0x80000000u)) f |= 0x20u;
                workingClip = ((workingClip << 6) | f) & 0xFFFFFFu;
                pushFlag({cyc + kFmacLatency, 0, 0, workingClip, 2});
                break;
            }
            default:
                break;
            }

            if (p.uk != U_CLIP)
            {
                upperDest = p.dest;
                if (flags)
                {
                    uint32_t mac = 0u, status = 0u;
                    for (uint32_t c = 0; c < 4u; ++c)
                    {
                        const uint8_t lane = laneBit(c);
                        if (!(p.dest & lane))
                            continue;
                        const uint32_t f = normalizeResult(r[c]);
                        if (f & 1u) mac |= lane;
                        if (f & 2u) mac |= static_cast<uint32_t>(lane) << 4;
                        if (f & 4u) mac |= static_cast<uint32_t>(lane) << 8;
                        if (f & 8u) mac |= static_cast<uint32_t>(lane) << 12;
                        status |= f;
                    }
                    if (p.dest)
                        pushFlag({cyc + kFmacLatency, mac, status, 0, 1});
                }
                std::memcpy(upperRes, r, sizeof(r));
                if (p.toAcc)
                    upperToAcc = true;
                else
                    upperTarget = (p.uk == U_ITOF || p.uk == U_FTOI || p.uk == U_ABS) ? p.ft : p.fd;
            }
        }

        // Apply upper (exact engine: upper executes first, lower sees the old
        // value of the upper destination, then the upper value is restored).
        if (upperToAcc)
        {
            for (uint32_t c = 0; c < 4u; ++c)
                if (upperDest & laneBit(c))
                    st.acc[c] = upperRes[c];
        }
        else if (upperTarget != 0u)
        {
            if (shadow)
                std::memcpy(shadowOld, st.vf[upperTarget], 16);
            for (uint32_t c = 0; c < 4u; ++c)
                if (upperDest & laneBit(c))
                    st.vf[upperTarget][c] = upperRes[c];
            if (shadow)
            {
                std::memcpy(upperNew, st.vf[upperTarget], 16);
                std::memcpy(st.vf[upperTarget], shadowOld, 16);
            }
        }
        if (p.ibit)
            st.i = p.iValue;

        // ---- lower
        const bool hadBackup = backupValid;
        const uint8_t viW = p.viWriteReg;
        const int32_t viOld = viW ? st.vi[viW] : 0;
        bool endAfterThis = false;
        auto setBranch = [&](uint32_t target)
        {
            st.branchPending = true;
            st.branchTarget = target & pcMask;
            st.branchDelay = 1;
        };
        auto ld = [&](uint32_t qw, uint8_t reg, uint8_t dest)
        {
            const uint32_t addr = (qw * 16u) & dataMask;
            float tmp[4];
            std::memcpy(tmp, data + addr, 16);
            for (uint32_t c = 0; c < 4u; ++c)
                if (dest & laneBit(c))
                    st.vf[reg][c] = tmp[c];
        };
        auto stq = [&](uint32_t qw, const uint32_t *w, uint8_t dest)
        {
            const uint32_t addr = (qw * 16u) & dataMask;
            for (uint32_t c = 0; c < 4u; ++c)
                if (dest & laneBit(c))
                    std::memcpy(data + addr + c * 4u, &w[c], 4);
        };
        auto firstLane = [](uint8_t dest) -> uint32_t
        {
            return (dest & 8u) ? 0u : (dest & 4u) ? 1u : (dest & 2u) ? 2u : 3u;
        };
        int32_t *vi = st.vi;
        switch (p.lk)
        {
        case L_NOP: break;
        case L_LQ: ld(static_cast<uint32_t>(vi[p.vis] + p.imm), p.lft, p.ldest); break;
        case L_SQ:
        {
            uint32_t w[4];
            std::memcpy(w, st.vf[p.lfs], 16);
            stq(static_cast<uint32_t>(vi[p.vit] + p.imm), w, p.ldest);
            break;
        }
        case L_ILW:
        {
            const uint32_t addr = (static_cast<uint32_t>(vi[p.vis] + p.imm) * 16u) & dataMask;
            uint32_t v;
            std::memcpy(&v, data + addr + firstLane(p.ldest) * 4u, 4);
            if (p.vit) vi[p.vit] = static_cast<int16_t>(v & 0xFFFFu);
            break;
        }
        case L_ISW:
        {
            const uint32_t v = static_cast<uint16_t>(vi[p.vit] & 0xFFFF);
            const uint32_t w[4] = {v, v, v, v};
            stq(static_cast<uint32_t>(vi[p.vis] + p.imm), w, p.ldest);
            break;
        }
        case L_IADDIU: if (p.vit) vi[p.vit] = static_cast<int16_t>(vi[p.vis] + p.imm); break;
        case L_ISUBIU: if (p.vit) vi[p.vit] = static_cast<int16_t>(vi[p.vis] - p.imm); break;
        case L_FCEQ: vi[1] = ((st.clip & 0xFFFFFFu) == p.imm24) ? 1 : 0; break;
        case L_FCAND: vi[1] = ((st.clip & p.imm24) != 0u) ? 1 : 0; break;
        case L_FCOR: vi[1] = ((st.clip | p.imm24) == 0xFFFFFFu) ? 1 : 0; break;
        case L_FSEQ: if (p.vit) vi[p.vit] = ((st.status & 0xFFFu) == static_cast<uint32_t>(p.imm)) ? 1 : 0; break;
        case L_FSAND: if (p.vit) vi[p.vit] = static_cast<int32_t>((st.status & 0xFFFu) & static_cast<uint32_t>(p.imm)); break;
        case L_FSOR: if (p.vit) vi[p.vit] = static_cast<int32_t>((st.status & 0xFFFu) | static_cast<uint32_t>(p.imm)); break;
        case L_FMEQ: if (p.vit) vi[p.vit] = ((st.mac & 0xFFFFu) == static_cast<uint16_t>(vi[p.vis])) ? 1 : 0; break;
        case L_FMAND: if (p.vit) vi[p.vit] = static_cast<int32_t>(st.mac & static_cast<uint16_t>(vi[p.vis])); break;
        case L_FMOR: if (p.vit) vi[p.vit] = static_cast<int32_t>(st.mac | static_cast<uint16_t>(vi[p.vis])); break;
        case L_FCGET: if (p.vit) vi[p.vit] = static_cast<int32_t>(st.clip & 0x0FFFu); break;
        case L_B: setBranch(st.pc + 8u + p.imm * 8); break;
        case L_BAL:
            if (p.vit) vi[p.vit] = static_cast<int32_t>((st.pc + 16u) / 8u);
            setBranch(st.pc + 8u + p.imm * 8);
            break;
        case L_JR: setBranch(static_cast<uint32_t>(static_cast<uint16_t>(branchVi(p.vis))) * 8u); break;
        case L_JALR:
        {
            const uint32_t target = static_cast<uint32_t>(static_cast<uint16_t>(branchVi(p.vis))) * 8u;
            if (p.vit) vi[p.vit] = static_cast<int32_t>((st.pc + 16u) / 8u);
            setBranch(target);
            break;
        }
        case L_IBEQ: if (static_cast<int16_t>(branchVi(p.vis)) == static_cast<int16_t>(branchVi(p.vit))) setBranch(st.pc + 8u + p.imm * 8); break;
        case L_IBNE: if (static_cast<int16_t>(branchVi(p.vis)) != static_cast<int16_t>(branchVi(p.vit))) setBranch(st.pc + 8u + p.imm * 8); break;
        case L_IBLTZ: if (static_cast<int16_t>(branchVi(p.vis)) < 0) setBranch(st.pc + 8u + p.imm * 8); break;
        case L_IBGTZ: if (static_cast<int16_t>(branchVi(p.vis)) > 0) setBranch(st.pc + 8u + p.imm * 8); break;
        case L_IBLEZ: if (static_cast<int16_t>(branchVi(p.vis)) <= 0) setBranch(st.pc + 8u + p.imm * 8); break;
        case L_IBGEZ: if (static_cast<int16_t>(branchVi(p.vis)) >= 0) setBranch(st.pc + 8u + p.imm * 8); break;
        case L_IADD: if (p.vid) vi[p.vid] = static_cast<int16_t>(vi[p.vis] + vi[p.vit]); break;
        case L_ISUB: if (p.vid) vi[p.vid] = static_cast<int16_t>(vi[p.vis] - vi[p.vit]); break;
        case L_IADDI: if (p.vit) vi[p.vit] = static_cast<int16_t>(vi[p.vis] + p.imm); break;
        case L_IAND: if (p.vid) vi[p.vid] = vi[p.vis] & vi[p.vit]; break;
        case L_IOR: if (p.vid) vi[p.vid] = vi[p.vis] | vi[p.vit]; break;
        case L_MOVE:
        {
            float tmp[4];
            std::memcpy(tmp, st.vf[p.lfs], 16);
            for (uint32_t c = 0; c < 4u; ++c)
                if (p.ldest & laneBit(c))
                    st.vf[p.lft][c] = tmp[c];
            break;
        }
        case L_MR32:
        {
            const float *s = st.vf[p.lfs];
            const float tmp[4] = {s[1], s[2], s[3], s[0]};
            for (uint32_t c = 0; c < 4u; ++c)
                if (p.ldest & laneBit(c))
                    st.vf[p.lft][c] = tmp[c];
            break;
        }
        case L_LQI:
            ld(static_cast<uint16_t>(vi[p.vis]), p.lft, p.ldest);
            if (p.vis) vi[p.vis] = static_cast<int16_t>(vi[p.vis] + 1);
            break;
        case L_LQD:
            if (p.vis) vi[p.vis] = static_cast<int16_t>(vi[p.vis] - 1);
            ld(static_cast<uint16_t>(vi[p.vis]), p.lft, p.ldest);
            break;
        case L_SQI:
        {
            uint32_t w[4];
            std::memcpy(w, st.vf[p.lfs], 16);
            stq(static_cast<uint16_t>(vi[p.vit]), w, p.ldest);
            if (p.vit) vi[p.vit] = static_cast<int16_t>(vi[p.vit] + 1);
            break;
        }
        case L_SQD:
        {
            if (p.vit) vi[p.vit] = static_cast<int16_t>(vi[p.vit] - 1);
            uint32_t w[4];
            std::memcpy(w, st.vf[p.lfs], 16);
            stq(static_cast<uint16_t>(vi[p.vit]), w, p.ldest);
            break;
        }
        case L_DIV:
        case L_RSQRT:
        {
            const float num = normalizeOperand(st.vf[p.lfs][p.fsf]);
            const float radicand = normalizeOperand(st.vf[p.lft][p.ftf]);
            const float den = p.lk == L_DIV ? radicand : std::sqrt(std::fabs(radicand));
            uint32_t di = (p.lk == L_RSQRT && radicand < 0.0f) ? 0x10u : 0u;
            float q;
            if (den == 0.0f)
            {
                di = num == 0.0f ? 0x10u : 0x20u;
                const bool neg = p.lk == L_DIV ? (std::signbit(num) != std::signbit(den)) : std::signbit(num);
                q = neg ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
            }
            else
                q = num / den;
            normalizeResult(q);
            qPending = true;
            qReady = cyc + p.qLatency;
            qValue = q;
            qDi = di;
            break;
        }
        case L_SQRT:
        {
            const float v = normalizeOperand(st.vf[p.lft][p.ftf]);
            qPending = true;
            qReady = cyc + p.qLatency;
            qValue = std::sqrt(std::fabs(v));
            qDi = v < 0.0f ? 0x10u : 0u;
            break;
        }
        case L_WAITQ: break;
        case L_MTIR:
        {
            uint32_t bits;
            std::memcpy(&bits, &st.vf[p.lfs][p.fsf], 4);
            if (p.vit) vi[p.vit] = static_cast<int16_t>(bits & 0xFFFFu);
            break;
        }
        case L_MFIR:
        {
            const int32_t v = static_cast<int16_t>(vi[p.vis] & 0xFFFF);
            for (uint32_t c = 0; c < 4u; ++c)
                if (p.ldest & laneBit(c))
                    std::memcpy(&st.vf[p.lft][c], &v, 4);
            break;
        }
        case L_ILWR:
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(vi[p.vis])) * 16u) & dataMask;
            uint32_t v;
            std::memcpy(&v, data + addr + firstLane(p.ldest) * 4u, 4);
            if (p.vit) vi[p.vit] = static_cast<int16_t>(v & 0xFFFFu);
            break;
        }
        case L_ISWR:
        {
            const uint32_t v = static_cast<uint16_t>(vi[p.vit] & 0xFFFF);
            const uint32_t w[4] = {v, v, v, v};
            stq(static_cast<uint16_t>(vi[p.vis]), w, p.ldest);
            break;
        }
        case L_XTOP: if (p.vit) vi[p.vit] = static_cast<int32_t>(st.top & 0x3FFu); break;
        case L_XITOP: if (p.vit) vi[p.vit] = static_cast<int32_t>(st.itop & 0x3FFu); break;
        case L_XGKICK:
            submitKick(data, dataSize, static_cast<uint16_t>(vi[p.vis]), memory, kickSink);
            break;
        default:
            break;
        }

        if (shadow && upperTarget != 0u)
            std::memcpy(st.vf[upperTarget], upperNew, 16);

        // ---- readiness bookkeeping
        for (uint32_t w = 0; w < 2u; ++w)
        {
            const uint8_t reg = p.vfWriteReg[w];
            if (reg == 0u || (w == 0 && upperToAcc))
                continue;
            const uint64_t ready = cyc + p.vfWriteLat[w];
            for (uint32_t c = 0; c < 4u; ++c)
                if (p.vfWriteLanes[w] & laneBit(c))
                    vfReady[reg][c] = ready;
        }
        if (viW != 0u)
            viReady[viW] = cyc + p.viWriteLat;

        // IALU results reach a branch in the next pair one cycle late.
        (void)hadBackup;
        backupValid = false;
        if (viW != 0u && p.ialuBranchDelay)
        {
            backupValid = true;
            backupReg = viW;
            backupVal = viOld;
        }

        st.vf[0][0] = 0.0f;
        st.vf[0][1] = 0.0f;
        st.vf[0][2] = 0.0f;
        st.vf[0][3] = 1.0f;
        st.vi[0] = 0;

        // ---- advance pc
        uint32_t next = st.pc + 8u;
        if (next >= codeSize)
            next = 0u;
        st.pc = next;
        if (st.branchPending)
        {
            if (st.branchDelay == 0u)
            {
                st.pc = st.branchTarget & pcMask;
                st.branchPending = false;
            }
            else
                --st.branchDelay;
        }

        if (st.ebit)
            endAfterThis = true;
        else if (p.ebit)
            st.ebit = true;

        ++cyc;
        ++pairsRun;
        if (endAfterThis)
        {
            result = Result::Ended;
            break;
        }
    }

    // Drain the flag and Q pipelines (the exact engine flushes at program end;
    // on a budget stop it keeps them in flight, which only shifts timing).
    commitFlags(~0ull);
    if (result == Result::Ended)
        st.ebit = false;
    st.cycles += cyc;
    std::fesetround(previousRounding);
    if (perf)
    {
        static double ns = 0.0;
        static uint64_t pairsTotal = 0, cyclesTotal = 0, runs = 0;
        static auto window = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        ns += std::chrono::duration<double, std::nano>(now - perfStart).count();
        pairsTotal += pairsRun;
        cyclesTotal += cyc;
        ++runs;
        const double w = std::chrono::duration<double>(now - window).count();
        if (w >= 2.0)
        {
            std::fprintf(stderr, "[perf:vu1fast] runs/s=%.0f pairs/s=%.2fM cycles/s=%.2fM ns/pair=%.1f busy=%.0f%%\n",
                         runs / w, pairsTotal / w / 1e6, cyclesTotal / w / 1e6, pairsTotal ? ns / pairsTotal : 0.0,
                         100.0 * ns / 1e9 / w);
            ns = 0.0; pairsTotal = cyclesTotal = runs = 0; window = now;
        }
    }
    return result;
}
} // namespace ps2x::vu1fast
