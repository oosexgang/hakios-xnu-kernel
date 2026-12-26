// What a texture and a sampler are to an A6xx, as the words its tables hold: TEX_CONST's 16 and TEX_SAMP's 4, made from
// numbers alone. Which numbers a texture has is core/texture.cpp's. In C++ (descriptors.cpp) and, with RUST=1, in Rust
// (rust/src/descriptors.rs), which is then what it is.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

#include "adreno/a6xx.hpp"

namespace arcturus::engine::descriptors {

struct View {
    enum Is : uint32_t {
        kAlpha = 1,        // the format has one: without it the fourth component reads 1
        kSrgb = 2,
        kDepth = 4,        // a depth plane: tiled, its first level alone
        kCompressed = 8,   // (UBWC) tiled, the second address its flags'
        kTwoPlane = 16,    // luma, the second address its chroma's
    };
    uint64_t address = 0;
    uint64_t slice = 0;    // from one layer, face or slice to the next, in bytes
    uint64_t bytes = 0;    // all of the levels, 0 where there is one
    uint64_t second = 0;
    uint32_t width = 0, height = 0, depth = 1, pitch = 0;
    uint32_t pitchAlign = 0;   // log2 of what a level's pitch is a multiple of, in 64s
    uint32_t format = 0, swap = 0, levels = 1, samples = 1;
    uint32_t type = 2;         // Metal's (texture.hpp: TextureType)
    uint32_t secondPitch = 0, secondLayer = 0, blockLogW = 0, blockLogH = 0;   // (the last three the flags')
    uint8_t swizzle[4] = {2, 3, 4, 5};   // Metal's: zero, one, red, green, blue, alpha
    uint32_t is = 0;
};

// a sampler, by the numbers of Metal's enums, each one of them (makeSampler has looked)
struct Sampling {
    uint32_t min = 0, mag = 0, mip = 0, s = 0, t = 0, r = 0;
    uint32_t anisotropy = 1, compare = 0, border = 0;
    uint32_t pixels = 0;   // coordinates in pixels, not 0 to 1
    float lodMin = 0, lodMax = 0;
};

a6xx::TexConst sampledCpp(const View& v);   // as a shader samples it
a6xx::TexConst storedCpp(const View& v);    // as a shader stores into it
a6xx::TexSamp samplerCpp(const Sampling& s);
#ifdef ARCTURUS_ENGINE_RUST
a6xx::TexConst sampledRust(const View& v);
a6xx::TexConst storedRust(const View& v);
a6xx::TexSamp samplerRust(const Sampling& s);
inline a6xx::TexConst sampled(const View& v) { return sampledRust(v); }
inline a6xx::TexConst stored(const View& v) { return storedRust(v); }
inline a6xx::TexSamp sampler(const Sampling& s) { return samplerRust(s); }
#else
inline a6xx::TexConst sampled(const View& v) { return sampledCpp(v); }
inline a6xx::TexConst stored(const View& v) { return storedCpp(v); }
inline a6xx::TexSamp sampler(const Sampling& s) { return samplerCpp(s); }
#endif

}  // namespace arcturus::engine::descriptors
