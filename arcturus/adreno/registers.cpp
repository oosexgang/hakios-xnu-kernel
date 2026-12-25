// SPDX-License-Identifier: MIT
#include "adreno/registers.hpp"

#include <algorithm>
#include <cstring>

#include "adreno/packets.hpp"

namespace arcturus::engine::registers {

void Held::clear() {
    std::memset(page, 0, sizeof page);
    pages = programWords = 0;
}

bool Held::hold(uint32_t reg, uint32_t v) {
    if (reg >= kRegisters) return false;
    uint8_t& p = page[reg / 64];
    if (p == 0) {
        if (pages == kPages) return false;
        written[pages] = 0;
        p = uint8_t(++pages);
    }
    uint32_t& at = value[p - 1][reg % 64];
    const uint64_t bit = 1ull << (reg % 64);
    if ((written[p - 1] & bit) != 0 && at == v) return true;   // (nothing stored: most registers come here, and each would wait for the store before it)
    written[p - 1] |= bit;
    at = v;
    return false;
}

// the program part of a draw's words, in order, a piece at a time: EACH(words, count)
template <typename Each>
static void programPart(const std::vector<uint32_t>& w, Each each) {
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = packets::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            for (uint32_t k = 0; k < h.count; k++) {
                const uint32_t pair[2] = {h.reg + k, w[i + 1 + k]};
                if (programRegister(pair[0])) each(pair, 2);
            }
        } else if (h.count != 0 && programLoad(h.opcode, w[i + 1])) {
            each(&w[i], 1 + h.count);
        }
        i += 1 + h.count;
    }
}

bool appendChangedCpp(pm4::Stream& to, const pm4::Stream& from, Held& held) {
    using namespace a6xx;
    const std::vector<uint32_t>& w = from.words();
    // (the program the draw before had, in this stream: its invalidate and preloads left out)
    size_t compared = 0;
    bool sameProgram = held.programWords != 0;
    programPart(w, [&](const uint32_t* piece, size_t n) {
        sameProgram = sameProgram && compared + n <= held.programWords && std::memcmp(held.program + compared, piece, 4 * n) == 0;
        compared += n;
    });
    sameProgram = sameProgram && compared == held.programWords;
    bool forgot = false;
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = packets::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            uint32_t runStart = 0, runLen = 0;
            for (uint32_t k = 0; k < h.count; k++) {
                const uint32_t reg = h.reg + k;
                const bool held1 = held.hold(reg, w[i + 1 + k]);
                if (reg == REG_A6XX_HLSQ_INVALIDATE_CMD ? !sameProgram : !held1) {
                    if (runLen == 0) runStart = k;
                    runLen++;
                } else if (runLen != 0) {
                    to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
                    runLen = 0;
                }
            }
            if (runLen != 0) to.registers(h.reg + runStart, &w[i + 1 + runStart], runLen);
        } else {
            switch (h.opcode) {
            case pm4::kNop: case CP_WAIT_MEM_GTE: case CP_SKIP_IB2_ENABLE_GLOBAL: case CP_WAIT_FOR_IDLE: case CP_LOAD_STATE6_GEOM:
            case CP_LOAD_STATE6_FRAG: case CP_LOAD_STATE6: case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI: case CP_WAIT_REG_MEM:
            case CP_EVENT_WRITE: case CP_SET_MODE: case CP_SET_VISIBILITY_OVERRIDE: case CP_SET_MARKER: case CP_REG_TO_MEM:
            case pm4::kMemcpy: case pm4::kWaitMemWrites: case pm4::kWaitForMe:
                break;
            default:
                held.clear();   // (CP_SET_DRAW_STATE and the like: what the registers hold is no longer known here)
                forgot = true;
                break;
            }
            if (!(sameProgram && h.count != 0 && programLoad(h.opcode, w[i + 1]))) to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
    if (!forgot && !sameProgram && compared != 0) {   // (a draw without one runs the last one's, which stays)
        held.programWords = uint32_t(compared <= Held::kProgramWords ? compared : 0);
        size_t at = 0;
        if (held.programWords != 0) programPart(w, [&](const uint32_t* piece, size_t n) { std::copy_n(piece, n, held.program + at), at += n; });
    }
    return forgot;
}

}  // namespace arcturus::engine::registers
