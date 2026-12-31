// SPDX-License-Identifier: MIT
#include "cpu/blit.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

#define LANES for (uint32_t i = 0; i < kLanes; i++)

namespace arcturus::engine::cpu::blit {
namespace {

typedef float __attribute__((may_alias)) f32;
inline float fused(float a, float b, float c) { return __builtin_fmaf(a, b, c); }

// row Y, every pixel the mean of its samples or its first
void resolved(const Blit& b, uint32_t y) {
    const uint8_t* from = b.from + y * b.fromPitch;
    const bool mean = b.way == Way::kMean;
    for (uint32_t x = 0; x < b.width; x += kLanes) {
        const uint32_t count = std::min(kLanes, b.width - x), mask = count == kLanes ? ~0u : (1u << count) - 1;
        float sum[4][kLanes] = {};
        uint32_t v[4][kLanes] = {};
        uint64_t at[kLanes] = {};
        for (uint32_t k = 0; k < (mean ? b.samples : 1); k++) {
            for (uint32_t i = 0; i < count; i++) at[i] = (uint64_t(x + i) * b.samples + k) * b.bpp;
            decodeTexels(b.format, from, at, mask, v);
            for (uint32_t c = 0; c < 4 && mean; c++) LANES sum[c][i] += reinterpret_cast<const f32*>(v[c])[i];
        }
        const float share = 1.0f / float(b.samples);
        for (uint32_t c = 0; c < 4 && mean; c++) LANES reinterpret_cast<f32*>(v[c])[i] = sum[c][i] * share;
        for (uint32_t i = 0; i < count; i++) at[i] = uint64_t(i) * b.bpp;
        encodeTexels(b.format, b.to + y * b.toPitch + uint64_t(x) * b.bpp, at, mask, v);
    }
}

// row Y, every pixel one of the other's
void moved(const Blit& b, uint32_t y) {
    uint8_t* out = b.to + y * b.toPitch;
    const uint32_t right = b.fromWidth - 1, bottom = b.fromHeight - 1;
    for (uint32_t x = 0; x < b.width; x++, out += b.bpp) {
        uint32_t u, v;
        switch (b.way == Way::kNearest ? 0 : b.turn) {
        case 1: u = y, v = bottom - x; break;
        case 2: u = right - x, v = bottom - y; break;
        case 3: u = right - y, v = x; break;
        case 4: u = right - x, v = y; break;
        case 5: u = x, v = bottom - y; break;
        default:
            u = uint32_t((uint64_t(2 * x + 1) * b.fromWidth) / (2 * uint64_t(b.width)));
            v = uint32_t((uint64_t(2 * y + 1) * b.fromHeight) / (2 * uint64_t(b.height)));
            break;
        }
        memcpy(out, b.from + v * b.fromPitch + uint64_t(u) * b.bpp, b.bpp);
    }
}

void filtered(const Blit& b, uint32_t y) {
    const float sx = float(b.fromWidth) / float(b.width), sy = float(b.fromHeight) / float(b.height);
    const float fy = fused(float(y) + 0.5f, sy, -0.5f), y0 = std::floor(fy), wy = fy - y0;
    const int32_t last = int32_t(b.fromHeight) - 1;
    const uint32_t rows[2] = {uint32_t(std::clamp(int32_t(y0), 0, last)), uint32_t(std::clamp(int32_t(y0) + 1, 0, last))};
    for (uint32_t x = 0; x < b.width; x += kLanes) {
        const uint32_t count = std::min(kLanes, b.width - x), mask = count == kLanes ? ~0u : (1u << count) - 1;
        uint64_t at[2][kLanes] = {};
        float wx[kLanes] = {}, sum[4][kLanes] = {};
        for (uint32_t i = 0; i < count; i++) {
            const float fx = fused(float(x + i) + 0.5f, sx, -0.5f), x0 = std::floor(fx);
            wx[i] = fx - x0;
            for (int32_t k = 0; k < 2; k++) at[k][i] = uint64_t(uint32_t(std::clamp(int32_t(x0) + k, 0, int32_t(b.fromWidth) - 1))) * b.bpp;
        }
        uint32_t v[4][kLanes] = {};
        for (uint32_t r = 0; r < 2; r++) {
            for (uint32_t k = 0; k < 2; k++) {
                decodeTexels(b.format, b.from + rows[r] * b.fromPitch, at[k], mask, v);
                const float down = r ? wy : 1 - wy;
                for (uint32_t c = 0; c < 4; c++) {
                    const f32* f = reinterpret_cast<const f32*>(v[c]);
                    LANES sum[c][i] = fused(f[i] * down, k ? wx[i] : 1 - wx[i], sum[c][i]);
                }
            }
        }
        memcpy(v, sum, sizeof v);
        for (uint32_t i = 0; i < count; i++) at[0][i] = uint64_t(i) * b.bpp;
        encodeTexels(b.format, b.to + y * b.toPitch + uint64_t(x) * b.bpp, at[0], mask, v);
    }
}

}  // namespace

uint32_t plainOf(PixelFormat format) {
    const uint32_t bytes = bytesOf(format);
    return bytes == 1 || bytes == 2 ? 1 : format == PixelFormat::kRGBA16Float ? 2 : 0;
}

void rowsCpp(const Blit& b, uint32_t first, uint32_t last) {
    for (uint32_t y = first; y < last; y++) {
        switch (b.way) {
        case Way::kCopy: memmove(b.to + y * b.toPitch, b.from + y * b.fromPitch, uint64_t(b.width) * b.bpp); break;
        case Way::kTurn: case Way::kNearest: moved(b, y); break;
        case Way::kLinear: filtered(b, y); break;
        case Way::kFirst: case Way::kMean: resolved(b, y); break;
        }
    }
}

#ifndef ARCTURUS_ENGINE_RUST
void rows(const Blit& b, uint32_t first, uint32_t last) { rowsCpp(b, first, last); }
#endif

}  // namespace arcturus::engine::cpu::blit
