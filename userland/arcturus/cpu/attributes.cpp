// SPDX-License-Identifier: MIT
#include "cpu/attributes.hpp"

#include <algorithm>
#include <cstring>

#include "core/half.hpp"

#define LANES for (uint32_t i = 0; i < kLanes; i++)

namespace arcturus::engine::cpu::attributes {
namespace {

inline uint32_t bitsOf(float f) {
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

}  // namespace

bool describe(VertexFormat f, Attribute* out) {
    using V = VertexFormat;
    auto is = [&](Number number, uint32_t bits, uint32_t channels) { out->number = number, out->bits = uint8_t(bits), out->channels = uint8_t(channels); return true; };
    const uint32_t v = uint32_t(f);
    // (MTLVertexFormat counts in runs: 2 to 4 channels of each kind, then the single ones)
    static const struct { V first; Number number; uint8_t bits; } kRuns[] = {
        {V::kUChar2, Number::kUint, 8}, {V::kChar2, Number::kSint, 8}, {V::kUChar2Normalized, Number::kUnorm, 8}, {V::kChar2Normalized, Number::kSnorm, 8},
        {V::kUShort2, Number::kUint, 16}, {V::kShort2, Number::kSint, 16}, {V::kUShort2Normalized, Number::kUnorm, 16}, {V::kShort2Normalized, Number::kSnorm, 16},
        {V::kHalf2, Number::kFloat, 16}, {V::kFloat2, Number::kFloat, 32}, {V::kInt2, Number::kSint, 32}, {V::kUInt2, Number::kUint, 32}};
    for (const auto& r : kRuns) {
        if (v >= uint32_t(r.first) && v < uint32_t(r.first) + 3) return is(r.number, r.bits, 2 + v - uint32_t(r.first));
    }
    switch (f) {
    case V::kInt1010102Normalized: return is(Number::kSnorm, 10, 4);
    case V::kUInt1010102Normalized: return is(Number::kUnorm, 10, 4);
    case V::kFloatRG11B10: return is(Number::kFloat, 11, 3);
    case V::kUChar4Normalized_BGRA: out->bgra = true; return is(Number::kUnorm, 8, 4);
    case V::kUChar: return is(Number::kUint, 8, 1);
    case V::kChar: return is(Number::kSint, 8, 1);
    case V::kUCharNormalized: return is(Number::kUnorm, 8, 1);
    case V::kCharNormalized: return is(Number::kSnorm, 8, 1);
    case V::kUShort: return is(Number::kUint, 16, 1);
    case V::kShort: return is(Number::kSint, 16, 1);
    case V::kUShortNormalized: return is(Number::kUnorm, 16, 1);
    case V::kShortNormalized: return is(Number::kSnorm, 16, 1);
    case V::kHalf: return is(Number::kFloat, 16, 1);
    case V::kFloat: return is(Number::kFloat, 32, 1);
    case V::kInt: return is(Number::kSint, 32, 1);
    case V::kUInt: return is(Number::kUint, 32, 1);
    default: return false;
    }
}
void fetchCpp(const Attribute& f, const uint32_t* element, uint32_t count, uint32_t (*out)[kLanes]) {
    const bool whole = f.number == Number::kUint || f.number == Number::kSint;
    const bool packed = f.bits % 8 != 0;                           // (10, 10, 10 and 2 bits, or 11, 11 and 10, in a word)
    const uint32_t width = f.bits / 8u, bytes = packed ? 4 : width * f.channels;
    for (uint32_t c = f.channels; c < 4; c++) {
        const uint32_t v = c < 3 ? 0 : whole ? 1 : bitsOf(1.0f);
        LANES out[c][i] = v;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint8_t raw[16] = {};
        const uint64_t at = uint64_t(element[i]) * f.stride + f.offset;
        if (at <= f.from.bytes && bytes <= f.from.bytes - at) memcpy(raw, f.from.data + at, bytes);   // (past the end: zeros)
        for (uint32_t c = 0; c < f.channels; c++) {
            uint32_t v = 0, bits = f.bits;
            if (packed) {
                memcpy(&v, raw, 4);
                bits = std::min(bits, 32 - c * f.bits), v = v >> c * f.bits & ((1u << bits) - 1);
            } else {
                memcpy(&v, raw + c * width, width);
            }
            const int32_t s = bits == 32 ? int32_t(v) : int32_t(v << (32 - bits)) >> (32 - bits);
            switch (f.number) {
            case Number::kUint: break;
            case Number::kSint: v = uint32_t(s); break;
            case Number::kUnorm: v = bitsOf(float(v) / float((1u << bits) - 1)); break;
            case Number::kSnorm: v = bitsOf(std::max(float(s) / float((1u << (bits - 1)) - 1), -1.0f)); break;
            case Number::kFloat: if (bits <= 16) v = bitsOf(half::toFloat(bits == 16 ? v : v << (15 - bits))); break;   // (a small one is a half with no sign and less fraction)
            }
            out[f.bgra && c < 3 ? 2 - c : c][i] = v;
        }
    }
}

#ifndef ARCTURUS_ENGINE_RUST
void fetch(const Attribute& f, const uint32_t element[kLanes], uint32_t count, uint32_t out[4][kLanes]) { fetchCpp(f, element, count, out); }
#endif

}  // namespace arcturus::engine::cpu::attributes
