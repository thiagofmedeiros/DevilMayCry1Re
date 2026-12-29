#pragma once

#include <cstdint>

// No-wait SIF RPC calls run on the server's own IOP thread, as on hardware: a handler that blocks parks
// that thread while the rest of the IOP (and the EE) keep running, and the client stays busy until it
// returns. Kept out of iop_types.h so the runtime's public headers do not change.
namespace ps2x::iop
{
    // True once after IopEmulator::handleRpc accepted the call for deferred completion (same host thread).
    bool takeRpcDeferred() noexcept;
    // Client address (EE) of a deferred call whose handler has returned; its reply is already copied.
    bool popCompletedRpc(uint32_t &clientAddress);
}
