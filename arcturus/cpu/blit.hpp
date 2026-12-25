// A rectangle of pixels written from another: pixel for pixel, turned, scaled, or each from its samples.
//
// SPDX-License-Identifier: MIT
//
// rows() is there in C++ (blit.cpp) and in Rust (rust/src/blit.rs), which are to agree to the bit: what is multiplied and
// added in one step is written out as such, and nothing else is.
#pragma once

#include "cpu/cpu.hpp"

namespace arcturus::engine::cpu::blit {

enum class Way : uint32_t {
    kCopy,       // as they are
    kTurn,       // `turn` says how
    kNearest,    // scaled, each from the pixel nearest
    kLinear,     // scaled, each from the four around it
    kFirst,      // each a pixel's first sample
    kMean,       // each the mean of its samples, of linear values
};
struct Blit {
    const uint8_t* from;           // the first pixel of each rectangle
    uint8_t* to;
    uint64_t fromPitch, toPitch;
    uint32_t fromWidth, fromHeight, width, height;   // in pixels, or kCopy's in blocks
    uint32_t bpp, samples;         // of a pixel (kFirst, kMean: of a sample) or a block
    uint32_t turn;                 // 1 to 3: by as many quarters; 4: mirrored across; 5: mirrored down
    PixelFormat format;
    Way way;
    uint32_t plain;                // plainOf(format)
};

// the formats whose channels are read and written by a way of their own: 1, four bytes from 0 to 1 in any order; 2, four
// halves; 0, any other
uint32_t plainOf(PixelFormat format);

// The rows FIRST up to LAST of what is written.
#define ARCTURUS_ENGINE_BLIT(WHO) void rows##WHO(const Blit& b, uint32_t first, uint32_t last);
ARCTURUS_ENGINE_BLIT(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_BLIT(Rust)
#endif
ARCTURUS_ENGINE_BLIT()
#undef ARCTURUS_ENGINE_BLIT

}  // namespace arcturus::engine::cpu::blit
