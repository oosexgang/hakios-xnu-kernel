// The depth and the stencil test of a block's 32 pixels at once: which pass, and what the stencil becomes. From numbers
// alone: whoever asks has read the two from the attachments, and writes them back.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (depth.cpp) and one in Rust (rust/src/depth.rs), which are to agree to the bit.
#pragma once

#include <cstdint>

namespace arcturus::engine::cpu::depth {

struct Face {
    uint32_t compare;              // MTLCompareFunction: the reference with what is there, both under readMask
    uint32_t operations[3];        // MTLStencilOperations: the stencil fails, the depth fails, both pass
    uint32_t readMask, writeMask, reference;   // (their low eight bits)
};
struct Tests {
    static constexpr uint32_t kDepth = 1, kStencil = 2;   // bits of `is`: which are done
    uint32_t is;
    uint32_t compare;              // the depth's MTLCompareFunction: the pixel's with what is there
    Face faces[2];                 // of what faces the eye, and of what does not
};

// Of the lanes of MASK those that pass, FRONT being those of triangles that face the eye. Z is the lanes' depths and WAS
// what the attachment holds (read for kDepth); STENCIL what it holds, and what it is to (for kStencil; another lane's stays).
#define ARCTURUS_ENGINE_DEPTH(WHO) \
    uint32_t run##WHO(const Tests& t, uint32_t mask, uint32_t front, const float z[32], const float was[32], uint8_t stencil[32]);
ARCTURUS_ENGINE_DEPTH(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_DEPTH(Rust)
#endif
ARCTURUS_ENGINE_DEPTH()
#undef ARCTURUS_ENGINE_DEPTH

}  // namespace arcturus::engine::cpu::depth
