// SPDX-License-Identifier: MIT
#include "core/clears.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace arcturus::engine::clears {
namespace {

// the nearest float of a half's range with so many bits of MANTISSA, the even one of two; V is finite and below 2^17
double nearest(double v, uint32_t mantissa) {
    uint64_t bits;
    memcpy(&bits, &v, 8);
    // (one and a half of what is 2^52 times the last place kept: a sum with it has no places after that one)
    const uint64_t exponent = std::max<uint64_t>(bits >> 52 & 0x7ff, 1023 - 14) + 52 - mantissa;
    double great;
    bits = exponent << 52 | uint64_t(1) << 51;
    memcpy(&great, &bits, 8);
    return std::copysign((v + great) - great, v);
}
double half(double v) { return !(std::fabs(v) < 65520.0) ? (std::isnan(v) ? v : std::copysign(double(INFINITY), v)) : nearest(v, 10); }

}  // namespace

Channels channelsOf(PixelFormat format) {
    using P = PixelFormat;
    switch (format) {
    case P::kR16Float: case P::kRG16Float: case P::kRGBA16Float: case P::kBGRA10_XR: case P::kBGRA10_XR_sRGB: return {Channels::kFloat, 16};
    case P::kR32Float: case P::kRG32Float: case P::kRGBA32Float: return {Channels::kFloat, 32};
    case P::kRG11B10Float: return {Channels::kSmallFloat, 11};
    case P::kBGR5A1Unorm: return {Channels::kPart, 1};
    case P::kR8Uint: case P::kRG8Uint: case P::kRGBA8Uint: return {Channels::kUint, 8};
    case P::kR16Uint: case P::kRG16Uint: case P::kRGBA16Uint: return {Channels::kUint, 16};
    case P::kR32Uint: case P::kRG32Uint: case P::kRGBA32Uint: return {Channels::kUint, 32};
    case P::kR8Sint: case P::kRG8Sint: case P::kRGBA8Sint: return {Channels::kSint, 8};
    case P::kR16Sint: case P::kRG16Sint: case P::kRGBA16Sint: return {Channels::kSint, 16};
    case P::kR32Sint: case P::kRG32Sint: case P::kRGBA32Sint: return {Channels::kSint, 32};
    default: return {};
    }
}

void colourCpp(const Channels& of, const double from[4], double to[4]) {
    for (uint32_t i = 0; i < 4; i++) {
        const double v = from[i];
        switch (of.holds) {
        case Channels::kPart:
            to[i] = std::isnan(v) ? 0.0 : std::min(std::max(v, -1.0), 1.0);
            if (of.bits == 1 && i == 3) to[i] = to[i] >= 0.5 ? 1.0 : 0.0;
            break;
        case Channels::kFloat: to[i] = of.bits == 16 ? half(double(float(v))) : v; break;
        case Channels::kSmallFloat: {
            const double most = i == 2 ? 64512.0 : 65024.0;
            to[i] = std::isnan(v) || v == INFINITY ? v : std::min(nearest(std::min(std::max(double(float(v)), 0.0), most), i == 2 ? 5 : 6), most);
            break;
        }
        case Channels::kUint: case Channels::kSint: {
            const bool sign = of.holds == Channels::kSint;
            const double most = double((uint64_t(1) << (of.bits - sign)) - 1), least = sign ? -most - 1.0 : 0.0;
            to[i] = std::isnan(v) ? 0.0 : double(int64_t(std::min(std::max(v, least), most)));
            break;
        }
        default: to[i] = 0;
        }
    }
}

#ifdef ARCTURUS_ENGINE_RUST
void colour(const Channels& of, const double from[4], double to[4]) { colourRust(of, from, to); }
#else
void colour(const Channels& of, const double from[4], double to[4]) { colourCpp(of, from, to); }
#endif

}  // namespace arcturus::engine::clears
