// A region of a texture held against what the texture is (region.hpp).
//
// SPDX-License-Identifier: MIT
#include "core/region.hpp"

#include "core/layout.hpp"
#include "core/refusal.hpp"

namespace arcturus::engine::region {

namespace {

uint64_t blocks(uint32_t texels, uint32_t block) { return (uint64_t(texels) + block - 1) / block; }

}  // namespace

Refusal checkCpp(const State& s) {
    using R = Refusal;
    if ((s.is & State::kNotEmpty) != 0 && (s.w == 0 || s.h == 0 || s.d == 0)) return {R::kEmpty};
    if ((s.is & State::kSlices) != 0 && (s.d == 0 || uint64_t(s.z) + s.d > s.slices)) return {R::kSlices};
    const uint64_t rows = blocks(s.h, s.blockH), row = blocks(s.w, s.blockW) * s.bytes;
    if ((s.is & State::kPlace) != 0) {
        if (s.level >= s.levels) return {R::kLevel};
        if (uint64_t(s.x) + s.w > s.width || uint64_t(s.y) + s.h > s.height) return {R::kOutside};
        if (s.x % s.blockW != 0 || s.y % s.blockH != 0 || (s.w % s.blockW != 0 && s.x + s.w != s.width) || (s.h % s.blockH != 0 && s.y + s.h != s.height)) return {R::kBlocks};
        if (rows > 1 && s.bytesPerRow < row) return {R::kRow};
    }
    if ((s.is & State::kImages) != 0) {
        const bool whole = (s.is & State::kWholeRows) != 0;
        uint64_t image = 0;
        const bool held = layout::reachCpp(rows, whole ? s.bytesPerRow : row, s.bytesPerRow, 1, 0, &image);
        if (held ? s.d > 1 && s.bytesPerImage < image : s.d > 1 || !whole) return {R::kImage};
    }
    return {};
}

std::string words(const Refusal& r, const State& s, const char* name) {
    using R = Refusal;
    using refusal::n;
    const std::string place = "region " + n(s.w) + " x " + n(s.h) + " at (" + n(s.x) + ", " + n(s.y) + ")";
    switch (r.what) {
    case R::kEmpty: return "an empty region: " + n(s.w) + " x " + n(s.h) + " x " + n(s.d);
    case R::kSlices: return n(s.d) + " slices from " + n(s.z) + " of a texture of " + n(s.slices);
    case R::kLevel: return "mip level " + n(s.level) + " of a texture of " + n(s.levels);
    case R::kOutside:
        return place + " lies outside the " + n(s.width) + " x " + n(s.height) + (s.level != 0 ? " level " + n(s.level) + " of the" : std::string()) + " texture";
    case R::kBlocks: return place + " of a " + name + " texture: whole " + n(s.blockW) + " x " + n(s.blockH) + " blocks (or up to the edge)";
    case R::kRow: return "bytesPerRow " + n(s.bytesPerRow) + " is shorter than a row of " + n(s.w) + " pixels (" + n(blocks(s.w, s.blockW) * s.bytes) + " bytes)";
    case R::kImage:
        return "bytesPerImage " + n(s.bytesPerImage) + " is shorter than an image of " + n(blocks(s.h, s.blockH)) +
               ((s.is & State::kWholeRows) != 0 ? " rows of " + n(s.bytesPerRow) + " bytes" : " rows, " + n(s.bytesPerRow) + " bytes apart");
    default: return "";
    }
}

Refusal check(const State& s) {
#ifdef ARCTURUS_ENGINE_RUST
    return checkRust(s);
#else
    return checkCpp(s);
#endif
}

}  // namespace arcturus::engine::region
