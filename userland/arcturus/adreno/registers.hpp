// What each register written in a pass holds, so that a draw writes only what changed. A draw's words are all of its state,
// some 500 registers, and CoreAnimation's draws in one pass differ in a handful, while the command processor's time for a
// draw (12.4 us measured, probe "pass cost") goes on reading them. In C++ (registers.cpp) and, with RUST=1, in Rust
// (rust/src/registers.rs), on the same memory.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "adreno/a6xx.hpp"
#include "adreno/pm4.hpp"

namespace arcturus::engine::draw_packets {
struct Draw;   // (draw_packets.hpp)
}

namespace arcturus::engine::registers {

// What of a draw's words is its program, as Gallium's program state object and turnip's PROGRAM_CONFIG and shader draw
// states have it: HLSQ_INVALIDATE_CMD, the stages' SP_xS_CONFIG / HLSQ_xS_CNTL, each stage's CTRL_REG0, INSTRLEN, the
// OBJ_START block and HW_STACK_OFFSET, and the preloads of its code (ST6_SHADER into SB6_VS_SHADER / SB6_FS_SHADER).
// Both witnesses invalidate and preload only when the program changes, and load the constants, textures and samplers of
// every draw without an invalidate; this driver did both for every draw -- in a pass in tiles, in every tile again:
// Maps' 106 draws in 112 tiles preloaded their code some 12 000 times a frame.
inline bool programRegister(uint32_t reg) {
    using namespace a6xx;
    if (reg < REG_A6XX_SP_VS_CTRL_REG0 || reg > REG_A6XX_HLSQ_FS_CNTL) return false;   // (the first and the last of them)
    switch (reg) {
    case REG_A6XX_HLSQ_INVALIDATE_CMD:
    case REG_A6XX_SP_VS_CONFIG: case REG_A6XX_HLSQ_VS_CNTL: case REG_A6XX_SP_HS_CONFIG: case REG_A6XX_HLSQ_HS_CNTL:
    case REG_A6XX_SP_DS_CONFIG: case REG_A6XX_HLSQ_DS_CNTL: case REG_A6XX_SP_GS_CONFIG: case REG_A6XX_HLSQ_GS_CNTL:
    case REG_A6XX_SP_FS_CONFIG: case REG_A6XX_HLSQ_FS_CNTL:
    case REG_A6XX_SP_VS_CTRL_REG0: case REG_A6XX_SP_VS_INSTRLEN: case REG_A6XX_SP_VS_PVT_MEM_HW_STACK_OFFSET:
    case REG_A6XX_SP_FS_CTRL_REG0: case REG_A6XX_SP_FS_INSTRLEN: case REG_A6XX_SP_FS_PVT_MEM_HW_STACK_OFFSET:
        return true;
    default:
        return (reg >= REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET && reg < REG_A6XX_SP_VS_OBJ_FIRST_EXEC_OFFSET + 7) ||
               (reg >= REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET && reg < REG_A6XX_SP_FS_OBJ_FIRST_EXEC_OFFSET + 7);
    }
}
// ...and a load of a stage's code (W: the packet's first word)
inline bool programLoad(uint32_t opcode, uint32_t w) {
    using namespace a6xx;
    if (opcode != CP_LOAD_STATE6 && opcode != CP_LOAD_STATE6_GEOM && opcode != CP_LOAD_STATE6_FRAG) return false;
    const uint32_t type = (w & CP_LOAD_STATE6_0_STATE_TYPE__MASK) >> CP_LOAD_STATE6_0_STATE_TYPE__SHIFT;
    const uint32_t block = (w & CP_LOAD_STATE6_0_STATE_BLOCK__MASK) >> CP_LOAD_STATE6_0_STATE_BLOCK__SHIFT;
    return type == ST6_SHADER && (block == SB6_VS_SHADER || block == SB6_FS_SHADER);
}

// The registers a page of 64 at a time, the pages in the order they were first written: a draw's 500 lie in some 50 of
// them, one after another within each. What there is no page for (more than are ever written) is held by nobody, and so is
// written again each time.
struct Held {
    static constexpr uint32_t kPages = 96, kRegisters = 0x10000, kProgramWords = 256;
    uint8_t page[kRegisters / 64];   // 0: none yet, else its place plus one
    uint32_t pages;
    // The last draw's program part: each register as reg, value, each load as its words. A draw of the same program leaves
    // out its invalidate and its preloads. 0 words: none, or more than there is room for
    uint32_t programWords;
    uint64_t written[kPages];   // a bit for each register of the page that holds its VALUE
    uint32_t value[kPages][64];
    uint32_t program[kProgramWords];

    Held() { clear(); }   // (the rest means nothing until written)
    void clear();
    // whether REG held VALUE; it holds VALUE from now on
    bool hold(uint32_t reg, uint32_t value);
    // whether it does
    bool holds(uint32_t reg, uint32_t v) const {
        const uint32_t p = reg < kRegisters ? page[reg / 64] : 0;
        return p != 0 && (written[p - 1] >> (reg % 64) & 1) != 0 && value[p - 1][reg % 64] == v;
    }
};

// FROM's packets at TO's end, leaving out every register write that puts the value the register already holds (H, as
// written so far). Written whatever it holds: a register that is a command (HLSQ_INVALIDATE_CMD). Forgotten: everything,
// at a packet that may change registers behind the stream's back -- anything but the waits, loads, draws, events and
// markers a draw is made of -- and then true.
bool appendChangedCpp(pm4::Stream& to, const pm4::Stream& from, Held& h);
// ...and the packets of D that are its own (Rust compares them as it writes them, with no stream between)
bool appendChangedCpp(pm4::Stream& to, const draw_packets::Draw& d, Held& h);
#ifdef ARCTURUS_ENGINE_RUST
bool appendChangedRust(pm4::Stream& to, const pm4::Stream& from, Held& h);
bool appendChangedRust(pm4::Stream& to, const draw_packets::Draw& d, Held& h);
#endif
template <typename From>
bool appendChanged(pm4::Stream& to, const From& from, Held& h) {
#ifdef ARCTURUS_ENGINE_RUST
    return appendChangedRust(to, from, h);
#else
    return appendChangedCpp(to, from, h);
#endif
}

// A Held made when it is first needed, and moved about by its address: a pass's record is given on to the next
class Shadow {
public:
    Held& operator*() {
        if (held_ == nullptr) held_ = std::make_unique<Held>();
        return *held_;
    }
    void clear() {
        if (held_ != nullptr) held_->clear();
    }

private:
    std::unique_ptr<Held> held_;
};

}  // namespace arcturus::engine::registers
