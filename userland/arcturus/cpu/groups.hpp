// A dispatch, a run of its threadgroups at a time: which thread each lane is, the kernel over them, and the turns its batches
// take at a barrier.
//
// SPDX-License-Identifier: MIT
//
// There is one of it here in C++ (groups.cpp) and one in Rust (rust/src/groups.rs), which are to leave the same bytes.
#pragma once

#include "cpu/cpu.hpp"

namespace arcturus::engine::cpu::groups {

struct Dispatch {
    const uint32_t* words;         // the kernel's program
    const Environment* env;
    uint64_t systems;              // the numbers of the pipeline it reads (System), a bit each
    uint32_t groups[3], local[3];  // threadgroups, and the threads of one: none is 0, and what they make fits 32 bits
    uint32_t sharedBytes;          // a group's memory
    uint32_t crosses;              // lanes that look at each other: a batch is one group's alone
};
// How it is cut up. Small groups that keep nothing of their own share a batch: a kernel dispatched a thread a group still runs 32
// at a time.
struct Plan {
    uint64_t work;                 // batches where they are PACKED, else groups
    uint32_t share;                // as many of those as are worth a worker's while
    uint32_t together;             // the batches of a group that wait for each other: 32 at most
    uint32_t perGroup;
    bool packed;
};
Plan planOf(const Dispatch& d);

// a worker's memory: slots, numbers of the pipeline and scratch for as many batches as are TOGETHER. It may keep it from one
// run of a dispatch to the next, and then FRESH is false
struct Room {
    uint32_t* slots;
    uint32_t (*systems)[kSystemCount][kLanes];
    uint8_t *scratch, *shared;
    Batch* batches;
    bool fresh;
};

// The groups (batches) FIRST up to LAST of PLAN's work.
#define ARCTURUS_ENGINE_GROUPS(WHO) void run##WHO(const Dispatch& d, const Plan& plan, uint64_t first, uint64_t last, const Room& room);
ARCTURUS_ENGINE_GROUPS(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_GROUPS(Rust)
#endif
ARCTURUS_ENGINE_GROUPS()
#undef ARCTURUS_ENGINE_GROUPS

}  // namespace arcturus::engine::cpu::groups
