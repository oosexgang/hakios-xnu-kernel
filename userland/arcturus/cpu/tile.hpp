// One tile of a pass, painted from the triangles that reach it: what they cover, the fragment stage over it, the tests, and
// what is left in the attachments. A tile is one worker's alone, and no two of a pass share a pixel.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (tile.cpp) and one in Rust (rust/src/tile.rs), which are to leave the same bytes.
#pragma once

#include "cpu/blend.hpp"
#include "cpu/cpu.hpp"
#include "cpu/depth.hpp"
#include "cpu/setup.hpp"
#include "cpu/target.hpp"

namespace arcturus::engine::cpu::tile {

struct Pass {
    target::Target color[kMaxColorOutputs], depth, stencil;   // stencil: the same pixels' other plane
    uint32_t width = 0, height = 0, samples = 1;
    bool shortWays = true;         // cpu.hpp's shortWays()
    bool watched = false;          // how long each draw takes is kept (spent())
};

// a draw as its tiles see it, worked out once
struct Draw {
    typedef uint32_t Bits;
    static constexpr Bits kDual = 1,        // the stage has a second colour for the blend
        kWritesDepth = 2, kWritesMask = 4,  // and a depth, and a sample mask
        kEarly = 8,                         // the tests come before it
        kFetches = 16,                      // it reads what the attachments hold
        kPerSample = 32,                    // it runs once a sample
        kToCoverage = 64,                   // the alpha of colour 0 says how many of a pixel's samples are drawn
        kOnlyColours = 128,                 // it leaves nothing but colours
        kMoves = 256,                       // it reads a varying away from the pixel's centre
        kWashes = 512,                      // a triangle of one colour may be laid down as one
        kKeepsDepth = 1024,                 // the depths that pass are written
        kPastRange = 2048;                  // depths beyond the range are drawn, tested at its end and told the stage as they are
    const uint32_t* words;         // the fragment stage's program
    const Environment* env;
    const uint32_t* varyings;      // the words of a vertex it reads, for one that may wash
    size_t varyingCount;
    uint64_t systems;              // the numbers of the pipeline it reads (System), a bit each
    uint64_t* counter;             // the pixels that pass are added here, or nullptr
    const char* name;              // the program's, where a pass is watched
    blend::How blend[kMaxColorOutputs];
    depth::Tests tests;
    float low, high;               // the viewport's depths
    Bits is;
    uint32_t lands;                // the colours it leaves anything of in an attachment
    uint32_t toOne;                // those whose alpha is made 1
    uint32_t hides;                // those it leaves nothing to be seen of what lies under it
    bool reads(System s) const { return systems >> s & 1; }
};
struct Item {
    const Draw* draw;
    const setup::Tri* tri;
};
// a worker's memory: as many slots, and as much of a lane's own memory, as the most of any stage in the list
struct Room {
    uint32_t* slots;
    uint8_t* scratch;
};

// The tile TX, TY of P, by what LIST has for it, in order.
void paintCpp(const Pass& p, uint32_t tx, uint32_t ty, const Item* list, size_t count, const Room& room);
#ifdef ARCTURUS_ENGINE_RUST
void paintRust(const Pass& p, uint32_t tx, uint32_t ty, const Item* list, size_t count, const Room& room);
#endif
void paint(const Pass& p, uint32_t tx, uint32_t ty, const Item* list, size_t count, const Room& room);

// this thread's time since it was last asked, and pixels shaded, put down to the program NAME; nullptr: to nobody
void spent(const char* name, uint64_t shaded);

}  // namespace arcturus::engine::cpu::tile
