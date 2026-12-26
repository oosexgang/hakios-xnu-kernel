// SPDX-License-Identifier: MIT
#include "cpu/depth.hpp"

#define LANES for (uint32_t i = 0; i < 32; i++)

namespace arcturus::engine::cpu::depth {
namespace {

// the lanes where A compares so with B
template <typename T> uint32_t compare(uint32_t function, const T* a, const T* b) {
    uint32_t m = 0;
    switch (function) {
    case 0: return 0;
    case 1: LANES m |= uint32_t(a[i] < b[i]) << i; return m;
    case 2: LANES m |= uint32_t(a[i] == b[i]) << i; return m;
    case 3: LANES m |= uint32_t(a[i] <= b[i]) << i; return m;
    case 4: LANES m |= uint32_t(a[i] > b[i]) << i; return m;
    case 5: LANES m |= uint32_t(a[i] != b[i]) << i; return m;
    case 6: LANES m |= uint32_t(a[i] >= b[i]) << i; return m;
    default: return ~0u;
    }
}

// OPERATION on the lanes of MASK
void operate(uint32_t operation, const Face& f, uint32_t mask, uint8_t stencil[32]) {
    uint8_t made[32], reference = uint8_t(f.reference);
    switch (mask != 0 ? operation : 0) {
    case 1: LANES made[i] = 0; break;
    case 2: LANES made[i] = reference; break;
    case 3: LANES made[i] = uint8_t(stencil[i] + (stencil[i] != 255)); break;
    case 4: LANES made[i] = uint8_t(stencil[i] - (stencil[i] != 0)); break;
    case 5: LANES made[i] = uint8_t(~stencil[i]); break;
    case 6: LANES made[i] = uint8_t(stencil[i] + 1); break;
    case 7: LANES made[i] = uint8_t(stencil[i] - 1); break;
    default: return;
    }
    LANES {
        const uint8_t writes = uint8_t(mask >> i & 1 ? f.writeMask : 0);
        stencil[i] = uint8_t((stencil[i] & ~writes) | (made[i] & writes));
    }
}

}  // namespace

uint32_t runCpp(const Tests& t, uint32_t mask, uint32_t front, const float z[32], const float was[32], uint8_t stencil[32]) {
    const uint32_t nearer = t.is & Tests::kDepth ? compare(t.compare, z, was) : ~0u;
    if ((t.is & Tests::kStencil) == 0) return mask & nearer;
    uint32_t pass = 0;
    for (uint32_t side = 0; side < 2; side++) {
        const uint32_t mine = mask & (side == 0 ? front : ~front);
        if (mine == 0) continue;
        const Face& f = t.faces[side];
        uint8_t held[32], reference[32];
        LANES held[i] = uint8_t(stencil[i] & f.readMask), reference[i] = uint8_t(f.reference & f.readMask);
        const uint32_t through = compare(f.compare, reference, held);
        operate(f.operations[0], f, mine & ~through, stencil);
        operate(f.operations[1], f, mine & through & ~nearer, stencil);
        operate(f.operations[2], f, mine & through & nearer, stencil);
        pass |= mine & through & nearer;
    }
    return pass;
}

#ifndef ARCTURUS_ENGINE_RUST
uint32_t run(const Tests& t, uint32_t mask, uint32_t front, const float z[32], const float was[32], uint8_t stencil[32]) {
    return runCpp(t, mask, front, z, was, stencil);
}
#endif

}  // namespace arcturus::engine::cpu::depth
