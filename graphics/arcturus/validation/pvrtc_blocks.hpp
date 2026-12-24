// The PVRTC blocks validation/texture_test.cpp decodes and an Apple GPU was given (validation/metal/pvrtc.mm --sums).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <vector>

#include "arcturus-engine/texture.hpp"

// a SIZE x SIZE level of blocks that look like nothing, and are the same everywhere: xorshift64
inline std::vector<uint8_t> pvrtcTestBlocks(uint32_t size, uint32_t bpp) {
    std::vector<uint8_t> blocks(arcturus::engine::pvrtcBytes(size, size, bpp));
    uint64_t x = 0x9e3779b97f4a7c15ull + bpp;
    for (uint8_t& b : blocks) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        b = uint8_t(x >> 24);
    }
    return blocks;
}

// FNV-1a
inline uint64_t pvrtcTestSum(const std::vector<uint8_t>& bytes) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint8_t b : bytes) h = (h ^ b) * 0x100000001b3ull;
    return h;
}
