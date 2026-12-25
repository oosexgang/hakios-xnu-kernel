// A render pass's attachments held against what Metal lets them be, for every way a pass is carried out, as draw_state.hpp has
// it for a draw's state. The C++ is in pass_state.cpp, the Rust in rust/src/pass_state.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "core/render.hpp"

namespace arcturus::engine::pass_state {

constexpr uint32_t kDepthAt = kMaxColorOutputs;   // (the colours are 0 to 7)

struct Attachment {
    enum Is : uint32_t {
        kDepth = 1,        // of a depth format
        kStencil = 2,      // which has a stencil beside it
        kPastRegisters = 4,   // its rows or its bytes are more than Adreno's registers count
    };
    uint32_t at, type, usage, width, height, slices, levels, samples;   // (the size is its level's)
    uint32_t level, slice, load, store, is;
};

// The attachments there are, the colours in order and then the depth
struct State {
    enum Is : uint32_t {
        kStencil = 1,      // the pass has a stencil attachment
        kApart = 2,        // which is not the depth attachment's texture
    };
    const Attachment* attachments;
    size_t count;
    uint32_t is, stencilLoad, stencilStore;
    uint32_t width, height, pad = 0;   // of the pass's own render target, 0: as the attachments are
};

// What is drawn into: the smallest of the attachments and of what the pass says itself, as Metal's render target is where they differ -- QuartzCore's variable blur draws
// into a 576 x 80 target beside a 1152 x 160 one it does not write, and an M1 draws a 32 x 32 corner of a colour with a depth of 32 x 32
struct Window {
    uint32_t width = 0, height = 0, samples = 0;
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kNothing,          // no attachment
        // of the attachment AT:
        kFormat,           // a depth format as a colour, or none as the depth
        kUsage,
        kType,
        kLevel,
        kSlice,
        kRegisters,
        kLoad,
        kStore,
        kSamples,          // another count than the first one's
        // of the stencil:
        kApart,
        kStencilLevel,
        kStencilLoad,
        kStencilStore,
    };
    uint32_t what = kNone, at = 0;
};

// Whether PASS may be; ADRENO: by the GPU whose registers count its rows. WINDOW is written only where it may
bool check(const RenderPass& pass, bool adreno, Window* window, std::string* why);
// The two halves of it: ROOM is what the state's attachments are written to
State stateOf(const RenderPass& pass, bool adreno, Attachment room[kDepthAt + 1]);
std::string words(const Refusal& r, const RenderPass& pass);

#define ARCTURUS_ENGINE_PASS_STATE(WHO) Refusal check##WHO(const State& s, Window* window);
ARCTURUS_ENGINE_PASS_STATE(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_PASS_STATE(Rust)
#endif
#undef ARCTURUS_ENGINE_PASS_STATE

}  // namespace arcturus::engine::pass_state
