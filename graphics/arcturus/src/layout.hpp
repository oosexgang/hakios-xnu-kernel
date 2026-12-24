// Where a texture's bytes lie: the pitch, the levels, the planes and the whole of it, and how much of a program's memory a
// copy reaches. In C++ (layout.cpp) and, with RUST=1, in Rust (rust/src/layout.rs). texture.hpp's texturePitch, textureLevel,
// depthLevel and textureBytes are these.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

#include "arcturus-engine/texture.hpp"

namespace arcturus::engine::layout {

// a depth or a stencil plane: tiled, a row's bytes and all of its
struct Plane {
    uint64_t pitch, bytes;
};

#define ARCTURUS_ENGINE_LAYOUT(WHO)                                                                                                      \
    uint64_t pitch##WHO(const FormatInfo& format, uint32_t width);                                                                      \
    TextureLevel level##WHO(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels, uint32_t level);                 \
    TextureLevel depthLevel##WHO(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t level);                             \
    uint64_t bytes##WHO(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels);                                     \
    Plane depthPlane##WHO(uint32_t bytesPerPixel, uint32_t width, uint32_t height, uint32_t samples);                                    \
    Plane stencilPlane##WHO(uint32_t width, uint32_t height, uint32_t samples);                                                          \
    bool reach##WHO(uint64_t rows, uint64_t row, uint64_t bytesPerRow, uint64_t images, uint64_t bytesPerImage, uint64_t* out);
ARCTURUS_ENGINE_LAYOUT(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_LAYOUT(Rust)
#endif
#undef ARCTURUS_ENGINE_LAYOUT

// a depth plane of SAMPLES samples a pixel, side by side
Plane depthPlane(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t samples = 1);
Plane stencilPlane(uint32_t width, uint32_t height, uint32_t samples = 1);
// the bytes from the first of IMAGES images BYTES_PER_IMAGE apart, each ROWS rows BYTES_PER_ROW apart, to the last row's end,
// ROW bytes long. False where that is more than 64 bits hold
bool reach(uint64_t rows, uint64_t row, uint64_t bytesPerRow, uint64_t images, uint64_t bytesPerImage, uint64_t* out);

}  // namespace arcturus::engine::layout
