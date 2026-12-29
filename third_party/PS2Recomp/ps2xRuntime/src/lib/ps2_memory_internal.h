#pragma once
// Runtime-private parts of PS2Memory. Kept out of ps2_memory.h so changing them only rebuilds
// the runtime, not the ~10k generated game files.
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>
#include "runtime/ps2_ipu.h"

// Allocator that leaves new bytes uninitialised on resize(): DMA buffers are always fully
// overwritten, and std::vector's value-init would otherwise memset every chain it grows.
template <class T>
struct Ps2DefaultInitAlloc : std::allocator<T>
{
    template <class U>
    struct rebind
    {
        using other = Ps2DefaultInitAlloc<U>;
    };
    Ps2DefaultInitAlloc() noexcept = default;
    template <class U>
    Ps2DefaultInitAlloc(const Ps2DefaultInitAlloc<U> &) noexcept {}
    template <class U>
    void construct(U *p) noexcept(std::is_nothrow_default_constructible<U>::value) { ::new (static_cast<void *>(p)) U; }
    template <class U, class... A>
    void construct(U *p, A &&...a) { ::new (static_cast<void *>(p)) U(std::forward<A>(a)...); }
};
using Ps2DmaBuffer = std::vector<uint8_t, Ps2DefaultInitAlloc<uint8_t>>;

struct Ps2DmaQueues
{
    std::vector<std::vector<uint8_t>> path3MaskedFifo;

    struct PendingTransfer
    {
        bool fromScratchpad = false;
        uint32_t srcAddr = 0;
        uint32_t qwc = 0;
        Ps2DmaBuffer chainData;
    };
    std::vector<PendingTransfer> gif;
    std::vector<PendingTransfer> vif0;
    std::vector<PendingTransfer> vif1;
};
