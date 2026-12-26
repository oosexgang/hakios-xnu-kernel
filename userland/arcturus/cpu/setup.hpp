// A draw's primitives made into triangles for the tiles: cut where they leave what can be seen, put into the window, their
// edges and planes worked out. From numbers alone: what the vertex stage wrote, and what the encoder had set.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (setup.cpp) and one in Rust (rust/src/setup.rs), which are to agree to the bit: neither
// multiplies and adds in one step.
#pragma once

#include <cstddef>
#include <cstdint>

namespace arcturus::engine::cpu::setup {

constexpr uint32_t kSub = 256;             // the steps of a pixel a position is snapped to
constexpr float kGuard = 16384.0f;         // a triangle reaching further than this from the window is clipped to it
constexpr uint32_t kMostCorners = 3 + 16;  // of what clipping leaves of a triangle: a corner more a plane, of 15
constexpr uint32_t kMostTris = 2 * kMostCorners;   // that a primitive becomes: each edge of such a polygon a line, each line two

// a triangle (or a point's square) ready for the tiles
struct Tri {
    int64_t c[3];                  // the edges: a * x + b * y + c in the steps of a pixel, 0 or more inside
    int32_t a[3], b[3];
    int32_t x0, y0, x1, y1;        // the pixels it may reach, x1 and y1 past the last
    float ox, oy;                  // the first vertex in the window, and what the other two's shares gain a pixel right and down
    float l1x, l1y, l2x, l2y;
    float z[3], w[3];              // depth; 1 / w
    const float* at[3];            // the varyings of each vertex, and of the one that provokes
    const float* flat;
    float square;                  // a point's side; 0 for a triangle
    uint32_t primitive;
    uint32_t front, level;         // LEVEL: every 1 / w the same, so nothing to correct for
};

struct Draw {
    enum : uint32_t { kDepthClamp = 1, kOutlined = 2, kCounterClockwise = 4 };
    // what the vertex stage wrote, VERTICES of each: 4 floats, STRIDE of varyings, 8 clip distances and a point size, the last
    // two nullptr where it writes none
    const float *position, *varyings, *distances, *sizes;
    uint64_t vertices;
    // SIDES vertices a primitive, EACH primitives an instance, whose vertices lie PER_INSTANCE after the last one's
    const uint32_t* primitives;
    uint32_t sides, each, perInstance, stride;
    uint32_t clips;                // the clip distances in use, a bit each
    uint32_t is, cull;             // CULL: MTLCullMode
    float centre[2], half[2];      // the viewport in pixels
    float near, range;
    float guard[2];                // how far out of it a triangle may reach, in halves of it
    int32_t seen[4];               // the scissor and the viewport, inside the window: x, y, x, y, past the last
    float bias[3];                 // constant, slope, clamp
    uint32_t pad;
};

// Where the triangles go, and the varyings of the vertices clipping makes
struct Room {
    Tri* tris;
    float* made;
    uint32_t trisRoom, madeRoom;   // how many triangles, how many floats
    uint32_t trisCount, madeCount;
};

// The primitives FROM to TO of DRAW (an instance's after another's) added to ROOM, as far as there is room for all one may
// become: the first not done, TO after the last. kMostTris triangles are enough to go on, and kMostCorners * STRIDE floats
// where a primitive has to be cut.
#define ARCTURUS_ENGINE_SETUP(WHO) uint32_t run##WHO(const Draw& draw, uint32_t from, uint32_t to, Room* room);
ARCTURUS_ENGINE_SETUP(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_SETUP(Rust)
#endif
#undef ARCTURUS_ENGINE_SETUP

uint32_t run(const Draw& draw, uint32_t from, uint32_t to, Room* room);

}  // namespace arcturus::engine::cpu::setup
