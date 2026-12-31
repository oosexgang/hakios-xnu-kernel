// The numbers of a pass in tiles, render.hpp's gmemTiles, gmemShare and drawArea among them, in C++ (render_gmem.cpp) and, with
// RUST=1, in Rust (rust/src/tiles.rs), which is then what they are.
//
// SPDX-License-Identifier: MIT
#pragma once

#include "core/render.hpp"

namespace arcturus::engine::render {

// GMEM's first shares, below the colour cache, by bytes a pixel: the attachments with a BPP that are not UNPLANNED, in order,
// the depth and the stencil after the colours. Each begins on 16 KiB (bins of whole 32 x 16 granules fit their share whatever
// the bins' shape). An unplanned one has none and its base 0, inside the bins: a stray write there would show, not hang the
// colour cache above them.
void gmemFirstSharesCpp(GmemPlan* plan);
// render::drawArea of a draw's viewport and scissor (of width 0: none) in a window
struct Seen {
    double viewport[4];    // x, y, width, height
    uint32_t scissor[4];   // the same
    uint32_t window[2];
};
bool drawAreaCpp(const Seen& seen, uint32_t area[4]);
bool gmemTilesCpp(GmemPlan* plan, const uint32_t area[4]);
bool gmemShareCpp(GmemPlan* plan, uint32_t touched);
#ifdef ARCTURUS_ENGINE_RUST
void gmemFirstSharesRust(GmemPlan* plan);
bool drawAreaRust(const Seen& seen, uint32_t area[4]);
bool gmemTilesRust(GmemPlan* plan, const uint32_t area[4]);
bool gmemShareRust(GmemPlan* plan, uint32_t touched);
#endif

}  // namespace arcturus::engine::render
