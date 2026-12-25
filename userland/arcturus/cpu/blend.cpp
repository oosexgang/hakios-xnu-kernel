// SPDX-License-Identifier: MIT
#include "cpu/blend.hpp"

#include <algorithm>
#include <cstring>

#include "core/texel.hpp"

#define LANES for (uint32_t i = 0; i < kLanes; i++)

namespace arcturus::engine::cpu::blend {
namespace {

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

constexpr uint32_t kLanes = 32;

// MTLBlendFactor F for channel C
void factor(uint32_t f, uint32_t c, const float* k, const float src[4][kLanes], const float dst[4][kLanes], const float second[4][kLanes], float* __restrict out) {
    switch (f) {
    case 0: LANES out[i] = 0; return;
    case 2: LANES out[i] = src[c][i]; return;
    case 3: LANES out[i] = 1 - src[c][i]; return;
    case 4: LANES out[i] = src[3][i]; return;
    case 5: LANES out[i] = 1 - src[3][i]; return;
    case 6: LANES out[i] = dst[c][i]; return;
    case 7: LANES out[i] = 1 - dst[c][i]; return;
    case 8: LANES out[i] = dst[3][i]; return;
    case 9: LANES out[i] = 1 - dst[3][i]; return;
    case 10: LANES out[i] = c == 3 ? 1.0f : std::min(src[3][i], 1 - dst[3][i]); return;
    case 11: LANES out[i] = k[c]; return;
    case 12: LANES out[i] = 1 - k[c]; return;
    case 13: LANES out[i] = k[3]; return;
    case 14: LANES out[i] = 1 - k[3]; return;
    case 15: LANES out[i] = second[c][i]; return;
    case 16: LANES out[i] = 1 - second[c][i]; return;
    case 17: LANES out[i] = second[3][i]; return;
    case 18: LANES out[i] = 1 - second[3][i]; return;
    default: LANES out[i] = 1; return;
    }
}

void lay(const How& h, const uint32_t (*color)[kLanes], const uint32_t (*with)[kLanes], const float dst[4][kLanes], float out[4][kLanes]) {
    alignas(64) float src[4][kLanes], second[4][kLanes] = {};
    memcpy(src, color, sizeof src);
    if (with != nullptr) memcpy(second, with, sizeof second);
    // (a format of 0 to 1, or -1 to 1, holds what goes into the blend to that, not its result alone)
    if (h.range != 0) {
        const float low = h.range == How::kUnorm ? 0.0f : -1.0f;
        for (uint32_t c = 0; c < 4; c++) LANES src[c][i] = std::min(std::max(src[c][i], low), 1.0f);
        if (with != nullptr) {
            for (uint32_t c = 0; c < 4; c++) LANES second[c][i] = std::min(std::max(second[c][i], low), 1.0f);
        }
    }
    const uint32_t rgb = h.rgbOp, alpha = h.alphaOp;
    auto over = [](uint32_t s, uint32_t d) { return (s == 1 || s == 4) && d == 5; };
    if (rgb == 0 && alpha == 0 && over(h.srcRgb, h.dstRgb) && over(h.srcAlpha, h.dstAlpha) && (h.is & How::kLong) == 0) {
        // source over, the colour multiplied by its alpha already or here: what nearly every layer of a screen is
        alignas(64) float rest[kLanes];
        LANES rest[i] = 1 - src[3][i];
        for (uint32_t c = 0; c < 4; c++) {
            const float* __restrict s = src[c];
            const float* __restrict d = dst[c];
            const float* __restrict a = src[3];
            float* __restrict o = out[c];
            if ((c < 3 ? h.srcRgb : h.srcAlpha) == 1) LANES o[i] = __builtin_fmaf(s[i], 1.0f, d[i] * rest[i]);
            else LANES o[i] = __builtin_fmaf(s[i], a[i], d[i] * rest[i]);
        }
        return;
    }
    for (uint32_t c = 0; c < 4; c++) {
        const uint32_t op = c < 3 ? rgb : alpha;
        if (op >= 3) {
            if (op == 3) LANES out[c][i] = std::min(src[c][i], dst[c][i]);
            else LANES out[c][i] = std::max(src[c][i], dst[c][i]);
            continue;
        }
        alignas(64) float fs[kLanes], fd[kLanes];
        factor(c < 3 ? h.srcRgb : h.srcAlpha, c, h.constant, src, dst, second, fs);
        factor(c < 3 ? h.dstRgb : h.dstAlpha, c, h.constant, src, dst, second, fd);
        if (op == 0) LANES out[c][i] = __builtin_fmaf(src[c][i], fs[i], dst[c][i] * fd[i]);
        else if (op == 1) LANES out[c][i] = src[c][i] * fs[i] - dst[c][i] * fd[i];
        else LANES out[c][i] = dst[c][i] * fd[i] - src[c][i] * fs[i];
    }
}

}  // namespace

void coloursCpp(const How& h, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes], const uint32_t dst[4][kLanes], uint32_t out[4][kLanes]) {
    alignas(64) float there[4][kLanes], made[4][kLanes];
    memcpy(there, dst, sizeof there);
    lay(h, color, second, there, made);
    memcpy(out, made, sizeof made);
}

void wordsCpp(const How& h, bool bgra, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes], uint32_t raw[kLanes]) {
    alignas(64) float out[4][kLanes];
    const uint32_t shift[4] = {bgra ? 16u : 0u, 8, bgra ? 0u : 16u, 24};
    if (h.on()) {
        alignas(64) float dst[4][kLanes];
        for (uint32_t c = 0; c < 4; c++) LANES dst[c][i] = texel::fraction<255>(float(int32_t(raw[i] >> shift[c] & 0xff)));
        lay(h, color, second, dst, out);
    } else {
        memcpy(out, color, sizeof out);
    }
    uint32_t keep = 0;
    for (uint32_t c = 0; c < 4; c++) keep |= h.channels >> c & 1 ? 0 : 0xffu << shift[c];
    if (keep == 0) {
        LANES raw[i] = 0;
    } else {
        LANES raw[i] &= keep;
    }
    for (uint32_t c = 0; c < 4; c++) {
        if ((h.channels >> c & 1) == 0) continue;
        const float* __restrict f = out[c];
        LANES raw[i] |= texel::unorm(f[i], 255.0f) << shift[c];
    }
}

#ifndef ARCTURUS_ENGINE_RUST
void colours(const How& h, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes], const uint32_t dst[4][kLanes], uint32_t out[4][kLanes]) {
    coloursCpp(h, color, second, dst, out);
}
void words(const How& h, bool bgra, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes], uint32_t raw[kLanes]) {
    wordsCpp(h, bgra, color, second, raw);
}
#endif

}  // namespace arcturus::engine::cpu::blend
