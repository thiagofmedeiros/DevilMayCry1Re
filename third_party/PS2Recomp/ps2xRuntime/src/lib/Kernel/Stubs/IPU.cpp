#include "Common.h"
#include "IPU.h"
#include "runtime/ee_scheduler.h"

namespace
{
    constexpr uint32_t REG_IPU_CTRL = 0x10002010u;
    constexpr uint32_t REG_IPU_CMD = 0x10002000u;
    constexpr uint32_t REG_IPU_IN_FIFO = 0x10007010u;
    constexpr uint32_t REG_D4_CHCR = 0x1000B400u;

    // libipu's own tables (identical in every game that links it): the MPEG default intra matrix in
    // zigzag order, a flat non-intra matrix and the VQ CLUT. Reading them from guest memory needs
    // per-game addresses, which pointed into code in other titles and fed the IPU garbage matrices.
    alignas(16) constexpr uint8_t kIntraMatrix[64] = {
        8, 16, 16, 19, 16, 19, 22, 22, 22, 22, 22, 22, 26, 24, 26, 27,
        27, 27, 26, 26, 26, 26, 27, 27, 27, 29, 29, 29, 34, 34, 34, 29,
        29, 29, 27, 27, 29, 29, 32, 32, 34, 34, 37, 38, 37, 35, 35, 34,
        35, 38, 38, 40, 40, 40, 48, 48, 46, 46, 56, 56, 58, 69, 69, 83};
    alignas(16) constexpr uint8_t kVqClut[32] = {
        0x00, 0x00, 0x21, 0x04, 0x42, 0x08, 0xe0, 0x03, 0x84, 0x10, 0xa5, 0x14, 0xc6, 0x18, 0xe7, 0x1c,
        0x1f, 0x00, 0x29, 0x25, 0x4a, 0x29, 0x00, 0x7c, 0x8c, 0x31, 0xad, 0x35, 0xff, 0x7f, 0xce, 0x39};

    void writeFifo(PS2Memory &mem, const uint8_t *qw)
    {
        mem.write128(REG_IPU_IN_FIFO, _mm_load_si128(reinterpret_cast<const __m128i *>(qw)));
    }

    void initIpu(PS2Runtime *runtime)
    {
        PS2Memory &mem = runtime->memory();
        mem.write32(REG_D4_CHCR, 1u); // setD4_CHCR(1)
        mem.write32(REG_IPU_CTRL, 0x40000000u);
        mem.write32(REG_IPU_CMD, 0u);

        for (uint32_t i = 0; i < 4u; ++i)
            writeFifo(mem, kIntraMatrix + i * 16u);
        alignas(16) uint8_t flat[16];
        std::memset(flat, 16, sizeof(flat));
        for (uint32_t i = 0; i < 4u; ++i)
            writeFifo(mem, flat);

        mem.write32(REG_IPU_CMD, 0x50000000u);
        mem.write32(REG_IPU_CMD, 0x58000000u);

        writeFifo(mem, kVqClut);
        writeFifo(mem, kVqClut + 16u);

        mem.write32(REG_IPU_CMD, 0x60000000u);
        mem.write32(REG_IPU_CMD, 0x90000000u);
        mem.write32(REG_IPU_CTRL, 0x40000000u);
        mem.write32(REG_IPU_CMD, 0u);
    }
}

namespace ps2_stubs
{
    void sceIpuInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!runtime)
            return;

        if (!runtime->memory().getRDRAM())
        {
            if (!runtime->memory().initialize())
            {
                setReturnS32(ctx, -1);
                return;
            }
        }

        if (!runtime->syncCoreSubsystems())
        {
            setReturnS32(ctx, -1);
            return;
        }

        initIpu(runtime);
        setReturnS32(ctx, 0);
    }

    void sceIpuRestartDMA(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceIpuStopDMA(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceIpuSync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }
}
