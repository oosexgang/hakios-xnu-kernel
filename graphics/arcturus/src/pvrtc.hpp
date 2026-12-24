// PVRTC1, which no A6xx unit reads: a level's blocks decoded by the processor into the RGBA8 its texture holds
// (texture.hpp: decodePvrtc, pvrtcBytes). In C++ (pvrtc.cpp) and, with RUST=1, in Rust (rust/src/pvrtc.rs).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace arcturus::engine::pvrtc {

// how many blocks from the first a W x H level reaches: as many as it has where both sides are powers of two, as Metal wants
// them, and some past those where they are not
uint64_t blocksReached(uint32_t w, uint32_t h, uint32_t bpp);

// DATA has 8 * blocksReached() bytes, RGBA room for 4 * W * H
void decodeCpp(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba);
#ifdef ARCTURUS_ENGINE_RUST
void decodeRust(const uint8_t* data, uint32_t w, uint32_t h, uint32_t bpp, uint8_t* rgba);
#endif

}  // namespace arcturus::engine::pvrtc
