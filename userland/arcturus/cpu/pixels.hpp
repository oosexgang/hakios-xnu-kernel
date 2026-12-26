// What the 32 pixels that wait for a fragment stage are given by their triangles: the shares of the vertices at each, in the
// window and with the perspective, how those change from a pixel to the next, and the depth. From numbers alone.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (pixels.cpp) and one in Rust (rust/src/pixels.rs), which are to agree to the bit: what is
// multiplied and added in one step is written out as such, and nothing else is.
#pragma once

#include <cstdint>

#include "cpu/setup.hpp"

namespace arcturus::engine::cpu::pixels {

using setup::Tri;

// quads of two by two pixels, four lanes each
struct Quads {
    const Tri* tri[8];
    int32_t x[8], y[8];            // the first pixel of each
    uint32_t count;
    uint32_t whole;                // they are one block of one triangle, its eight in their order
};
struct alignas(64) Values {
    float line[2][32];             // the second vertex's share and the third's, linear in the window
    float correct[2][32];          // and with the perspective
    float w[32];                   // 1 / w
    float right[4][32], down[4][32];   // what a pixel right adds, and one down: to the two of `correct`, then of `line`
};

// lines: `line` at SX, SY of each pixel.
// depths: the depth at each of `line`, held to LOW and HIGH.
// correct: `correct` and `w`, and with MOVES `right` and `down`, from `line`.
// The lanes past the last quad are left as they are, or made anything.
#define ARCTURUS_ENGINE_PIXELS(WHO)                                                         \
    void lines##WHO(const Quads& q, float sx, float sy, Values* v);                          \
    void depths##WHO(const Quads& q, const Values& v, float low, float high, float z[32]);   \
    void correct##WHO(const Quads& q, bool moves, Values* v);
ARCTURUS_ENGINE_PIXELS(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_PIXELS(Rust)
#endif
ARCTURUS_ENGINE_PIXELS()
#undef ARCTURUS_ENGINE_PIXELS

}  // namespace arcturus::engine::cpu::pixels
