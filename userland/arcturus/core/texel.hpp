// A texel's channel to a float and back, one way for every place of the processor's executor that does it (cpu/texture.cpp,
// cpu/render.cpp): each result is what an Apple GPU reads or writes, to the bit (tests/metal/texels.mm).
//
// SPDX-License-Identifier: MIT
//
// No branches and no calls: a loop over the lanes becomes the vector unit's instructions.
#pragma once

#include <cstdint>
#include <cstring>

#include "core/half.hpp"

namespace arcturus::engine::texel {

inline uint32_t bitsOf(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

// V of MOST as the float nearest to the quotient. Multiplied by 1 / MOST alone, some come out one step below it, and a shader's
// int(v * 65535) is then one less than what the texel holds; the second product is what 1 / MOST lost by being a float.
template <uint32_t MOST>
inline float fraction(float v) {
    constexpr float kPart = 1.0f / float(MOST), kRest = float(1.0 / double(MOST) - double(kPart));
    return __builtin_fmaf(v, kPart, v * kRest);
}

// F, 0 to 1, as so many of MOST: the nearest, an even one of two as near, and 0 for what is no number. Rounded once: the sum
// with 2^23 has no room for a fraction, where a product that is rounded first can land on a half it was only close to.
// (asked for by itself: fmaxf(f, 0) of a signalling NaN is a NaN still, and fminf(that, 1) was 1)
inline uint32_t unorm(float f, float most) {
    const float v = __builtin_fminf(__builtin_fmaxf(f == f ? f : 0.0f, 0.0f), 1.0f);
    return bitsOf(__builtin_fmaf(v, most, 8388608.0f)) & 0x7fffffu;
}
// the same from -1 to 1, as a signed number's 32 bits
inline uint32_t snorm(float f, float most) {
    const float v = __builtin_fmaxf(__builtin_fminf(f == f ? f : 0.0f, 1.0f), -1.0f);
    return bitsOf(__builtin_fmaf(v, most, 12582912.0f)) - 0x4b400000u;
}

// F as a half that a texture or a target is given: cut off towards 0, not rounded, so nothing finite becomes infinity --
// which a later pass would multiply by 0. (A shader's own half(f) is the nearest: half.hpp.)
inline uint32_t halfToward0(float f) {
    // (the nearest one, and where that is further from 0 than F the one before it, which of infinity is 65504)
    const uint32_t near = half::ofFloat(f);
    const uint32_t cut = near - (__builtin_fabsf(half::toFloat(near)) > __builtin_fabsf(f) ? 1u : 0u);
    return f == f ? cut : 0x7e00u;
}

// the same as one of RG11B10Float's: no sign, 5 bits of exponent, MANTISSA (6 or 5) of fraction. Less than 0 is 0.
inline uint32_t smallToward0(float f, uint32_t mantissa) {
    const uint32_t h = halfToward0(f);
    return h & 0x8000u ? 0 : h >> (10 - mantissa);
}

}  // namespace arcturus::engine::texel
