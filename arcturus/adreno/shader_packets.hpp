// What the packets of a draw and of a dispatch have in common: a stage's program and constants as numbers, and their loads.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

#include "adreno/a6xx.hpp"
#include "adreno/pm4.hpp"

namespace arcturus::engine::shader_packets {

// COUNT of them at AT
template <typename T>
struct Span {
    const T* at = nullptr;
    size_t count = 0;
};

// UNITS vec4 of constants for vec4 TO on: WORDS where there are any, else what is in memory at FROM -- copied to COPY_AT of
// the caller's table first where that is not 0, FROM not being a multiple of 16
struct Range {
    uint64_t from = 0;
    Span<uint32_t> words;
    uint32_t to = 0, units = 0, copyAt = 0, pad = 0;
};

// What of a stage both kinds have. FULL and HALF are how many registers it takes, SAMPLERS ir3's num_samp, BUFFERS those it
// stores into; TEXTURES and TEXTURE_SAMPLERS how many descriptors of each the table has.
struct Shader {
    enum Is : uint32_t { kMerged = 1, kEarlyPreamble = 2, kDoubled = 4, kWholeQuads = 8, kLods = 16 };
    uint64_t code = 0, privateAt = 0;
    Span<uint32_t> immediates;
    Span<Range> ranges;
    Span<uint32_t> ubos;
    uint32_t privatePerFiber = 0, privatePerSp = 0, privatePerWave = 0;
    uint32_t instructions = 0, constants = 0, samplers = 0, buffers = 0;
    uint32_t full = 0, half = 0, branches = 0, is = 0;
    uint32_t immediatesAt = 0, textures = 0, textureSamplers = 0;
};

// A stage's loads and registers. CP_LOAD_STATE6_GEOM for the vertex stage's loads, _FRAG for the fragment stage's
// (tu6_stage2opcode, tu_shader.cc:1349; fd6_stage2opcode, fd6_emit.h:331-334)
struct Stage {
    uint32_t load;
    a6xx::a6xx_state_block block;
    uint32_t control, instructions, code, stack;   // registers
};

inline void loadFrom(pm4::Stream& st, uint32_t opcode, a6xx::a6xx_state_type type, a6xx::a6xx_state_block block, uint32_t to, uint32_t units, uint64_t from) {
    uint32_t w[3] = {a6xx::loadState6_0(to, type, a6xx::SS6_INDIRECT, block, units), a6xx::CP_LOAD_STATE6_1_EXT_SRC_ADDR(uint32_t(from)),
                     a6xx::CP_LOAD_STATE6_2_EXT_SRC_ADDR_HI(uint32_t(from >> 32))};
    st.packet(opcode, w, 3);
}

// UNITS from words in the packet: COUNT at DATA and zeros up to a multiple of ROUND, the two address words zero as Mesa
// writes them
inline void loadDirect(pm4::Stream& st, const Stage& s, a6xx::a6xx_state_type type, uint32_t to, uint32_t units, const uint32_t* data, size_t count, size_t round = 1) {
    static constexpr uint32_t kZeros[4] = {};
    const size_t zeros = (round - count % round) % round;
    const uint32_t w[4] = {pm4::type7(s.load, uint32_t(3 + count + zeros)), a6xx::loadState6_0(to, type, a6xx::SS6_DIRECT, s.block, units), 0, 0};
    st.appendWords(w, 4);
    st.appendWords(data, count);
    st.appendWords(kZeros, zeros);
}

// the constants its buffers hold
inline void constants(pm4::Stream& stream, const Stage& s, const Shader& shader, uint64_t table) {
    for (size_t i = 0; i < shader.ranges.count; i++) {
        const Range& r = shader.ranges.at[i];
        if (r.copyAt != 0) {
            // (the copy landed before the load reads it: CP_WAIT_MEM_WRITES, then the micro engine caught up, as
            // turnip waits after its own CP_MEM_TO_MEM)
            stream.memcpy(table + r.copyAt, r.from, r.units * 4);
            stream.packet(pm4::kWaitMemWrites, nullptr, 0);
            stream.waitForMe();
        }
        if (r.words.count != 0) {
            loadDirect(stream, s, a6xx::ST6_CONSTANTS, r.to, r.units, r.words.at, r.words.count);
        } else {
            loadFrom(stream, s.load, a6xx::ST6_CONSTANTS, s.block, r.to, r.units, r.copyAt != 0 ? table + r.copyAt : r.from);
        }
    }
    // the UBO descriptors from the packet, before the constants in Gallium's order (fd6_emit_user_consts :332-337;
    // the two loads do not overlap, so the order is the witness's and nothing more)
    if (shader.ubos.count != 0) loadDirect(stream, s, a6xx::ST6_UBO, 0, uint32_t(shader.ubos.count / 2), shader.ubos.at, shader.ubos.count);
}

}  // namespace arcturus::engine::shader_packets
