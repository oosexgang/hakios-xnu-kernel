// A pass drawn tile by tile in the memory inside the GPU, as packets written from numbers alone: the binning pass, then each
// tile's loads and clears, the draws, its stores. Which attachments those are and how the tiles lie is render.cpp's
// encodeGmem's and render_gmem.cpp's.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

#include "adreno/draw_packets.hpp"
#include "adreno/pm4.hpp"
#include "core/render.hpp"

namespace arcturus::engine::tile_packets {

using draw_packets::Span;

// An attachment's bin loaded from its memory or stored there by the event blit: RB_BLIT_DST_INFO's four words,
// RB_BLIT_FLAG_DST's three (0 for a linear one), RB_BLIT_BASE_GMEM. ALWAYS: in a tile no primitive reaches as well
struct Blit {
    uint32_t info = 0, lo = 0, hi = 0, pitch = 0, flagLo = 0, flagHi = 0, flagPitch = 0, bin = 0, always = 0;
};
// ...or filled: RB_BLIT_DST_INFO, where it is, RB_BLIT_CLEAR_COLOR
struct Clear {
    uint32_t info = 0, bin = 0, value[4] = {};
};
// The draws' words in memory, whole packets: what one CP_INDIRECT_BUFFER takes
struct Body {
    uint64_t at = 0;
    uint32_t words = 0, pad = 0;
};

struct Tiles {
    // render::Options' switches of the same names (gmem...), and what the pass is
    enum Is : uint32_t {
        kGrouped = 1,             // (the draws' state is in draw-state groups: put away after the tiles)
        kResetControl = 2,        // (SP_FS_CTRL_REG0 0 before the draws)
        kConditional = 4,         // (in a binned pass a tile no primitive reaches is neither loaded nor stored)
        kConditionalDraws = 8,    // (nor are its draws' words run)
        kFetch = 16,              // (a draw reads an attachment: the texture caches dropped at each tile)
        kFetchWaits = 32,         // (the loads waited for before that)
        kTileWaits = 64,          // (a wait for idle after each tile's stores)
        kLrzFeedback = 128,
        kConcurrentResolve = 256,
        kTrace = 512,             // (the command processor writes where it has got to: gmemBinningTrace)
    };
    Span<Blit> loads, stores;
    Span<Clear> clears;
    Span<Body> bodies;
    uint64_t table = 0, vsc = 0;   // the pass's table; the visibility streams' memory (render::vscBytes), 0 for no binning
    uint32_t is = 0, stage = 0;    // STAGE: render::Options::gmemBinningStage
    uint32_t samples = 1;
    uint32_t fromX = 0, fromY = 0, toX = 0, toY = 0;   // what the event blits write, both ends inclusive
    uint32_t x0 = 0, y0 = 0, binW = 0, binH = 0, cols = 0, rows = 0;   // (render::GmemPlan's)
    uint32_t pad = 0;
};

// T's packets at STREAM's end, after a pass's start and before its tail
void writeCpp(pm4::Stream& stream, const Tiles& t);
#ifdef ARCTURUS_ENGINE_RUST
void writeRust(pm4::Stream& stream, const Tiles& t);   // (rust/src/tile_packets.rs)
inline void write(pm4::Stream& stream, const Tiles& t) { writeRust(stream, t); }
#else
inline void write(pm4::Stream& stream, const Tiles& t) { writeCpp(stream, t); }
#endif

}  // namespace arcturus::engine::tile_packets
