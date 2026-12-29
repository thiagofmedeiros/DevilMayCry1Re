#pragma once
#include <cstdint>
#include <cstring>

// The EE's CVT.W always truncates (it ignores rounding modes) and saturates out-of-range values.
static inline int32_t ps2_fcvt_w_s(float a)
{
    uint32_t bits;
    std::memcpy(&bits, &a, sizeof(bits));
    if ((bits & 0x7F800000u) >= 0x4F000000u)
        return (bits & 0x80000000u) != 0u ? INT32_MIN : INT32_MAX;
    return static_cast<int32_t>(a);
}
