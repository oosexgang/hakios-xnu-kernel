// What a vertex stage is given of each vertex: its attributes, out of the buffers they lie in.
//
// SPDX-License-Identifier: MIT
//
// fetch() is there in C++ (attributes.cpp) and in Rust (rust/src/attributes.rs), which are to agree to the bit.
#pragma once

#include "core/render.hpp"
#include "cpu/cpu.hpp"

namespace arcturus::engine::cpu::attributes {

enum class Number : uint8_t { kUint, kSint, kUnorm, kSnorm, kFloat };
struct Attribute {
    BufferView from;
    uint32_t stride, offset;
    uint32_t location, rate;       // [[attribute(location)]]; the instances that share an element
    Number number;
    uint8_t bits, channels;        // of a channel, 8 to 32, or 10 or 11 of the first ones of a packed word; how many, 1 to 4
    bool bgra, perInstance;
};
// F as numbers; false for a format that is not served
bool describe(VertexFormat f, Attribute* out);

// Four channels of each of COUNT vertices, whose elements ELEMENT names: zeros where one ends past the buffer, and 0, 0, 0
// and 1 for channels the format has not. The lanes from COUNT on are made anything.
#define ARCTURUS_ENGINE_ATTRIBUTES(WHO) void fetch##WHO(const Attribute& f, const uint32_t element[kLanes], uint32_t count, uint32_t out[4][kLanes]);
ARCTURUS_ENGINE_ATTRIBUTES(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_ATTRIBUTES(Rust)
#endif
ARCTURUS_ENGINE_ATTRIBUTES()
#undef ARCTURUS_ENGINE_ATTRIBUTES

}  // namespace arcturus::engine::cpu::attributes
