// What a pass's clear leaves of the numbers a program gives: Metal takes any four doubles for any format, and an Apple GPU makes
// of them what the format holds. The C++ is in clears.cpp, the Rust in rust/src/clears.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

#include "core/texture.hpp"

namespace arcturus::engine::clears {

struct Channels {
    enum Holds : uint32_t {
        kPart,         // of one: unorm and snorm, what is no number 0; of 1 BIT, the fourth is one or the other
        kFloat,        // of 16 or 32 bits: anything, the nearest there is (where what a stage writes is cut off)
        kSmallFloat,   // of 11, 11 and 10 bits: nothing below 0, and what is finite stays so
        kUint,         // whole numbers of BITS, the rest cut off, and what is past either end that end
        kSint,
    };
    uint32_t holds = kPart, bits = 0;
};
Channels channelsOf(PixelFormat format);

#define ARCTURUS_ENGINE_CLEARS(WHO) \
    void colour##WHO(const Channels& of, const double from[4], double to[4]);
ARCTURUS_ENGINE_CLEARS(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_CLEARS(Rust)
#endif
ARCTURUS_ENGINE_CLEARS()
#undef ARCTURUS_ENGINE_CLEARS

// a depth's: 0 to 1, and 0 for what is no number
inline float depth(double d) { return d > 0.0 ? d < 1.0 ? float(d) : 1.0f : 0.0f; }

}  // namespace arcturus::engine::clears
