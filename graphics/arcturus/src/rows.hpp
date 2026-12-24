// Rows of bytes cut into the rectangles the 2D engine copies (render::encodeRows): in C++ (rows.cpp) and, with RUST=1, in
// Rust (rust/src/rows.rs), which is then what it is.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

#include "arcturus-engine/render.hpp"

namespace arcturus::engine::rows {

// The widest and the highest rectangle: GRAS_2D_*'s 14-bit coordinates, and the size turnip keeps x + width under
constexpr uint32_t kSide = 0x4000;

// One rectangle: W x H texels of BYTES each, FROM_X texels from the start of the first row at FROM, a multiple of 64 bytes
// as either pitch is
struct Piece {
    uint64_t from, to;
    uint32_t fromX, toX, w, h, fromPitch, toPitch, bytes, pad;
};

// What is left to cut
struct Cut {
    uint64_t from, to;          // the first byte of the row being cut
    uint64_t fromPitch, toPitch, width, done;   // in bytes, but WIDTH and DONE in texels
    uint32_t height, bytes, down, pad;          // the rows left, a texel's bytes, the rows that go together
};

#define ARCTURUS_ENGINE_ROWS(WHO)                                                                                                        \
    Cut cut##WHO(const render::Rows& rows);                                                                                              \
    bool next##WHO(Cut* cut, Piece* out);
ARCTURUS_ENGINE_ROWS(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_ROWS(Rust)
#endif
#undef ARCTURUS_ENGINE_ROWS

Cut cut(const render::Rows& rows);
bool next(Cut* cut, Piece* out);   // false: nothing is left

}  // namespace arcturus::engine::rows
