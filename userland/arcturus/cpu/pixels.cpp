// SPDX-License-Identifier: MIT
#include "cpu/pixels.hpp"

#include <algorithm>
#include <cstring>

namespace arcturus::engine::cpu::pixels {
namespace {

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

// where each lane of a block lies in it, and so each of a quad's four in the quad
alignas(64) constexpr float kX[32] = {0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 0, 1, 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7};
alignas(64) constexpr float kY[32] = {0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3, 2, 2, 3, 3};

inline float fused(float a, float b, float c) { return __builtin_fmaf(a, b, c); }

// OF(triangle, its first lane, lanes) over all of them: 32 of one triangle at once, or a quad's four
template <typename Of> void each(const Quads& q, const Of& of) {
    if (q.whole) return of(*q.tri[0], 0, 32);
    for (uint32_t k = 0; k < q.count; k++) of(*q.tri[k], 4 * k, 4);
}

}  // namespace

void linesCpp(const Quads& q, float sx, float sy, Values* v) {
    each(q, [&](const Tri& t, uint32_t from, uint32_t count) {
        const float ox = t.ox, oy = t.oy, l1x = t.l1x, l1y = t.l1y, l2x = t.l2x, l2y = t.l2y;
        float *__restrict l1 = &v->line[0][from], *__restrict l2 = &v->line[1][from];
        // (whole numbers this small are added as floats to the bit)
        const float x = float(q.x[from / 4]), y = float(q.y[from / 4]);
        for (uint32_t i = 0; i < count; i++) {
            const float fx = x + kX[i] + sx - ox, fy = y + kY[i] + sy - oy;
            l1[i] = fused(l1x, fx, l1y * fy), l2[i] = fused(l2x, fx, l2y * fy);
        }
    });
}

void depthsCpp(const Quads& q, const Values& v, float low, float high, float z[32]) {
    each(q, [&](const Tri& t, uint32_t from, uint32_t count) {
        const float z0 = t.z[0], z1 = t.z[1] - z0, z2 = t.z[2] - z0;
        const float *l1 = &v.line[0][from], *l2 = &v.line[1][from];
        float* __restrict to = &z[from];
        for (uint32_t i = 0; i < count; i++) to[i] = std::min(std::max(fused(z2, l2[i], fused(z1, l1[i], z0)), low), high);
    });
}

void correctCpp(const Quads& q, bool moves, Values* v) {
    each(q, [&](const Tri& t, uint32_t from, uint32_t count) {
        const float w0 = t.w[0], w1 = t.w[1] - w0, w2 = t.w[2] - w0, t1 = t.w[1], t2 = t.w[2];
        const float *__restrict l1 = &v->line[0][from], *__restrict l2 = &v->line[1][from];
        float *__restrict c1 = &v->correct[0][from], *__restrict c2 = &v->correct[1][from], *__restrict w = &v->w[from];
        for (uint32_t i = 0; i < count; i++) w[i] = fused(w2, l2[i], fused(w1, l1[i], w0));
        if (t.level) {
            memcpy(c1, l1, 4 * count), memcpy(c2, l2, 4 * count);
        } else {
            for (uint32_t i = 0; i < count; i++) c1[i] = l1[i] * t1 / w[i], c2[i] = l2[i] * t2 / w[i];
        }
        if (!moves) return;
        const float to[2][2] = {{t.l1x, t.l2x}, {t.l1y, t.l2y}};
        for (uint32_t way = 0; way < 2; way++) {
            float (*out)[32] = way == 0 ? v->right : v->down;
            const float a = to[way][0], b = to[way][1], a1 = a * t1, b2 = b * t2, by = fused(w1, a, w2 * b);
            float *__restrict o0 = &out[0][from], *__restrict o1 = &out[1][from], *__restrict o2 = &out[2][from], *__restrict o3 = &out[3][from];
            for (uint32_t i = 0; i < count; i++) o2[i] = a, o3[i] = b;
            if (t.level) {
                for (uint32_t i = 0; i < count; i++) o0[i] = a, o1[i] = b;
            } else {
                for (uint32_t i = 0; i < count; i++) o0[i] = fused(-c1[i], by, a1) / w[i], o1[i] = fused(-c2[i], by, b2) / w[i];
            }
        }
    });
}

#ifndef ARCTURUS_ENGINE_RUST
void lines(const Quads& q, float sx, float sy, Values* v) { linesCpp(q, sx, sy, v); }
void depths(const Quads& q, const Values& v, float low, float high, float z[32]) { depthsCpp(q, v, low, high, z); }
void correct(const Quads& q, bool moves, Values* v) { correctCpp(q, moves, v); }
#endif

}  // namespace arcturus::engine::cpu::pixels
