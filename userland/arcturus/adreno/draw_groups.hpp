// A tiled pass's draws with their state in draw-state groups: what the tiles read for a draw is a CP_SET_DRAW_STATE naming
// the groups that changed, then the draw. The command processor runs a group's words only when a draw it does not skip
// comes (the firmware skips the draw states of a draw it skips: tu_cmd_buffer.cc's note on draws of no instances), so a
// tile the draw misses (the binning pass's visibility, USE_VISIBILITY) costs it some ten words, not the draw's
// hundred-odd. Read again in every tile, the draws' own words were 29% of Maps' 4x pass of 112 tiles: 3.6 ms of 12.5 when
// they were read twice (mapsab3, 26.11).
//
// From numbers and memory alone, in C++ (draw_groups.cpp) and, with RUST=1, in Rust (rust/src/draw_groups.rs), on the same
// memory.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "adreno/pm4.hpp"
#include "adreno/registers.hpp"

namespace arcturus::engine::draw_groups {

// The group of a register: the program (registers::programRegister: the invalidate, the stages' configuration, their code's
// preloads) first -- set only when the program changes, and then the resources' with it --, the rest of the stages' (SP_*,
// TPL1_*, HLSQ_*, with the constants', textures' and samplers' loads), the rasterizer's (GRAS_*), the colour and depth
// blocks' (RB_*), the varyings' (VPC_*), the primitives' and the vertex fetch's (PC_*, VFD_*), the rest. The command
// processor runs the groups set for a draw in the order of their numbers. A group is set again only when what it holds
// changes: most draws of a pass change the resources' (their tables) and the vertex fetch's, and little else.
constexpr uint32_t kGroups = 7;
// A group's words are read from here on: what CommandBuffer::groupPiece gives
constexpr uint32_t kAlignWords = 64;

// What the groups of a pass hold
struct Groups {
    registers::Held held;             // the registers of all of them (its program part is not used)
    uint64_t staticSet;               // the static group that is group 0 now, 0 for none
    uint32_t registers;               // how many registers are held
    uint32_t set;                     // a bit for each group set to what its slot holds (Slots)
    uint32_t second;                  // a bit for each group whose words are in the second of its two slots
    uint32_t words[kGroups];          // how many they are
    uint16_t order[registers::Held::kPages];   // the numbers of HELD's pages, in order

    Groups() { clear(); }
    void clear();
};

// How a draw's words are to go into groups
struct How {
    // The draw's static state (render::encodeInPass's STATICS): group 0 whole, the program's and the pass's alone, made
    // into a group once a pass for each kind of draw and set again by its address whenever a draw of another kind came
    // between -- CoreAnimation's draws take turns among a few programs, and building their program group, and the colour,
    // raster and varying groups their programs changed, for every draw was most of a draw call's time (metal_fps=sample,
    // 28.11: 4.4 groups and 270 words a draw rebuilt for some 64 registers that changed). The other groups never hold a
    // register of it: encodeDraw writes those into STATICS alone. 0: none
    uint64_t staticGpu = 0;
    uint32_t staticWords = 0;
    // (the bisects': the program in the resources' group; every group DIRTY; a static group set before every draw; every
    // other group set again after one)
    enum : uint32_t { kOneProgram = 1, kAllDirty = 2, kStaticsEveryDraw = 4, kStaticsAllAfter = 8 };
    uint32_t is = 0;
};

// What came of it, and what it cost
struct Done {
    uint32_t used = 0;        // the words of PLACE taken
    enum : uint32_t { kForgot = 1, kFull = 2, kStaticSet = 4 };
    uint32_t is = 0;          // everything is set again before the next draw; there was no room; the static group was set
    uint32_t packets = 0, kept = 0;   // the draw's register packets, and those that changed something
    uint32_t same = 0;        // the groups built that came out as they were
    uint32_t built[kGroups] = {}, words[kGroups] = {}, own[kGroups] = {};   // those set: how often, their words, the draw's own among them
};

// The most words a group can come to with a draw of COUNT words after REGISTERS held
constexpr size_t mostOfGroup(size_t registers, size_t count) { return 2 * (registers + count); }
// ...and all of a draw's groups together, each where a group may start
constexpr size_t mostOfDraw(size_t registers, size_t count) { return 2 * (registers + count) + kGroups * kAlignWords; }
// ...and the words of the tiles' stream
constexpr size_t mostOfStream(size_t count) { return 1 + 8 * count; }

// Where the groups' words are put together: for each group the draw's own words, and two places for what it was set to
// last and what it comes to now, SLOT words each
constexpr uint32_t kSlotsOfGroup = 3;

// FROM's packets, a draw, onto TO: its registers and loads in the groups, whose words go to PLACE, ROOM words of the GPU's
// from GPU on; every other packet as it is, the draw behind the groups that changed. A register packet that changes nothing
// is left out (never one of the program's: HLSQ_INVALIDATE_CMD, written again, is a command). Packets the registers are not
// safe across (anything but a draw's own: waits, events, markers, loads, draws) have every group set again.
struct Place {
    uint32_t* words;
    size_t room;
    uint64_t gpu;
};
Done appendCpp(pm4::Stream& to, const pm4::Stream& from, Groups& groups, uint32_t* slots, size_t slot, const Place& place, const How& how);
// ...and the packets of D that are its own (Rust compares them as it writes them, with no stream between)
Done appendCpp(pm4::Stream& to, const draw_packets::Draw& d, Groups& groups, uint32_t* slots, size_t slot, const Place& place, const How& how);
#ifdef ARCTURUS_ENGINE_RUST
Done appendRust(pm4::Stream& to, const draw_packets::Draw& d, Groups& groups, uint32_t* slots, size_t slot, const Place& place, const How& how);
Done appendRust(pm4::Stream& to, const pm4::Stream& from, Groups& groups, uint32_t* slots, size_t slot, const Place& place, const How& how);
#endif

// A pass's groups with the memory of their slots, made when they are first needed and moved about by their address
class State {
public:
    Groups& operator*() {
        if (groups_ == nullptr) groups_ = std::make_unique<Groups>();
        return *groups_;
    }
    // room for a draw of COUNT words: what the groups were set to stays
    void reserve(size_t count);
    Done append(pm4::Stream& to, const draw_packets::Draw& from, const Place& place, const How& how) {
#ifdef ARCTURUS_ENGINE_RUST
        return appendRust(to, from, **this, slots_.data(), slot_, place, how);
#else
        return appendCpp(to, from, **this, slots_.data(), slot_, place, how);
#endif
    }
    void clear() {
        if (groups_ != nullptr) groups_->clear();
    }

private:
    std::unique_ptr<Groups> groups_;
    std::vector<uint32_t> slots_;
    size_t slot_ = 0;
};

}  // namespace arcturus::engine::draw_groups
