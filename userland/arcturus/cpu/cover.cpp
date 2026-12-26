// SPDX-License-Identifier: MIT
#include "cpu/cover.hpp"

#define LANES for (uint32_t i = 0; i < 32; i++)

namespace arcturus::engine::cpu::cover {
namespace {

// (as setup.cpp: rounded step by step)
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

// the lanes of the block from AT on that lie between FROM and TO, by how many of its first columns, or rows, do
struct First {
    uint32_t columns[kBlockW + 1] = {}, rows[kBlockH + 1] = {};
    constexpr First() {
        LANES {
            for (uint32_t n = uint32_t(laneX(i)) + 1; n <= kBlockW; n++) columns[n] |= 1u << i;
            for (uint32_t n = uint32_t(laneY(i)) + 1; n <= kBlockH; n++) rows[n] |= 1u << i;
        }
    }
};
constexpr First kFirst;
template <uint32_t N> uint32_t between(const uint32_t (&bits)[N], int32_t at, int32_t from, int32_t to) {
    auto of = [&](int32_t v) { return bits[std::min(std::max(v - at, 0), int32_t(N) - 1)]; };
    return of(to) & ~of(from);
}

struct Walk {
    const Rect& r;
    uint32_t samples;
    Block* out;
    uint32_t count = 0;

    // OF(sample, x, y) says which lanes of the block at x, y are covered
    template <typename Of> uint32_t blocks(const Of& of) {
        for (int32_t y = r.y0 & ~3; y < r.y1; y += kBlockH) {
            const uint32_t rows = between(kFirst.rows, y, r.y0, r.y1);
            for (int32_t x = r.x0 & ~7; x < r.x1; x += kBlockW) {
                Block b{x, y, {}};
                uint32_t any = 0;
                const uint32_t in = rows & between(kFirst.columns, x, r.x0, r.x1);
                for (uint32_t s = 0; s < samples; s++) any |= b.hit[s] = of(s, x, y) & in;
                if (any != 0) out[count++] = b;
            }
        }
        return count;
    }
};

// the edges that do not have every sample of R's blocks on their inner side
uint32_t cutting(const Tri& t, const Rect& r, uint32_t samples) {
    const int32_t low = samples == 1 ? 128 : 0, high = samples == 1 ? 128 : 256;
    const int64_t x0 = int64_t(r.x0 & ~7) * kSub + low, y0 = int64_t(r.y0 & ~3) * kSub + low;
    const int64_t x1 = int64_t(((r.x1 + 7) & ~7) - 1) * kSub + high, y1 = int64_t(((r.y1 + 3) & ~3) - 1) * kSub + high;
    uint32_t bits = 0;
    for (uint32_t e = 0; e < 3; e++) {
        if (t.a[e] * (t.a[e] < 0 ? x1 : x0) + t.b[e] * (t.b[e] < 0 ? y1 : y0) + t.c[e] < 0) bits |= 1u << e;
    }
    return bits;
}

}  // namespace

uint32_t blocksCpp(const Tri& t, const Rect& r, uint32_t samples, Block* out) {
    const int32_t (*at)[2] = kAt[samples];
    Walk walk{r, samples, out};
    if (t.square != 0) {
        return walk.blocks([&](uint32_t s, int32_t x, int32_t y) {
            const float sx = float(at[s][0]) / 16.0f, sy = float(at[s][1]) / 16.0f;
            uint32_t in = 0;
            LANES {
                const float fx = float(x + laneX(i)) + sx - t.ox, fy = float(y + laneY(i)) + sy - t.oy;
                in |= uint32_t(fx >= 0 && fx < t.square && fy >= 0 && fy < t.square) << i;
            }
            return in;
        });
    }
    struct Edge {
        int64_t a, b;              // what a pixel right adds, and one down
        int64_t at[kMostSamples];  // each sample's value in the window's first pixel
        int64_t least, most;       // what a lane adds to it, at the least and the most
        int32_t step[32];
    } edges[3];
    uint32_t count = 0;
    const uint32_t cut = cutting(t, r, samples);
    for (uint32_t e = 0; e < 3; e++) {
        if ((cut >> e & 1) == 0) continue;
        Edge& to = edges[count++];
        const int32_t a = t.a[e], b = t.b[e];
        to.a = a, to.b = b;
        // (a whole pixel adds whole steps, so that what is below one may go first)
        for (uint32_t s = 0; s < samples; s++) to.at[s] = (int64_t(a) * at[s][0] * 16 + int64_t(b) * at[s][1] * 16 + t.c[e]) >> 8;
        to.least = std::min(0, 7 * a) + std::min(0, 3 * b), to.most = std::max(0, 7 * a) + std::max(0, 3 * b);
        LANES to.step[i] = a * laneX(i) + b * laneY(i);
    }
    return walk.blocks([&](uint32_t s, int32_t x, int32_t y) {
        uint32_t in = ~0u;
        for (uint32_t e = 0; e < count; e++) {
            const Edge& g = edges[e];
            const int64_t v = g.a * x + g.b * y + g.at[s];
            if (v + g.most < 0) return 0u;
            if (v + g.least >= 0) continue;
            // (the block straddles the edge, so the value here is within the block's own reach: 32 bits hold it)
            const int32_t from = int32_t(v);
            uint32_t off = 0;
            LANES off |= uint32_t(from + g.step[i] < 0) << i;
            in &= ~off;
        }
        return in;
    });
}

bool runsCpp(const Tri& t, const Rect& r, Run* out) {
    const uint32_t cut = open(t, r);
    if (cut == 0) return true;
    for (int32_t y = r.y0; y < r.y1; y++) out[y - r.y0] = Run{r.x0, r.x1};
    for (uint32_t k = 0; k < 3; k++) {
        if ((cut >> k & 1) == 0) continue;
        // the pixels of a row with a * x + v >= 0
        const int64_t a = t.a[k] * int64_t(kSub), b = t.b[k] * int64_t(kSub);
        int64_t v = t.a[k] * (int64_t(r.x0) * kSub + kSub / 2) + t.b[k] * (int64_t(r.y0) * kSub + kSub / 2) + t.c[k];
        for (int32_t y = r.y0; y < r.y1; y++, v += b) {
            Run& row = out[y - r.y0];
            if (a > 0) {
                if (v < 0) row.from = int32_t(std::max<int64_t>(row.from, std::min<int64_t>(r.x0 + (-v + a - 1) / a, r.x1)));
            } else if (v < 0) {
                row.to = r.x0;
            } else if (a < 0) {
                row.to = int32_t(std::min<int64_t>(row.to, r.x0 + v / -a + 1));
            }
        }
    }
    return false;
}

#ifndef ARCTURUS_ENGINE_RUST
uint32_t blocks(const Tri& t, const Rect& r, uint32_t samples, Block* out) { return blocksCpp(t, r, samples, out); }
bool runs(const Tri& t, const Rect& r, Run* out) { return runsCpp(t, r, out); }
#endif

}  // namespace arcturus::engine::cpu::cover
