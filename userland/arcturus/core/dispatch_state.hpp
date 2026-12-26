// A dispatch's grid and threadgroup held against what Metal lets them be, for every way a dispatch is carried out, as
// draw_state.hpp has it for a draw. The C++ is in dispatch_state.cpp, the Rust in rust/src/dispatch_state.rs.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "core/compute.hpp"

namespace arcturus::engine::dispatch_state {

struct State {
    enum Is : uint32_t {
        kIndirect = 1,         // (the grid is read when the GPU gets to it: GROUPS are not looked at)
        kFixed = 2,            // (the kernel was compiled for a threadgroup of FIXED)
    };
    uint32_t groups[3], local[3], fixed[3];
    uint32_t shared;           // bytes of threadgroup memory, the kernel's own or the encoder's
    uint32_t is;
};

struct Refusal {
    enum What : uint32_t {
        kNone,
        kNoGroups,         // along axis N0
        kSide,             // a threadgroup of N0 along axis N1
        kGrid,             // N0 threads along axis N1: more than 32 bits count
        kThreads,          // a threadgroup of N0
        kFixedSize,        // it is N0 to N2, and N3 to N5 were asked for
        kShared,           // N0 bytes
    };
    uint32_t what = kNone, pad = 0;
    uint64_t n[6] = {};
};

// GROUPS null: an indirect dispatch
State stateOf(const Kernel& k, const uint32_t* groups, const uint32_t local[3], const Bindings& b);
// The sentence of it, for the kernel named KERNEL
std::string words(const Refusal& r, const char* kernel);

Refusal checkCpp(const State& s);
#ifdef ARCTURUS_ENGINE_RUST
Refusal checkRust(const State& s);
#endif
Refusal check(const State& s);

}  // namespace arcturus::engine::dispatch_state
