// A copy between two textures -- texel for texel, scaled, turned, or a resolve -- held against what the two are, for every way it
// is carried out, as draw_state.hpp has it for a draw's state. The C++ is in copy_state.cpp, the Rust in rust/src/copy_state.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "core/render.hpp"
#include "core/texture.hpp"

namespace arcturus::engine::copy_state {

struct Side {
    enum Is : uint32_t {
        kDepth = 1,
        kPlanes = 2,           // luma and chroma, of two sizes
        kBlocks = 4,           // texels in blocks
        kCompressed = 8,       // by the GPU itself (UBWC)
        kWhole = 16,           // of whole numbers
        kFarAway = 32,         // its memory is mapped nowhere in this process
    };
    uint32_t format, order, bytes;     // how its texels lie in memory: an sRGB format and its plain one are the same
    uint32_t samples, level, levels, slices, width, height, is;   // (the size is its level's)
    render::BlitRect at;
};

struct State {
    enum Is : uint32_t {
        kLinear = 1,           // filtered where it is scaled
        kSame = 2,             // one level of one texture, and one slice of it, on both sides
        // of who carries it out:
        kHere = 4,             // this processor or the CPU's side of a driver: the memory has to be mapped
        kTiledDepth = 8,       // a depth texture is tiled, and this copies rows
    };
    Side from, to;
    uint32_t turn, is;         // 0 to 5, a6xx_rotation's: the quarter turns are 1 and 3
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kPlanes,
        kDepth,
        kFormats,
        kLevels,
        kSlices,
        kOutside,              // a rectangle of its level, or an empty one
        kTurn,                 // no such one
        kCompressed,
        kTurnedMore,           // turned, and scaled, filtered or resolved too
        kIntoSamples,
        kScaledResolve,
        kFilteredWhole,
        kScaledBlocks,
        kOverlap,
        kUnmapped,
    };
    uint32_t what = kNone;
};

State stateOf(const Texture& from, uint32_t fromLevel, const render::BlitRect& s, const Texture& to, uint32_t toLevel, const render::BlitRect& d, bool linear, uint32_t turn, uint32_t of);
std::string words(const Refusal& r, const State& s, const char* from, const char* to);
// Whether it may be; OF: who carries it out, State::kHere and on
bool check(const Texture& from, uint32_t fromLevel, const render::BlitRect& s, const Texture& to, uint32_t toLevel, const render::BlitRect& d, bool linear, uint32_t turn, uint32_t of,
           std::string* why);

Refusal checkCpp(const State& s);
#ifdef ARCTURUS_ENGINE_RUST
Refusal checkRust(const State& s);
#endif

}  // namespace arcturus::engine::copy_state
