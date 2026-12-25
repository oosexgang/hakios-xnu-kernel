// A texture held against what a stage asks of the slot it is bound at, for every way a draw or a dispatch is carried out, as
// draw_state.hpp has it for a draw's state. The C++ is in texture_state.cpp, the Rust in rust/src/texture_state.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "core/texture.hpp"

namespace arcturus::engine::texture_state {

// What is bound there
struct Bound {
    enum Is : uint32_t {
        kThere = 1,
        kCompressed = 2,       // (its rows are the GPU's alone)
        // of who carries it out:
        kFlatImages = 4,       // only 1D, 2D and 3D textures and the arrays of the first two are stored into, a level by itself of a 2D one
        kFarAway = 8,          // it reads textures with this processor, and this one is not mapped here
    };
    uint32_t type, element, usage, is;   // TextureType, KernelElement, kTextureUsage*
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kNothing,          // at N0
        kShape,            // at N0, of type N1, and it is asked for as dimension N2, an array N3, an image N4
        kElement,          // at N0, of element N1, asked for as N2, an image N3
        kRows,             // at N0, compressed
        kReadOnly,         // at N0
        kUnmapped,         // at N0
        kSamples,          // a target, colour N0 of N1 samples, read as one of several (N2) or of one
    };
    uint32_t what = kNone, pad = 0;
    uint64_t n[6] = {};
};

// The index a slot's texture is bound at: its own, but for an image that is one level of another's
inline uint32_t placeOf(const KernelTexture& t, uint32_t slot) { return t.kind == kTexImage && t.levelOf != 0 ? t.levelOf - 1u : slot; }
// OF who carries it out: Bound::Is
Bound boundOf(const Texture* t, uint32_t of);
// The sentence of it, for the stage named NAME; T as it was given to boundOf
std::string words(const Refusal& r, const char* name, const Texture* t);

#define ARCTURUS_ENGINE_TEXTURE_STATE(WHO)                                                 \
    /* ASKED for at index AT */                                                            \
    Refusal check##WHO(const KernelTexture& asked, uint32_t at, const Bound& bound);       \
    /* the target a stage reads what it draws over from, of SAMPLES; 0: the pass has none, and it reads zeros */ \
    Refusal checkTarget##WHO(const KernelTexture& asked, uint32_t samples);
ARCTURUS_ENGINE_TEXTURE_STATE(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_TEXTURE_STATE(Rust)
#endif
ARCTURUS_ENGINE_TEXTURE_STATE()
#undef ARCTURUS_ENGINE_TEXTURE_STATE

}  // namespace arcturus::engine::texture_state
