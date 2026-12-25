// SPDX-License-Identifier: MIT
#include "adreno/registers.hpp"

#include <algorithm>
#include <cstring>

#include "adreno/draw_packets.hpp"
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

// the program part of a draw's words from FROM on, in order, a piece at a time: EACH(words, count)
template <typename Each>
static void programPart(const std::vector<uint32_t>& w, size_t from, Each each) {
    for (size_t i = from; i < w.size();) {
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

// whether the program part of W from FROM on is the last draw's; it is what is remembered from now on
static bool sameProgram(Held& held, const std::vector<uint32_t>& w, size_t from) {
    size_t n = 0;
    bool same = true;
    programPart(w, from, [&](const uint32_t* piece, size_t count) {
        if (n + count <= Held::kProgramWords && std::memcmp(held.program + n, piece, 4 * count) != 0) {
            std::copy_n(piece, count, held.program + n);
            same = false;
        }
        n += count;
    });
    same = same && n != 0 && n == held.programWords;
    held.programWords = uint32_t(n <= Held::kProgramWords ? n : 0);
    return same;
}

bool appendChangedCpp(pm4::Stream& to, const pm4::Stream& from, Held& held) {
    using namespace a6xx;
    const std::vector<uint32_t>& w = from.words();
    bool forgot = false;
    // whether the program is the last draw's (then its invalidate and loads are left out): looked at where its part
    // begins, as most draws have none
    enum { kUnseen, kSame, kOther } program = kUnseen;
    to.packet(pm4::kNop, nullptr, 0);
    for (size_t i = 0; i < w.size();) {
        const pm4::Header h = packets::ownHeader(w[i]);
        if (h.kind == pm4::Header::kRegisters) {
            uint32_t runStart = 0, runLen = 0;
            for (uint32_t k = 0; k < h.count; k++) {
                const uint32_t reg = h.reg + k;
                bool leave = held.hold(reg, w[i + 1 + k]);
                if (program == kUnseen && programRegister(reg)) program = sameProgram(held, w, i) ? kSame : kOther;
                if (reg == REG_A6XX_HLSQ_INVALIDATE_CMD) leave = program == kSame;   // (a command: written, it does something whatever it held)
                if (!leave) {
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
                held.clear();   // (CP_SET_DRAW_STATE and the like: what the registers hold is no longer known here, nor the program)
                forgot = true;
                program = kOther;
                break;
            }
            const bool load = h.count != 0 && programLoad(h.opcode, w[i + 1]);
            if (load && program == kUnseen) program = sameProgram(held, w, i) ? kSame : kOther;
            if (!(load && program == kSame)) to.packet(h.opcode, h.count ? &w[i + 1] : nullptr, h.count);
        }
        i += 1 + h.count;
    }
    return forgot;
}

bool appendChangedCpp(pm4::Stream& to, const draw_packets::Draw& d, Held& held) {
    static thread_local pm4::Stream own, apart;
    own.clear();
    apart.clear();
    draw_packets::writeCpp(own, &apart, d);
    return appendChangedCpp(to, own, held);
}

}  // namespace arcturus::engine::registers
