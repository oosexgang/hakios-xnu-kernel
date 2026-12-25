// A compiled stage held against what Adreno's packets can carry, a draw's two and a dispatch's one by the same rules. The C++ is
// in stage_state.cpp, the Rust in rust/src/stage_state.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "core/compute.hpp"
#include "core/render.hpp"

namespace arcturus::engine::stage_state {

struct State {
    enum As : uint32_t { kVertex, kFragment, kKernel };
    enum Has : uint32_t {
        kClips = 1,            // clip or cull distances are written
        kPicks = 2,            // a layer or a viewport is
        kStencilRef = 4, kSampleMask = 8,
        kReadsMask = 16,
        kBarycentrics = 32,    // those of a sample or of a centroid
        kPrimitiveId = 64,
    };
    uint32_t as;
    uint32_t words, units;             // of its program, and how many units of 32 words are said to run
    uint32_t constants;                // vec4
    uint32_t samplers;                 // as ir3 counts them: textures and images together
    uint32_t stored, buffers;          // the slots of what it stores into, and how many of them are buffers
    uint32_t ubos;
    uint32_t slots;                    // of textures it samples
    uint32_t samplerMask, sampled, images;   // bit N: sampler N, texture N as each
    uint32_t immediatesAt, immediates; // vec4
    int32_t params;                    // the vec4 its driver params start at; negative: it reads none
    uint32_t dataUbo, dataAt, dataBytes;     // its constant data: the UBO it is read through plus one, and where in the program it is
    uint32_t colours;                  // it writes
    uint32_t has;
    uint32_t prefetches;               // the samples made before a fragment stage's first instruction, out of these tables
    SamplerPrefetch prefetch[kMaxSamplerPrefetch];
};

// The private memory a stage wants, and the one that is bound
struct Private {
    uint64_t at;                       // 0: none is
    uint32_t wants, perFiber;          // bytes
    uint32_t wantsWaves, waves;        // laid out a wave at a time
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kShort,            // N0 words, N1 units
        kConstants,        // N0
        kSamplers,         // N0 of N1 at most
        kStored,           // N0 slots
        kStoredImages,     // N0 slots of N1 buffers
        kUbos,             // N0
        kImage,            // texture N0
        kSlots,            // N0 are held
        kStray,            // texture N0 of N1
        kNoParams,         // at N0
        kParams,           // at N0, and it has N1 constants
        kData,             // N0 bytes
        kImmediates,       // N0 at N1, and it has N2 constants
        kColours,          // N0
        kHas,              // the bit N0
        kNoPrivate,        // N0 bytes wanted
        kPrivate,          // N0 bytes wanted, a wave at a time N1; N2 bound, a wave at a time N3, at N4
        kPrefetches,       // N0
        kBindless, kNotASample,   // prefetch N0
        kPrefetch,         // N0 of texture N1 with sampler N2
    };
    uint32_t what = kNone, pad = 0;
    uint64_t n[6] = {};
};

State stateOf(const Kernel& k);
State stateOf(const Stage& s);
Private privateOf(const Kernel& k, const PrivateMemory& bound);
// The sentence of it, for the stage named NAME
std::string words(const Refusal& r, const char* name);

#define ARCTURUS_ENGINE_STAGE_STATE(WHO) \
    Refusal check##WHO(const State& s);  \
    Refusal checkPrivate##WHO(const Private& p);
ARCTURUS_ENGINE_STAGE_STATE(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_STAGE_STATE(Rust)
#endif
ARCTURUS_ENGINE_STAGE_STATE()
#undef ARCTURUS_ENGINE_STAGE_STATE

}  // namespace arcturus::engine::stage_state
