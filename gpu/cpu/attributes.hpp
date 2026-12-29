// What a vertex stage is given of each vertex: its attributes, out of the buffers they lie in.
//
// SPDX-License-Identifier: MIT
//
// fetch() is there in C++ (attributes.cpp) and in Rust (rust/src/attributes.rs), which are to agree to the bit.
#pragma once

#include "core/render.hpp"
#include "cpu/cpu.hpp"

namespace gpu::engine::cpu::attributes {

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
#define GPU_ATTRIBUTES(WHO) void fetch##WHO(const Attribute& f, const uint32_t element[kLanes], uint32_t count, uint32_t out[4][kLanes]);
GPU_ATTRIBUTES(Cpp)
#ifdef GPU_RUST
GPU_ATTRIBUTES(Rust)
#endif
GPU_ATTRIBUTES()
#undef GPU_ATTRIBUTES

}  // namespace gpu::engine::cpu::attributes
