// PVRTC1 to RGBA8, to the bit what an Apple GPU reads out of the same blocks (pvrtc.hpp).
//
// SPDX-License-Identifier: MIT
//
// Written from the format's description, and its roundings settled by an M1 Pro's GPU: random blocks of every mode, in every
// size from 1 x 1 to 256 x 256, read by a shader there and decoded here (validation/metal/pvrtc.mm), over forty million
// channels and none that differs.
#include "pvrtc.hpp"

#include <algorithm>
#include <cstring>

#include "arcturus-engine/texture.hpp"

namespace arcturus::engine {

uint64_t pvrtcBytes(uint32_t w, uint32_t h, uint32_t bpp) {
    const uint32_t bw = bpp == 2 ? 8 : 4;
    return uint64_t(std::max<uint32_t>((w + bw - 1) / bw, 2)) * std::max<uint32_t>((h + 3) / 4, 2) * 8;
}

void decodePvrtc(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba) {
#ifdef ARCTURUS_ENGINE_RUST
    pvrtc::decodeRust(data, w, h, bpp, rgba);
#else
    pvrtc::decodeCpp(data, w, h, bpp, rgba);
#endif
}

namespace pvrtc {
namespace {

constexpr int kBlockH = 4;

// a block's place in PVRTC1's order: the bits of its x and y interleaved, y's lower, for as many bits as the smaller of
// the two counts has; the larger coordinate's remaining bits above them
uint32_t twiddle(uint32_t x, uint32_t y, uint32_t wb, uint32_t hb) {
    const uint32_t least = std::min(wb, hb);
    uint32_t at = 0, shift = 0;
    for (uint32_t bit = 1; bit < least; bit <<= 1) {
        at |= (y & bit ? 1u : 0u) << shift | (x & bit ? 2u : 0u) << shift;
        shift += 2;
    }
    return at | ((wb > hb ? x : y) >> (shift / 2)) << shift;
}

// two colours, red, green, blue and alpha
struct Pair {
    int a[4], b[4];
};

// colour A (the word's low half) and B (its high half), as 5-bit red, green, blue and 4-bit alpha: an opaque colour
// (the top bit set) is RGB 554 for A, 555 for B; a translucent one ARGB 3443 for A, 3444 for B, widened the same way
Pair coloursOf(uint32_t c) {
    Pair p;
    auto bits = [c](int from, uint32_t mask) { return int(c >> from & mask); };
    if (c & 0x8000) {
        p.a[0] = bits(10, 0x1f), p.a[1] = bits(5, 0x1f), p.a[2] = bits(0, 0x1e) | bits(4, 1), p.a[3] = 0xf;
    } else {
        p.a[0] = bits(7, 0x1e) | bits(11, 1), p.a[1] = bits(3, 0x1e) | bits(7, 1), p.a[2] = int(c << 1 & 0x1c) | bits(2, 3), p.a[3] = bits(11, 0xe);
    }
    if (c & 0x80000000u) {
        p.b[0] = bits(26, 0x1f), p.b[1] = bits(21, 0x1f), p.b[2] = bits(16, 0x1f), p.b[3] = 0xf;
    } else {
        p.b[0] = bits(23, 0x1e) | bits(27, 1), p.b[1] = bits(19, 0x1e) | bits(23, 1), p.b[2] = bits(15, 0x1e) | bits(19, 1), p.b[3] = bits(27, 0xe);
    }
    return p;
}

// P with the weight N and Q with M
Pair mix(const Pair& p, int n, const Pair& q, int m) {
    Pair r;
    for (int c = 0; c < 4; c++) r.a[c] = p.a[c] * n + q.a[c] * m, r.b[c] = p.b[c] * n + q.b[c] * m;
    return r;
}

// a level's blocks, which wrap at its edges
struct Level {
    const uint8_t* data;
    int bw;             // a block's texels across: 4, or 8 at 2 bits a texel
    int across, down;   // the blocks the level's texels lie in
    uint32_t wb, hb;    // the blocks it is stored as: never fewer than two either way

    Level(const uint8_t* d, uint32_t w, uint32_t h, uint32_t bpp)
        : data(d), bw(bpp == 2 ? 8 : 4), across(int((w + uint32_t(bw) - 1) / uint32_t(bw))), down(int((h + 3) / 4)),
          wb(std::max<uint32_t>(uint32_t(across), 2)), hb(std::max<uint32_t>(uint32_t(down), 2)) {}

    // block (X, Y)'s word: HALF 0 its modulation, 1 its colours. X and Y from -1 to one past the last
    uint32_t word(int x, int y, int half) const {
        const int bx = x < 0 ? across - 1 : x == across ? 0 : x, by = y < 0 ? down - 1 : y == down ? 0 : y;
        const uint8_t* p = data + 8ull * twiddle(uint32_t(bx), uint32_t(by), wb, hb) + 4 * half;
        return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
    }

    // how much of B texel (X, Y) has, in eighths, in a block of 2 bits a texel: one bit says 0 or 8 (its colours' bit 0
    // clear); else every other texel, as on a chessboard, has two bits at its own place and the next. -1: one between those
    int stored(int x, int y) const {
        const int bx = x < 0 ? -1 : x / 8, by = y < 0 ? -1 : y / kBlockH, tx = x & 7, ty = y & 3, i = ty * 8 + tx;
        const uint32_t m = word(bx, by, 0);
        if ((word(bx, by, 1) & 1) == 0) return m >> i & 1 ? 8 : 0;
        if ((x ^ y) & 1) return -1;
        uint32_t v = m >> (i & ~1) & 3;
        // two of the stored have given their low bit away -- the first, to say that the block goes one way (between()), and
        // then the one in the middle, to say which -- and have their high bit twice
        if (i == 0 || (i == 20 && (m & 1))) v = (v & 2) | v >> 1;
        constexpr int kEighths[4] = {0, 3, 5, 8};
        return kEighths[v];
    }
    int between(int x, int y) const {
        const uint32_t m = word(x / 8, y / kBlockH, 0);
        const bool oneWay = (m & 1) != 0, upright = (m >> 20 & 1) != 0;
        if (!oneWay) return (stored(x - 1, y) + stored(x + 1, y) + stored(x, y - 1) + stored(x, y + 1) + 2) / 4;
        return upright ? (stored(x, y - 1) + stored(x, y + 1) + 1) / 2 : (stored(x - 1, y) + stored(x + 1, y) + 1) / 2;
    }
};

}  // namespace

uint64_t blocksReached(uint32_t w, uint32_t h, uint32_t bpp) {
    if (w == 0 || h == 0) return 0;
    // (the order rises with either coordinate, so the last of both is the furthest; a level of one block's width or height
    // has only the first there)
    const Level l(nullptr, w, h, bpp);
    return uint64_t(twiddle(l.wb - 1, l.hb - 1, l.wb, l.hb)) + 1;
}

// Each texel's two colours are its four nearest blocks' A and B, weighted by where it lies between their centres, and its
// own block says how much of each: at 4 bits a texel 0, 3, 5 or 8 eighths of B, or, in a block whose colours' bit 0 is set
// (punch-through), 0, 4, 4 with no alpha, or 8.
void decodeCpp(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba) {
    const Level l(data, w, h, bpp);
    const int bw = l.bw, W = int(w), H = int(h);
    for (int y = 0; y < H; y++) {
        const int by = y < kBlockH / 2 ? -1 : (y - kBlockH / 2) / kBlockH, down = y - kBlockH / 2 - by * kBlockH;
        // the colours on the line through the centres of the blocks in column BX, at this row
        auto column = [&](int bx) { return mix(coloursOf(l.word(bx, by, 1)), kBlockH - down, coloursOf(l.word(bx, by + 1, 1)), down); };
        int bx = -1;
        Pair left = column(bx), right = column(bx + 1);
        for (int x = 0; x < W; x++) {
            if (x - bw / 2 == (bx + 1) * bw) {
                bx++;
                left = right;
                right = column(bx + 1);
            }
            const int along = x - bw / 2 - bx * bw;
            const Pair p = mix(left, bw - along, right, along);
            const uint32_t m = l.word(x / bw, y / kBlockH, 0);
            int eighths;
            bool clear = false;
            if (bpp == 2) {
                eighths = l.stored(x, y);
                if (eighths < 0) eighths = l.between(x, y);
            } else {
                const uint32_t v = m >> 2 * ((y & 3) * 4 + (x & 3)) & 3;
                const bool punch = (l.word(x / 4, y / kBlockH, 1) & 1) != 0;
                eighths = v == 0 ? 0 : v == 3 ? 8 : punch ? 4 : v == 1 ? 3 : 5;
                clear = punch && v == 2;
            }
            uint8_t* out = rgba + (uint64_t(y) * w + uint64_t(x)) * 4;
            // (the weights add up to 16, and to 32 at 2 bits: 5 bits and then 4 widened to 8 out of that many parts)
            const int more = bw == 8 ? 1 : 0;
            for (int c = 0; c < 4; c++) {
                auto widened = [&](int v) { return c < 3 ? (v >> (6 + more)) + (v >> (1 + more)) : (v >> (4 + more)) + (v >> more); };
                out[c] = uint8_t((widened(p.a[c]) * (8 - eighths) + widened(p.b[c]) * eighths) / 8);
            }
            if (clear) out[3] = 0;
        }
    }
}

}  // namespace pvrtc
}  // namespace arcturus::engine
