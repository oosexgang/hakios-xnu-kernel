// A draw's own state held against what Metal lets it be, for every way a draw is carried out: the same draw is refused by each of
// them, in the same words. Numbers in, and a window or a refusal's numbers out: the C++ is in draw_state.cpp, the Rust in
// rust/src/draw_state.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "core/render.hpp"

namespace arcturus::engine::draw_state {

// A draw into WIDTH x HEIGHT pixels. A length is of the whole buffer the offset beside it is in
struct State {
    enum Is : uint32_t {
        kIndexed = 1,
        kIndirect = 2,
        kCounter = 4,          // (the pass has a buffer for visibility results)
        kStencil = 8,          // (its test is on)
        kHasStencil = 16,      // (the pass has a stencil attachment)
    };
    Viewport viewport;
    Scissor scissor;           // width 0: all of it
    float bias[3];             // constant, slope, clamp
    uint32_t primitive;        // MTLPrimitiveType
    uint64_t indicesAt, indicesLength, argumentsAt, argumentsLength, countedAt, countedLength;
    uint32_t width, height, count, instances, indexType, counting, compare, cull, winding, is;
    uint32_t faces[2][4];      // front and back: the compare, and what is done when it fails, the depth's does, and both pass
};

// What it draws into and from
struct Window {
    Scissor scissor, drawn;             // the scissor, and as much of it as the viewport covers: of no size where that is nothing
    uint32_t indexSize, maxIndices;     // 0 without indices
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kCompare,          // a depth compare of N0
        kNoStencil,        // a stencil test and nothing to test
        kFace,             // a face of N0 to N3
        kPrimitive,        // N0
        kArguments,        // indirect arguments at N0 of N1 bytes, N2 words
        kNoVertices,
        kNoInstances,
        kCounting,         // mode N0
        kNoCounter,
        kCounter,          // a result at N0 of N1 bytes
        kIndexType,        // N0
        kIndexOffset,      // N0, where an index has N1 bytes
        kFewIndices,       // N0 asked for of N1
        kCull,             // N0, the winding N1
        kBias,
        kNotFinite,        // the viewport
        kSides,            // the viewport's, doubles in N0 and N1
        kOutside,          // the viewport of doubles N0 to N3, of N4 x N5
        kNoHeight,         // a scissor N0 wide
        kPastTarget,       // the scissor N0 to N3, of N4 x N5
        // a colour's blend
        kWriteMask,        // N0
        kWholeNumbers,     // into a format of them
        kFactor,           // N1 for N0, in the order of ColorBlend
        kOperation,        // N0
        kNoSecond,         // factor N1 for N0, and the stage gives no second colour
        kOther,            // the stage gives floats, N0, or whole numbers, and the format holds the other
    };
    uint32_t what = kNone, pad = 0;
    uint64_t n[6] = {};
};

State stateOf(const Draw& d, uint32_t width, uint32_t height, bool hasStencil);
// The sentence of it: of a blend into FORMAT, by the stage named STAGE
std::string words(const Refusal& r, const char* format = "", const char* stage = "");

// Whether the stage gives whole numbers for colour I
bool givesWhole(const Stage& s, uint32_t i);

// WINDOW is written only where nothing is refused. FLOATS: the target holds them; GIVEN: the stage gives them; SECOND: and a second colour
#define ARCTURUS_ENGINE_DRAW_STATE(WHO)                     \
    Refusal check##WHO(const State& s, Window* window);     \
    Refusal blend##WHO(const ColorBlend& b, bool floats, bool given, bool second);
ARCTURUS_ENGINE_DRAW_STATE(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_DRAW_STATE(Rust)
#endif
ARCTURUS_ENGINE_DRAW_STATE()
#undef ARCTURUS_ENGINE_DRAW_STATE

}  // namespace arcturus::engine::draw_state
