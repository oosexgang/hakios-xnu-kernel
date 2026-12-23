// The packets every encoder writes the same way -- register writes, events, waits -- and the reading back of a stream
// this driver wrote. Inline: a draw writes some two hundred of them.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <initializer_list>

#include "arcturus-engine/a6xx.hpp"
#include "arcturus-engine/pm4.hpp"

namespace arcturus::engine::packets {

inline void reg(pm4::Stream& st, uint32_t r, uint32_t v) { st.registers(r, &v, 1); }

inline void reg64(pm4::Stream& st, uint32_t r, uint64_t a) {
    uint32_t v[2] = {uint32_t(a), uint32_t(a >> 32)};
    st.registers(r, v, 2);
}

// consecutive registers from R on, one type-4 (turnip's pkt4 of several)
inline void regs(pm4::Stream& st, uint32_t r, std::initializer_list<uint32_t> values) {
    uint32_t v[16];
    uint32_t count = 0;
    for (uint32_t x : values) v[count++] = x;
    st.registers(r, v, count);
}

// a type-7 packet of one word
inline void command1(pm4::Stream& st, uint32_t opcode, uint32_t word) { st.packet(opcode, &word, 1); }

inline void event(pm4::Stream& st, a6xx::vgt_event_type e) {
    uint32_t w = a6xx::eventWrite0(e, false);
    st.packet(a6xx::CP_EVENT_WRITE, &w, 1);
}

// the 4-word event: VALUE written to ADDRESS when it has completed, which is how the GPU says the caches are flushed.
// turnip's form (tu_emit_raw_event_write, tu_cmd_buffer.cc:48-70) has no TIMESTAMP bit; with it the GPU writes a
// timestamp instead and the wait below never ends (28 October, every compute dispatch). The bit is here for the fake
// GPU's test of that alone.
inline void eventTimestamp(pm4::Stream& st, a6xx::vgt_event_type e, uint64_t address, uint32_t value, bool timestampBit) {
    uint32_t w[4] = {a6xx::eventWrite0(e, timestampBit), uint32_t(address), uint32_t(address >> 32), value};
    st.packet(a6xx::CP_EVENT_WRITE, w, 4);
}

// the command processor waits until the word at ADDRESS equals VALUE
inline void waitForWord(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {a6xx::waitRegMem0(a6xx::WRITE_EQ, a6xx::POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, a6xx::kDelayLoopCycles};
    st.packet(a6xx::CP_WAIT_REG_MEM, w, 6);
}

// ... until it is something else
inline void waitForWordNot(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[6] = {a6xx::waitRegMem0(a6xx::WRITE_NE, a6xx::POLL_MEMORY), uint32_t(address), uint32_t(address >> 32), value, ~0u, a6xx::kDelayLoopCycles};
    st.packet(a6xx::CP_WAIT_REG_MEM, w, 6);
}

// ... or until it is at least VALUE
inline void waitForWordAtLeast(pm4::Stream& st, uint64_t address, uint32_t value) {
    uint32_t w[4] = {0, uint32_t(address), uint32_t(address >> 32), value};
    st.packet(a6xx::CP_WAIT_MEM_GTE, w, 4);
}

// A header of a stream this driver wrote itself (pm4::Stream), read back: its parity is right by construction, so not
// checked -- pm4::decode's checks, out of line, were a tenth of encoding a draw, read for every packet of every draw
// two or three times over (appendGrouped, appendDeduped, appendStream)
inline pm4::Header ownHeader(uint32_t word) {
    pm4::Header h;
    if ((word >> 28) == 4) {
        h.kind = pm4::Header::kRegisters;
        h.count = word & 0x7f;
        h.reg = (word >> 8) & 0x3ffff;
    } else {
        h.kind = pm4::Header::kCommand;
        h.count = word & 0x3fff;
        h.opcode = (word >> 16) & 0x7f;
    }
    return h;
}

}  // namespace arcturus::engine::packets
