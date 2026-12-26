// The layout of textures (layout.hpp), as fdl6_layout has it for what the texture unit is told of, and this driver's own
// for the rest.
//
// SPDX-License-Identifier: MIT
#include "core/layout.hpp"

#include <algorithm>

namespace arcturus::engine {

#ifdef ARCTURUS_ENGINE_RUST
#define WHICH(NAME) NAME##Rust
#else
#define WHICH(NAME) NAME##Cpp
#endif

uint64_t texturePitch(const FormatInfo& format, uint32_t width) { return layout::WHICH(pitch)(format, width); }
TextureLevel textureLevel(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels, uint32_t level) {
    return layout::WHICH(level)(format, width, height, levels, level);
}
TextureLevel depthLevel(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t level) { return layout::WHICH(depthLevel)(format, width, height, level); }
uint64_t textureBytes(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels) { return layout::WHICH(bytes)(format, width, height, levels); }

namespace layout {

Plane depthPlane(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t samples) {
    return WHICH(depthPlane)(format.bytesPerPixel, width, height, samples);
}
Plane stencilPlane(uint32_t width, uint32_t height, uint32_t samples) { return WHICH(stencilPlane)(width, height, samples); }
bool reach(uint64_t rows, uint64_t row, uint64_t bytesPerRow, uint64_t images, uint64_t bytesPerImage, uint64_t* out) {
    return WHICH(reach)(rows, row, bytesPerRow, images, bytesPerImage, out);
}

namespace {
uint64_t up(uint64_t v, uint64_t to) { return (v + to - 1) / to * to; }
uint32_t minified(uint32_t v, uint32_t level) { return level > 31 ? 1 : std::max<uint32_t>(1, v >> level); }
constexpr uint64_t kPage = 4096;
}  // namespace

uint64_t pitchCpp(const FormatInfo& format, uint32_t width) {
    // fd6_layout.c:181-201 for a layout the driver chooses: pitchalign = cpp_shift, then pitch0 = align(width * cpp,
    // 1 << (pitchalign + 6)) = align(width * cpp, 64 * cpp); so a row is a multiple of 64 pixels
    // (a block format counts blocks across, as fdl_set_pitchalign does: nblocksx * cpp, cpp the block's bytes)
    return up(uint64_t(blocksAcross(format, width)) * format.bytesPerPixel, 64ull * format.bytesPerPixel);
}

TextureLevel levelCpp(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels, uint32_t level) {
    const uint64_t align = 64ull * format.bytesPerPixel;   // 1 << pitchalign, pitchalign = cpp_shift + 6
    const uint64_t pitch0 = pitchCpp(format, width);
    uint64_t offset = 0;
    TextureLevel out{};
    level = std::min<uint32_t>(level, 31);   // (they are all of one texel from there, and there are no more than 15)
    for (uint32_t l = 0; l <= level; l++) {
        const uint64_t pitch = up(std::max<uint64_t>(1, pitch0 >> l), align);
        const uint32_t h = minified(height, l);
        const uint64_t down = blocksDown(format, h);   // rows of blocks for a block format (fd6_layout.c's nblocksy)
        const uint64_t rows = l == levels - 1 ? up(down, 4) : down;
        out = TextureLevel{offset, pitch, minified(width, l), h};
        offset += rows * pitch;
    }
    return out;
}

// "Linear D/S is not supported by HW" (fd6_layout.c:157-164): a depth plane is fdl6's tiled layout (TILE6_3) at cpp 4 *
// samples -- the pitch aligned to 64 such texels (fdl6_tile_alignment, :81-95), its rows counted to 16, the plane 4096-aligned,
// and so is the base (base_align, :102-104: the buffer is whole pages).
Plane depthPlaneCpp(uint32_t bytesPerPixel, uint32_t width, uint32_t height, uint32_t samples) {
    const uint64_t cpp = uint64_t(bytesPerPixel) * samples, pitch = up(width * cpp, 64 * cpp);
    return {pitch, up(up(height, 16) * pitch, kPage)};
}

// A stencil plane is the same at cpp 1 * samples: at 1 the pitch is aligned to 128 bytes and the rows to 32; cpp 2 and 4 take
// pitchalign 2 (fdl6_tile_alignment: cpp == 2 by name, cpp 4 by its shift), so the pitch is aligned to 256 and the rows to 16.
Plane stencilPlaneCpp(uint32_t width, uint32_t height, uint32_t samples) {
    const uint64_t pitch = up(uint64_t(width) * samples, samples > 1 ? 256 : 128);
    return {pitch, up(up(height, samples > 1 ? 16 : 32) * pitch, kPage)};
}

// A depth texture's mip level (no depth format has blocks): each level its own tiled layout -- the pitch for its width, its rows to 16, its start
// 4096-aligned -- one after another. The RB draws into a level at that base and pitch and the Clear fills it there; the
// TP is not given these offsets (it would work fdl6's out), so a sampled view of such a texture is of level 0 alone.
TextureLevel depthLevelCpp(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t level) {
    level = std::min<uint32_t>(level, 31);
    uint64_t offset = 0;
    for (uint32_t l = 0; l < level; l++) offset += depthPlaneCpp(format.bytesPerPixel, minified(width, l), minified(height, l), 1).bytes;
    const uint32_t w = minified(width, level), h = minified(height, level);
    return TextureLevel{offset, depthPlaneCpp(format.bytesPerPixel, w, h, 1).pitch, w, h};
}

uint64_t bytesCpp(const FormatInfo& format, uint32_t width, uint32_t height, uint32_t levels) {
    levels = std::max<uint32_t>(levels, 1);
    if (format.depth || format.stencil) {
        // a depth-stencil texture's depth levels, then the S8 plane of level 0 alone (VFX's 16x16 four-level
        // Depth32Float_Stencil8 placeholder): the RB draws stencil into level 0 only, which a pass checks (render.cpp)
        const TextureLevel last = depthLevelCpp(format, width, height, levels - 1);
        return last.offset + depthPlaneCpp(format.bytesPerPixel, last.width, last.height, 1).bytes +
               (format.stencil ? stencilPlaneCpp(width, height, 1).bytes : 0);
    }
    const TextureLevel last = levelCpp(format, width, height, levels, levels - 1);
    return up(last.offset + up(blocksDown(format, last.height), 4) * last.pitch, kPage);
}

bool reachCpp(uint64_t rows, uint64_t row, uint64_t bytesPerRow, uint64_t images, uint64_t bytesPerImage, uint64_t* out) {
    *out = 0;
    if (rows == 0 || images == 0) return true;
    uint64_t before = 0, lines = 0;
    return !__builtin_mul_overflow(images - 1, bytesPerImage, &before) && !__builtin_mul_overflow(rows - 1, bytesPerRow, &lines) &&
           !__builtin_add_overflow(before, lines, &before) && !__builtin_add_overflow(before, row, out);
}

}  // namespace layout
}  // namespace arcturus::engine
