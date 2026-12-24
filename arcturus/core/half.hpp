// Halves: IEEE's 16-bit floats, as a shader's `half`, a vertex attribute and a texel hold them.
//
// SPDX-License-Identifier: MIT
//
// ARM has an instruction for each way, and the loops over 32 lanes become one of them for eight at a time. Anywhere else
// the same numbers are worked out in whole ones. Not a number stays not a number; which one it is may differ.
#pragma once

#include <cstdint>
#include <cstring>

#include "core/colour.hpp"

namespace arcturus::engine::half {

inline float fromBits(uint32_t h) {
    const uint32_t sign = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 0x3ffu;
    const float below = float(m) * 5.9604644775390625e-8f;   // (a subnormal: in units of 2^-24)
    uint32_t u = 0;
    if (e == 31) u = 0x7f800000u | m << 13;
    else if (e != 0) u = (e + 112) << 23 | m << 13;
    else std::memcpy(&u, &below, 4);
    u |= sign;
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}

// the low 16 bits of H as a float
inline float toFloat(uint32_t h) {
#if defined(__aarch64__) || defined(__arm64__)
    const uint16_t u = uint16_t(h);
    __fp16 f;
    std::memcpy(&f, &u, 2);
    return f;
#else
    return fromBits(h);
#endif
}

// F as a half's bits: to the nearest, an even one of two as near, past the largest infinity
inline uint32_t ofFloat(float f) {
#if defined(__aarch64__) || defined(__arm64__)
    const __fp16 h = __fp16(f);
    uint16_t u;
    std::memcpy(&u, &h, 2);
    return u;
#else
    return colour::halfOf(f);
#endif
}

}  // namespace arcturus::engine::half
