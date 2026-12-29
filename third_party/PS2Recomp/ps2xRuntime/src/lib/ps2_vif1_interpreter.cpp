#include <emmintrin.h>
#include <cstdlib>
#include <cstdio>
#include <chrono>
#include <map>
#include <atomic>
// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include <algorithm>
#include <cstring>

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    uint32_t pendingGifImageQwc(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            uint64_t tagLo = 0u;
            std::memcpy(&tagLo, data + offset, sizeof(tagLo));
            offset += 16u;

            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t payloadBytes = 0u;
            if (flg == 0u) // PACKED
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 16ull;
            }
            else if (flg == 1u) // REGLIST, padded to a quadword
            {
                payloadBytes = static_cast<uint64_t>(nloop) * nreg * 8ull;
                payloadBytes = (payloadBytes + 15ull) & ~15ull;
            }
            else if (flg == kGifFmtImage || flg == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            {
                payloadBytes = static_cast<uint64_t>(nloop) * 16ull;
                const uint64_t availableBytes = sizeBytes - offset;
                if (payloadBytes > availableBytes)
                {
                    return static_cast<uint32_t>((payloadBytes - availableBytes) / 16ull);
                }
            }
            else
            {
                return 0u;
            }

            if (payloadBytes > static_cast<uint64_t>(sizeBytes - offset))
                return 0u;
            offset += static_cast<uint32_t>(payloadBytes);
        }

        return 0u;
    }

    // Returns whether anything changed: games often re-send microcode that is already there, and only a real
    // change may invalidate the VU decode cache.
    bool uploadMicroMemory(uint8_t *micro, uint32_t microSize, uint32_t address,
                           const uint8_t *data, uint32_t size)
    {
        const uint32_t firstSize = std::min(size, microSize - address);
        if (std::memcmp(micro + address, data, firstSize) == 0 &&
            (firstSize == size || std::memcmp(micro, data + firstSize, size - firstSize) == 0))
            return false;
        std::memcpy(micro + address, data, firstSize);
        if (firstSize < size)
            std::memcpy(micro, data + firstSize, size - firstSize);
        return true;
    }
}


namespace
{
    // UNPACK fast path (no mask, mode 0, cl >= wl), specialised per format so the per-element
    // reads are unrolled. Short formats: S broadcasts, V2 writes x y x y, V3 takes w from the
    // next element when it is inside the packet.
    template <uint32_t VL, bool ZX>
    inline uint32_t vifElem(const uint8_t *e)
    {
        if constexpr (VL == 0u)
        {
            uint32_t v;
            std::memcpy(&v, e, 4);
            return v;
        }
        else if constexpr (VL == 1u)
        {
            uint16_t r;
            std::memcpy(&r, e, 2);
            return ZX ? r : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(r)));
        }
        else
            return ZX ? *e : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(*e)));
    }

    template <uint32_t VL, uint32_t LIM, bool ZX>
    void vif1UnpackFast(const uint8_t *src, const uint8_t *end, uint8_t *vuData, uint32_t vuAddr,
                        uint32_t count, uint32_t wl, uint32_t cl, uint32_t bytesPerVector)
    {
        constexpr uint32_t eb = (VL == 0u) ? 4u : (VL == 1u) ? 2u : 1u;
        uint32_t blockBase = vuAddr, cyclePos = 0u;
        for (uint32_t w = 0; w < count; ++w, src += bytesPerVector)
        {
            const uint32_t destVec = (blockBase + cyclePos) & 0x3FFu;
            if (++cyclePos == wl)
            {
                cyclePos = 0u;
                blockBase += cl;
            }
            uint32_t *dst = reinterpret_cast<uint32_t *>(vuData + destVec * 16u);
            if constexpr (VL == 0u && LIM == 4u)
                std::memcpy(dst, src, 16);
            else if constexpr (LIM == 1u)
                dst[0] = dst[1] = dst[2] = dst[3] = vifElem<VL, ZX>(src);
            else if constexpr (LIM == 2u)
            {
                const uint32_t x = vifElem<VL, ZX>(src), y = vifElem<VL, ZX>(src + eb);
                dst[0] = x; dst[1] = y; dst[2] = x; dst[3] = y;
            }
            else if constexpr (LIM == 3u)
            {
                dst[0] = vifElem<VL, ZX>(src);
                dst[1] = vifElem<VL, ZX>(src + eb);
                dst[2] = vifElem<VL, ZX>(src + 2u * eb);
                if (src + 4u * eb <= end)
                    dst[3] = vifElem<VL, ZX>(src + 3u * eb);
            }
            else
            {
                dst[0] = vifElem<VL, ZX>(src);
                dst[1] = vifElem<VL, ZX>(src + eb);
                dst[2] = vifElem<VL, ZX>(src + 2u * eb);
                dst[3] = vifElem<VL, ZX>(src + 3u * eb);
            }
        }
    }

    template <uint32_t VL, uint32_t LIM>
    void vif1UnpackFastZx(bool zx, const uint8_t *src, const uint8_t *end, uint8_t *vu, uint32_t addr,
                          uint32_t n, uint32_t wl, uint32_t cl, uint32_t bpv)
    {
        if (zx)
            vif1UnpackFast<VL, LIM, true>(src, end, vu, addr, n, wl, cl, bpv);
        else
            vif1UnpackFast<VL, LIM, false>(src, end, vu, addr, n, wl, cl, bpv);
    }

    template <uint32_t VL>
    void vif1UnpackFastLim(uint32_t lim, bool zx, const uint8_t *src, const uint8_t *end, uint8_t *vu,
                           uint32_t addr, uint32_t n, uint32_t wl, uint32_t cl, uint32_t bpv)
    {
        switch (lim)
        {
        case 1u: vif1UnpackFastZx<VL, 1u>(zx, src, end, vu, addr, n, wl, cl, bpv); break;
        case 2u: vif1UnpackFastZx<VL, 2u>(zx, src, end, vu, addr, n, wl, cl, bpv); break;
        case 3u: vif1UnpackFastZx<VL, 3u>(zx, src, end, vu, addr, n, wl, cl, bpv); break;
        default: vif1UnpackFastZx<VL, 4u>(zx, src, end, vu, addr, n, wl, cl, bpv); break;
        }
    }

    void vif1UnpackFastDispatch(uint32_t vl, uint32_t lim, bool zx, const uint8_t *src, const uint8_t *end,
                                uint8_t *vu, uint32_t addr, uint32_t n, uint32_t wl, uint32_t cl, uint32_t bpv)
    {
        if (vl == 0u)
            vif1UnpackFastLim<0u>(lim, zx, src, end, vu, addr, n, wl, cl, bpv);
        else if (vl == 1u)
            vif1UnpackFastLim<1u>(lim, zx, src, end, vu, addr, n, wl, cl, bpv);
        else
            vif1UnpackFastLim<2u>(lim, zx, src, end, vu, addr, n, wl, cl, bpv);
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr =
                (static_cast<uint32_t>(imm) * 8u) & (PS2_VU0_CODE_SIZE - 1u);
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (sizeBytes - pos < mpgBytes)
                break;

            if (m_vu0Code)
            {
                if (uploadMicroMemory(m_vu0Code, PS2_VU0_CODE_SIZE, destAddr, data + pos, mpgBytes))
                    markVU0CodeModified();
            }
            pos += mpgBytes;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF1Data(m_rdram + srcPhys, sizeBytes);
}

extern std::atomic<int> g_ps2xPerfPhase;
void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    struct PhaseGuard { int prev; PhaseGuard() : prev(g_ps2xPerfPhase.exchange(1, std::memory_order_relaxed)) {} ~PhaseGuard() { g_ps2xPerfPhase.store(prev, std::memory_order_relaxed); } } phaseGuard;
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, availableQw);
            std::vector<uint8_t> imagePacket(16u + static_cast<size_t>(chunkQw) * 16u, 0u);
            const uint64_t imageTag =
                static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                (static_cast<uint64_t>(kGifFmtImage) << 58);
            std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
            std::memcpy(imagePacket.data() + 16u, data + pos, static_cast<size_t>(chunkQw) * 16u);
            submitGifPacket(GifPathId::Path2, imagePacket.data(), static_cast<uint32_t>(imagePacket.size()), true, m_vif1PendingPath2DirectHl);

            pos += chunkQw * 16u;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            uint32_t startPC = (uint32_t)imm * 8u;

            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            {
                // PS2X_MSCAL_LOG=1: calls and GS primitives per VU1 program, every 5 s.
                static const bool s_log = std::getenv("PS2X_MSCAL_LOG") != nullptr;
                extern uint64_t g_gsFrontendPrims;
                const uint64_t before = g_gsFrontendPrims;
                {
                    // PS2X_F00_DUMP=<sec>: after <sec> seconds, print VU1 data qw 0..15 at a
                    // character program call (diagnostics).
                    static const char *s_f00 = std::getenv("PS2X_F00_DUMP");
                    if (s_f00 && startPC == 0xf00u && m_vu1Data)
                    {
                        static const auto t0 = std::chrono::steady_clock::now();
                        static auto last = t0;
                        const auto now = std::chrono::steady_clock::now();
                        if (now - t0 > std::chrono::seconds(std::atoi(s_f00)) && now - last > std::chrono::seconds(3))
                        {
                            last = now;
                            const float *f = reinterpret_cast<const float *>(m_vu1Data);
                            std::fprintf(stderr, "[f00] top=0x%x\n", runTop);
                            for (int q = 0; q < 16; ++q)
                                std::fprintf(stderr, "[f00] qw%02d %12.4f %12.4f %12.4f %12.4f\n", q, f[q * 4], f[q * 4 + 1], f[q * 4 + 2], f[q * 4 + 3]);
                            for (int q = 0xb0; q < 0xc0; ++q)
                                std::fprintf(stderr, "[f00] qw%02x %12.4f %12.4f %12.4f %12.4f\n", q, f[q * 4], f[q * 4 + 1], f[q * 4 + 2], f[q * 4 + 3]);
                        }
                    }
                }
                static const uint32_t s_skipPc = []() { const char *v = std::getenv("PS2X_SKIP_MSCAL"); return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 0)) : 0xFFFFFFFFu; }();
                if (m_vu1MscalCallback && startPC != s_skipPc)
                    m_vu1MscalCallback(startPC, runTop, runItop);
                if (s_log)
                {
                    static std::map<uint32_t, std::pair<uint64_t, uint64_t>> hist;
                    static auto t0 = std::chrono::steady_clock::now();
                    auto &h = hist[startPC];
                    ++h.first;
                    h.second += g_gsFrontendPrims - before;
                    if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5))
                    {
                        for (auto &[pc, v] : hist)
                            std::fprintf(stderr, "[mscal] pc=0x%x calls=%llu prims=%llu\n", pc, (unsigned long long)v.first, (unsigned long long)v.second);
                        hist.clear();
                        t0 = std::chrono::steady_clock::now();
                    }
                }
            }
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr =
                (static_cast<uint32_t>(imm) * 8u) & (PS2_VU1_CODE_SIZE - 1u);
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (sizeBytes - pos < mpgBytes)
                break;

            if (m_vu1Code)
            {
                if (uploadMicroMemory(m_vu1Code, PS2_VU1_CODE_SIZE, destAddr, data + pos, mpgBytes))
                    markVU1CodeModified();
            }
            pos += mpgBytes;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;

            if (qwCount > 0)
            {
                const bool directHl = (opcode == VIF_DIRECTHL);
                submitGifPacket(GifPathId::Path2, data + pos, qwCount * 16, true, directHl);

                const uint32_t pendingImageQw = pendingGifImageQwc(data + pos, qwCount * 16u);
                if (pendingImageQw != 0u)
                {
                    m_vif1PendingPath2ImageQwc = pendingImageQw;
                    m_vif1PendingPath2DirectHl = directHl;
                }
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            // Fast path: no mask, no row add, every write cycle reads a source vector.
            const bool fastUnpack = m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes &&
                                    !maskEnable && (vif1_regs.mode & 3u) == 0u && cl >= wl &&
                                    !(vl == 3u && vn == 3u) && !(vl == 3u);
            if (fastUnpack)
            {
                const uint32_t lim = (components > 4) ? 4u : static_cast<uint32_t>(components);
                vif1UnpackFastDispatch(vl, lim, zeroExtend, data + pos, data + sizeBytes, m_vu1Data,
                                       vuAddr, writeVectorCount, wl, cl, bytesPerVector);
            }
            else if (m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                uint32_t cyclePosNext = 0u, blockBaseG = vuAddr;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = cyclePosNext;
                    const uint32_t blockBaseCur = blockBaseG;
                    if (++cyclePosNext == wl)
                    {
                        cyclePosNext = 0u;
                        blockBaseG += cl;
                    }
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (blockBaseCur + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        // RGBA 5:5:5:1 expands to 8-bit channels: R/G/B << 3, A << 7.
                        decompressed[0] = (packed & 0x1Fu) << 3;
                        decompressed[1] = ((packed >> 5) & 0x1Fu) << 3;
                        decompressed[2] = ((packed >> 10) & 0x1Fu) << 3;
                        decompressed[3] = ((packed >> 15) & 0x01u) << 7;
                    }
                    else
                    {
                        handledFormat = false;
                    }
                    if (decoded && handledFormat && vl != 3u)
                    {
                        // The VIF fills the lanes a short format leaves: V2 writes x y x y and V3
                        // takes w from the next element in the stream.
                        if (components == 2)
                        {
                            decompressed[2] = decompressed[0];
                            decompressed[3] = decompressed[1];
                        }
                        else if (components == 3)
                        {
                            const uint32_t eb = (vl == 0u) ? 4u : (vl == 1u) ? 2u : 1u;
                            const uint8_t *nextElem = srcVec + 3u * eb;
                            if (nextElem + eb <= data + sizeBytes)
                            {
                                if (vl == 0u)
                                    std::memcpy(&decompressed[3], nextElem, 4);
                                else if (vl == 1u)
                                {
                                    uint16_t raw;
                                    std::memcpy(&raw, nextElem, 2);
                                    decompressed[3] = extend16(raw);
                                }
                                else
                                    decompressed[3] = extend8(*nextElem);
                            }
                        }
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    if (mode != 2u)
                    {
                        // Per-lane select: data / row / column / keep, from the mask for this cycle
                        // position (write cycles without a source read use the row for data lanes).
                        __m128i selData = _mm_setzero_si128(), selRow = _mm_setzero_si128(), selCol = _mm_setzero_si128();
                        alignas(16) int32_t d[4], r[4], cmask[4];
                        for (uint32_t field = 0u; field < 4u; ++field)
                        {
                            uint32_t spec = maskEnable ? ((vif1_regs.mask >> (((maskCycle * 4u) + field) * 2u)) & 0x3u) : 0u;
                            if (!decoded && spec == 0u)
                                spec = 1u;
                            if (spec == 0u && !handledFormat)
                                spec = 3u; // keep
                            d[field] = spec == 0u ? -1 : 0;
                            r[field] = spec == 1u ? -1 : 0;
                            cmask[field] = spec == 2u ? -1 : 0;
                        }
                        selData = _mm_load_si128(reinterpret_cast<const __m128i *>(d));
                        selRow = _mm_load_si128(reinterpret_cast<const __m128i *>(r));
                        selCol = _mm_load_si128(reinterpret_cast<const __m128i *>(cmask));
                        const __m128i rowV = _mm_loadu_si128(reinterpret_cast<const __m128i *>(vif1_regs.row));
                        __m128i dataV = _mm_loadu_si128(reinterpret_cast<const __m128i *>(decompressed));
                        if (canAdd && mode == 1u)
                            dataV = _mm_add_epi32(dataV, rowV);
                        const __m128i colV = _mm_set1_epi32(static_cast<int>(vif1_regs.col[colIdx]));
                        const __m128i oldV = _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes));
                        const __m128i keep = _mm_andnot_si128(_mm_or_si128(_mm_or_si128(selData, selRow), selCol), _mm_set1_epi32(-1));
                        const __m128i out = _mm_or_si128(_mm_or_si128(_mm_and_si128(selData, dataV), _mm_and_si128(selRow, rowV)),
                                                         _mm_or_si128(_mm_and_si128(selCol, colV), _mm_and_si128(keep, oldV)));
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu1Data + destOff), out);
                        continue;
                    }

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }

                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            continue;
        }
    }
}
