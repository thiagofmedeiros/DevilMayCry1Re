// Draw-order correction for see-through models.
//
// The game sorts whole models far-to-near by the distance of their centres. In the office cutscene the
// motorcycle's centre is behind Trish's, so the bike is drawn first although its windshield is in front of
// her. The glass also writes depth, so the parts of Trish behind it are rejected and the wall shows through
// instead (the original PS2 game and the HD version have the same fault). Drawing the bike after the other
// models fixes it: its solid parts are still hidden by the depth test where something is nearer, and the
// glass blends over whatever is behind it. DMC1_ORIGINAL_ORDER=1 keeps the original order.
#include "game_overrides.h"
#include "ps2_runtime.h"

#include <cstdlib>
#include <cstring>

namespace dmc1
{
    constexpr uint32_t kMdDrawEntryDb = 0x0024F960; // inserts one model into the ordering table
    constexpr uint32_t kModelId = 0x10, kModelSortKey = 0x14, kModelParts = 0x50;
    constexpr uint32_t kBikeId = 0x3740, kBikeParts = 0x00070006;

    static PS2Runtime::RecompiledFunction origDrawEntry = nullptr;

    static void drawEntryHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        uint8_t *model = rdram + (getRegU32(ctx, 4) & 0x1FFFFFF);
        uint32_t id = 0, parts = 0;
        int32_t key = 0;
        std::memcpy(&id, model + kModelId, 4);
        std::memcpy(&parts, model + kModelParts, 4);
        std::memcpy(&key, model + kModelSortKey, 4);
        // Slot 0 (key 0-31) is drawn last. A model behind the camera has a negative key: leave it alone.
        if ((id >> 16) != kBikeId || parts != kBikeParts || key < 0)
        {
            origDrawEntry(rdram, ctx, rt);
            return;
        }
        const int32_t nearest = 0;
        std::memcpy(model + kModelSortKey, &nearest, 4);
        origDrawEntry(rdram, ctx, rt);
        std::memcpy(model + kModelSortKey, &key, 4);
    }

    void installDrawOrder(PS2Runtime &runtime)
    {
        if (std::getenv("DMC1_ORIGINAL_ORDER") == nullptr && (origDrawEntry = runtime.lookupFunction(kMdDrawEntryDb)))
            runtime.replaceFunction(kMdDrawEntryDb, drawEntryHook);
    }
}
