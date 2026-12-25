// From what a draw names to what is shaded and set up: its indices, each vertex once, the primitives they make; and the
// vertices' outputs put where the setup reads them. From numbers alone, into memory the caller has.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (assemble.cpp) and one in Rust (rust/src/assemble.rs), which are to agree to the word.
#pragma once

#include <cstddef>
#include <cstdint>

#include "core/render.hpp"

namespace arcturus::engine::cpu::assemble {

// The indices of a draw. The largest number of their type begins a primitive anew, in lists as in strips.
struct Indices {
    const uint8_t* data;
    uint64_t bytes, from;          // of the buffer from DATA on; the first drawn
    uint32_t wide, count;          // four bytes each, else two
    uint32_t restart() const { return wide ? ~0u : 0xffffu; }
};
constexpr uint32_t sidesOf(Primitive p) { return p == Primitive::kPoint ? 1 : p == Primitive::kLine || p == Primitive::kLineStrip ? 2 : 3; }
constexpr bool isStrip(Primitive p) { return p == Primitive::kLineStrip || p == Primitive::kTriangleStrip; }
// the words that once() needs in PLACES, and primitives() in OUT
size_t placesFor(uint32_t count, const uint32_t range[2]);
inline size_t mostWords(Primitive p, uint32_t count) { return size_t(count) * (isStrip(p) ? sidesOf(p) : 1); }

// read: the indices into OUT, 0 for one past the end, and the least and the most of them into RANGE; false where every one is
// the restart.
// once: each of the COUNT at INDEX becomes its place in VERTICES, where each is once; how many those are.
// primitives: the vertices of each, the one that provokes first, the strip's odd triangles turned back round; how many words.
// keep: the first COUNT lanes of the CHANNELS rows at FROM, lane by lane.
#define ARCTURUS_ENGINE_ASSEMBLE(WHO)                                                                                                            \
    bool read##WHO(const Indices& in, uint32_t* out, uint32_t range[2]);                                                                         \
    uint32_t once##WHO(uint32_t* index, uint32_t count, uint32_t restart, const uint32_t range[2], uint32_t* places, size_t room, uint32_t* vertices); \
    size_t primitives##WHO(Primitive kind, const uint32_t* index, uint32_t count, uint32_t restart, uint32_t* out);                               \
    void keep##WHO(const uint32_t (*from)[32], uint32_t channels, uint32_t count, uint32_t* to);
ARCTURUS_ENGINE_ASSEMBLE(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_ASSEMBLE(Rust)
#endif
ARCTURUS_ENGINE_ASSEMBLE()
#undef ARCTURUS_ENGINE_ASSEMBLE

}  // namespace arcturus::engine::cpu::assemble
