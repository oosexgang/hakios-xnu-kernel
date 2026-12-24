// render::link's work, in C++ (link.cpp) and, with RUST=1, in Rust (rust/src/link.rs), which is then what it is. Either says
// why it will not link as a number and what the number is about; link.cpp has the words.
//
// SPDX-License-Identifier: MIT
#pragma once

#include "arcturus-engine/render.hpp"

namespace arcturus::engine::render {

struct LinkRefusal {
    enum Why : uint32_t {
        kNone,
        kOutside,              // a varying past the VPC's locations: SLOT, and the location AT
        kNotWritten,           // a varying the vertex stage has no output for: SLOT
        kFull,                 // more varyings than the link has entries
        kNoPosition,           // the vertex stage writes none
        kHalfPosition,         // or in a half register
        kNoLocations,          // the varyings end AT, too near the last location for the position (and the point size)
        kFullForPosition,      // every entry a varying's
        kFullForPointSize,     // or the last one the position's
    } why = kNone;
    uint32_t slot = 0, at = 0;
};

// (whether the two are a vertex and a fragment stage is asked before)
LinkRefusal linkCpp(const Stage& vs, const Stage& fs, Linkage* out);
#ifdef ARCTURUS_ENGINE_RUST
LinkRefusal linkRust(const Stage& vs, const Stage& fs, Linkage* out);
#endif

}  // namespace arcturus::engine::render
