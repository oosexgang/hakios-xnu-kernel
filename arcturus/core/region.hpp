// A region of a texture and the rows a program has for it or wants of it, held against what the texture is: before any of its
// bytes are touched, by whichever way they go. The C++ is in region.cpp, the Rust in rust/src/region.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace arcturus::engine::region {

struct State {
    enum Is : uint32_t {       // what is asked
        kNotEmpty = 1,
        kSlices = 2,           // whether its slices are the texture's
        kPlace = 4,            // whether it is in its level, on whole blocks, and the rows as far apart as they are long
        kImages = 8,           // whether the images are as far apart as they are long
        kWholeRows = 16,       // ... the last row of one counted as far as the next would begin
    };
    uint64_t bytesPerRow, bytesPerImage;
    uint32_t is, level, levels, slices, width, height;     // (the size is the level's)
    uint32_t x, y, z, w, h, d;                             // in texels
    uint32_t blockW, blockH, bytes;                        // a block of the format: one texel, in most
    uint32_t unused;
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kEmpty,
        kSlices,
        kLevel,
        kOutside,
        kBlocks,               // part of a block
        kRow,
        kImage,
    };
    uint32_t what = kNone;
};

// The sentence for a refusal; NAME: the format's
std::string words(const Refusal& r, const State& s, const char* name);
Refusal check(const State& s);

Refusal checkCpp(const State& s);
#ifdef ARCTURUS_ENGINE_RUST
Refusal checkRust(const State& s);
#endif

}  // namespace arcturus::engine::region
