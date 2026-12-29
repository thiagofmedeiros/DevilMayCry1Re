#include "emulator/core/iop_spu2_reverb.h"

#include <algorithm>

namespace ps2x::iop::detail
{
    namespace
    {
        // Half-band filter of the hardware: every second tap is zero except the middle one.
        constexpr int32_t kOuter[10] = {-0x1, 0x2, -0xA, 0x23, -0x67, 0x10A, -0x268, 0x534, -0xB90, 0x2806};
        constexpr int32_t kMiddle = 0x4000;

        // Register block: 32-bit word addresses, high halfword first; left then right where there are two.
        enum Address : uint32_t
        {
            Esa = 0x2E0u,
            Apf1Size = 0x2E4u,
            Apf2Size = 0x2E8u,
            SameDst = 0x2ECu,
            Comb1 = 0x2F4u,
            Comb2 = 0x2FCu,
            SameSrc = 0x304u,
            DiffDst = 0x30Cu,
            Comb3 = 0x314u,
            Comb4 = 0x31Cu,
            DiffSrc = 0x324u,
            Apf1Dst = 0x32Cu,
            Apf2Dst = 0x334u,
            Eea = 0x33Cu, // the high halfword only
        };
        enum Coefficient : uint32_t
        {
            Iir,
            CombVol1,
            CombVol2,
            CombVol3,
            CombVol4,
            Wall,
            Apf1Vol,
            Apf2Vol,
            InLeft,
            InRight,
        };

        int16_t saturate(int32_t value) { return static_cast<int16_t>(std::clamp(value, -0x8000, 0x7FFF)); }

        // The newest sample is at position; the filter is symmetric, 39 samples long.
        int32_t halfBand(const std::array<int16_t, 64> &ring, uint32_t position)
        {
            const uint32_t oldest = position - 38u;
            int32_t sum = kMiddle * ring[(oldest + 19u) & 63u];
            for (uint32_t i = 0; i < 10u; ++i)
                sum += kOuter[i] * (ring[(oldest + 2u * i) & 63u] + ring[(oldest + 38u - 2u * i) & 63u]);
            return sum;
        }
    }

    std::array<int32_t, 2> IopSpu2Reverb::step(std::span<uint16_t> ram, std::span<const uint16_t> regs,
                                               std::span<const uint16_t> coefficients, bool writes, int32_t left,
                                               int32_t right)
    {
        const uint32_t ramMask = static_cast<uint32_t>(ram.size()) - 1u;
        const auto address = [&](uint32_t reg)
        { return (static_cast<uint32_t>(regs[reg / 2u]) << 16u) | regs[reg / 2u + 1u]; };
        const uint32_t start = address(Esa) & ramMask;
        const uint32_t end = ((static_cast<uint32_t>(regs[Eea / 2u]) << 16u) | 0xFFFFu) & ramMask;

        m_position = (m_position + 1u) & 63u;
        m_down[0][m_position] = saturate(left);
        m_down[1][m_position] = saturate(right);
        const uint32_t side = m_rightTurn ? 1u : 0u;
        int32_t out = 0;
        if (end > start)
        {
            const uint32_t size = end - start + 1u;
            const auto at = [&](uint32_t offset) -> uint16_t &
            { return ram[start + (offset % size + m_ring) % size]; };
            const auto read = [&](uint32_t offset)
            { return static_cast<int32_t>(static_cast<int16_t>(at(offset))); };
            const auto times = [&](Coefficient which, int32_t value)
            { return (static_cast<int32_t>(static_cast<int16_t>(coefficients[which])) * value) >> 15; };
            const auto mine = [&](uint32_t reg) { return address(reg + 4u * side); };
            const auto back = [&](uint32_t offset, uint32_t distance)
            { return (offset % size + size - distance % size) % size; };

            // Reflections from the walls: of the same side and of the other one.
            const int32_t input = times(side ? InRight : InLeft, halfBand(m_down[side], m_position) >> 15);
            const uint32_t sameTo = mine(SameDst), diffTo = mine(DiffDst);
            const int32_t sameOld = read(back(sameTo, 1u)), diffOld = read(back(diffTo, 1u));
            const int32_t same = sameOld + times(Iir, saturate(input + times(Wall, read(mine(SameSrc))) - sameOld));
            const int32_t diff =
                diffOld + times(Iir, saturate(input + times(Wall, read(address(DiffSrc + 4u * (side ^ 1u)))) - diffOld));

            // Early echoes, then two all-pass stages.
            out = times(CombVol1, read(mine(Comb1))) + times(CombVol2, read(mine(Comb2))) +
                  times(CombVol3, read(mine(Comb3))) + times(CombVol4, read(mine(Comb4)));
            const uint32_t pass1 = mine(Apf1Dst), pass2 = mine(Apf2Dst);
            const int32_t old1 = read(back(pass1, address(Apf1Size)));
            const int32_t new1 = saturate(out - times(Apf1Vol, old1));
            out = old1 + times(Apf1Vol, new1);
            const int32_t old2 = read(back(pass2, address(Apf2Size)));
            const int32_t new2 = saturate(out - times(Apf2Vol, old2));
            out = old2 + times(Apf2Vol, new2);

            if (writes)
            {
                at(sameTo) = static_cast<uint16_t>(saturate(same));
                at(diffTo) = static_cast<uint16_t>(saturate(diff));
                at(pass1) = static_cast<uint16_t>(new1);
                at(pass2) = static_cast<uint16_t>(new2);
            }
            if (m_rightTurn)
                m_ring = (m_ring + 1u) % size;
        }
        m_up[side][m_position] = saturate(out);
        m_up[side ^ 1u][m_position] = 0;
        m_rightTurn = !m_rightTurn;
        return {saturate(halfBand(m_up[0], m_position) >> 14), saturate(halfBand(m_up[1], m_position) >> 14)};
    }
}
