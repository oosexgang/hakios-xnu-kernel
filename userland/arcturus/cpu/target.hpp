// What a pass draws into, a batch of pixels at a time: colours laid on what is there, the depth and stencil tests against it,
// what a stage reads back. Everything here that touches an attachment's memory does it for the quads of pixels.hpp.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (target.cpp) and one in Rust (rust/src/target.rs), which are to leave the same bytes.
#pragma once

#include "cpu/blend.hpp"
#include "cpu/cover.hpp"
#include "cpu/cpu.hpp"
#include "cpu/depth.hpp"
#include "cpu/pixels.hpp"

namespace arcturus::engine::cpu::target {

using blend::How, pixels::Quads;

struct Target {
    uint8_t* data = nullptr;       // the level and slice drawn into; nullptr: none
    uint64_t pitch = 0;
    PixelFormat format = PixelFormat::kRGBA8Unorm;
    uint32_t bpp = 0, width = 0, height = 0;   // of a sample; in pixels
    uint32_t bytes = 0;            // bytesOf(format)
    ColorRange range = ColorRange::kFloat;
};

// What one colour does to a pixel of a target, whatever pixel it is: one value (no blend, or one that covers), or for the
// 8-bit formats what each byte becomes. Both are asked of lay()'s own arithmetic, so there is no second one to agree with it.
struct Wash {
    bool made = false, fills = false;
    uint32_t key[4] = {};          // the colour it was made of
    uint8_t value[16] = {};
    uint8_t to[4][256];
};
bool washes(const Target& t, const How& h);

// lay: COLOR, and the stage's SECOND or nullptr, by H into sample S of the lanes of MASK.
// held: what is there, as the format's channels.
// test: DEPTH's and STENCIL's, as T asks, of the depths Z: the lanes that pass. WRITES: those leave their depth.
// mix: the wash that the first lane of COLOR is. wash: it over the pixels of R.
// Every lane of a mask is a pixel the target has.
#define ARCTURUS_ENGINE_TARGET(WHO)                                                                                                                                           \
    void lay##WHO(const Target& t, const How& h, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, const uint32_t color[4][kLanes], const uint32_t (*second)[kLanes]); \
    void held##WHO(const Target& t, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask, uint32_t out[4][kLanes]);                                                    \
    uint32_t test##WHO(const Target& depth, const Target& stencil, const depth::Tests& t, bool writes, const Quads& q, uint32_t samples, uint32_t s, uint32_t mask,            \
                       const float z[kLanes]);                                                                                                                                \
    void mix##WHO(const Target& t, const How& h, const uint32_t color[4][kLanes], Wash* w);                                                                                   \
    void wash##WHO(const Target& t, const Wash& w, const cover::Rect& r);
ARCTURUS_ENGINE_TARGET(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_TARGET(Rust)
#endif
ARCTURUS_ENGINE_TARGET()
#undef ARCTURUS_ENGINE_TARGET

}  // namespace arcturus::engine::cpu::target
