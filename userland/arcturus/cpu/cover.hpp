// What a triangle, or a point's square, covers of a tile: blocks of eight by four pixels with a bit a pixel, or runs of
// pixels. From numbers alone: what cpu/setup.hpp made of it.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (cover.cpp) and one in Rust (rust/src/cover.rs), which are to agree to the bit.
#pragma once

#include <algorithm>
#include <cstdint>

#include "cpu/setup.hpp"

namespace arcturus::engine::cpu::cover {

using setup::kSub, setup::Tri;

constexpr uint32_t kTile = 64, kBlockW = 8, kBlockH = 4;   // in pixels
constexpr uint32_t kMostBlocks = (kTile / kBlockW) * (kTile / kBlockH), kMostSamples = 4;

// where in a pixel each sample lies, in sixteenths: the pattern every GPU has for 2 and 4
constexpr int32_t kAt[5][kMostSamples][2] = {{}, {{8, 8}}, {{12, 12}, {4, 4}}, {}, {{6, 2}, {14, 6}, {2, 10}, {10, 14}}};

// The pixel of a block that a lane is: quads of two by two, four a row.
constexpr int32_t laneX(uint32_t i) { return int32_t((i >> 2 & 3) * 2 + (i & 1)); }
constexpr int32_t laneY(uint32_t i) { return int32_t((i >> 4) * 2 + (i >> 1 & 1)); }

struct Rect {
    int32_t x0, y0, x1, y1;        // past the last
    bool empty() const { return x0 >= x1 || y0 >= y1; }
};
struct Block {
    int32_t x, y;
    uint32_t hit[kMostSamples];    // the lanes covered, a sample
};
struct Run {
    int32_t from, to;              // past the last; empty where FROM is not less
};

// The edges of T, a bit each, that do not have the centre of every pixel of R on their inner side.
inline uint32_t open(const Tri& t, const Rect& r) {
    uint32_t bits = 0;
    for (uint32_t k = 0; k < 3; k++) {
        const int64_t e = t.a[k] * (int64_t(r.x0) * kSub + kSub / 2) + t.b[k] * (int64_t(r.y0) * kSub + kSub / 2) + t.c[k];
        const int64_t across = t.a[k] * int64_t(kSub) * (r.x1 - 1 - r.x0), down = t.b[k] * int64_t(kSub) * (r.y1 - 1 - r.y0);
        if (e + std::min<int64_t>(0, across) + std::min<int64_t>(0, down) < 0) bits |= 1u << k;
    }
    return bits;
}

// blocks: those of a pass of SAMPLES (1, 2, 4) that T covers any of within R, which is not empty and lies in one tile, row
// by row into OUT, which holds kMostBlocks; how many.
// runs: for a triangle and one sample, the pixels of each row of R it covers into OUT, which holds R's rows (kTile at most).
// True: it covers all of R, and OUT is as it was.
#define ARCTURUS_ENGINE_COVER(WHO)                                                   \
    uint32_t blocks##WHO(const Tri& t, const Rect& r, uint32_t samples, Block* out); \
    bool runs##WHO(const Tri& t, const Rect& r, Run* out);
ARCTURUS_ENGINE_COVER(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_COVER(Rust)
#endif
ARCTURUS_ENGINE_COVER()
#undef ARCTURUS_ENGINE_COVER

}  // namespace arcturus::engine::cpu::cover
