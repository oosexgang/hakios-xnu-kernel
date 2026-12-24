// render.hpp's gmemTiles and gmemShare, in C++ (render_gmem.cpp) and, with RUST=1, in Rust (rust/src/tiles.rs), which is
// then what they are.
//
// SPDX-License-Identifier: MIT
#pragma once

#include "arcturus-engine/render.hpp"

namespace arcturus::engine::render {

bool gmemTilesCpp(GmemPlan* plan, const uint32_t area[4]);
bool gmemShareCpp(GmemPlan* plan, uint32_t touched);
#ifdef ARCTURUS_ENGINE_RUST
bool gmemTilesRust(GmemPlan* plan, const uint32_t area[4]);
bool gmemShareRust(GmemPlan* plan, uint32_t touched);
#endif

}  // namespace arcturus::engine::render
