// A draw's vertex stage, a run of its vertices at a time: which each lane is, its attributes, the stage, and what it leaves put
// where the setup reads it.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (vertices.cpp) and one in Rust (rust/src/vertices.rs), which are to leave the same bytes.
#pragma once

#include "cpu/attributes.hpp"
#include "cpu/cpu.hpp"

namespace arcturus::engine::cpu::vertices {

constexpr uint32_t kAttributeRows = 4 * 31;

struct Draw {
    const uint32_t* words;         // the vertex stage's program
    const Environment* env;
    const attributes::Attribute* fetches;
    size_t fetchCount;
    const uint32_t* named;         // the vertices by number, less baseVertex; nullptr: they follow firstVertex
    // what is left of each, those of an instance after the last one's: 4 floats, a size, 8 clip distances, STRIDE varyings;
    // nullptr for what the stage does not write
    float *position, *sizes, *distances, *varyings;
    uint64_t total;                // vertices of all the instances
    uint32_t perInstance, stride;
    uint32_t firstVertex, baseVertex, baseInstance;
    uint32_t pad = 0;
};
// a worker's memory. It may keep it from one run of a draw to the next, and then FRESH is false: what is the same for all of
// the draw has been worked out there
struct Rows {
    uint32_t systems[kSystemCount][kLanes], given[kAttributeRows][kLanes], outputs[kMaxOutputs][kLanes];
};
struct Room {
    uint32_t* slots;
    uint8_t* scratch;
    Rows* rows;
    bool fresh;
};

// The vertices FIRST up to LAST of all of them, FIRST a multiple of kLanes.
#define ARCTURUS_ENGINE_VERTICES(WHO) void shade##WHO(const Draw& d, uint64_t first, uint64_t last, const Room& room);
ARCTURUS_ENGINE_VERTICES(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_VERTICES(Rust)
#endif
ARCTURUS_ENGINE_VERTICES()
#undef ARCTURUS_ENGINE_VERTICES

}  // namespace arcturus::engine::cpu::vertices
