// The packets around a pass's draws, each written from numbers alone: how a pass starts, how what it drew gets into memory,
// and the 2D engine's work, a rectangle filled or copied. Which textures those are, and whether they may be, is
// render_pass.cpp's. In C++ (pass_packets.cpp) and, with RUST=1, in Rust (rust/src/pass_packets.rs), which is then what it is.
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

#include "arcturus-engine/pm4.hpp"
#include "arcturus-engine/render.hpp"
#include "rows.hpp"

namespace arcturus::engine::pass_packets {

// The most words one of start, tail, flush, fill, copy and settle writes, and what the rows are written by
constexpr size_t kMostWords = 512;

// start's WHAT: the state no draw sets (with kQuick the caches alone: a pass before this one has set it), the colour cache
// set up for memory (with CONCURRENT_RESOLVE), the LRZ flushed, the window and no bins (with turnip's LRZ feedback), the marker
enum Start : uint32_t { kBatch = 1, kQuick = 2, kCcu = 4, kCcuResolve = 8, kLrz = 16, kPass = 32, kLrzFeedback = 64, kMarker = 128 };
// tail's WHAT: what is flushed, and the event's TIMESTAMP bit, which has to stay clear on a phone
enum Tail : uint32_t { kTailColour = 1, kTailDepth = 2, kTailLrz = 4, kTailDone = 8, kTailCache = 16, kTailTimestamp = 32 };
// Surface's KIND: integers, sRGB converted, and compressed (UBWC), FLAGS then being where its flag buffer is
enum Kind : uint32_t { kSint = 1, kUint = 2, kSrgb = 4, kFlags = 8 };

// A picture in memory as the 2D engine is told of it: PITCH and FLAG_PITCH in bytes, 0 and 0 for no flag buffer
struct Surface {
    uint64_t at = 0, flags = 0;
    uint32_t format = 0, swap = 0, tile = 0, pitch = 0, flagPitch = 0, kind = 0;
};
// A flush after the 2D engine's work: the colour cache's, which it writes through, and where DEPTH is not 0 the depth
// cache's after it; each writes its value at its address when it is done, and is waited for
struct Settle {
    uint64_t colourAt = 0, depthAt = 0;
    uint32_t colour = 0, depth = 0;
};
// W x H from the top left filled with VALUE; BETWEEN: a6xx_2d_ifmt
struct Fill {
    Surface to;
    uint32_t value[4] = {};
    uint32_t w = 0, h = 0, between = 0, pad = 0;
};
// READ of a picture of SIZE copied into WRITE, each x, y, width, height; ROTATE: a6xx_rotation, SAMPLES: a3xx_msaa_samples
struct Copy {
    Surface from, to;
    uint32_t read[4] = {}, write[4] = {}, size[2] = {};
    uint32_t between = 0, rotate = 0, samples = 0, average = 0, filter = 0, pad = 0;
};

// (BORDER: the border colours' address; TABLE: the pass's table; CACHE: the caches before memory flushed too, not only emptied)
#define ARCTURUS_ENGINE_PASS_PACKETS(WHO)                                                                                                \
    void start##WHO(pm4::Stream& stream, uint32_t w, uint32_t h, uint64_t border, uint32_t what);                                        \
    void tail##WHO(pm4::Stream& stream, uint64_t table, uint32_t what);                                                                  \
    void flush##WHO(pm4::Stream& stream, uint64_t table, bool cache);                                                                    \
    void fill##WHO(pm4::Stream& stream, const Fill& f, const Settle& after);                                                             \
    void copy##WHO(pm4::Stream& stream, const Copy& c, const Settle& after);                                                             \
    void rows##WHO(pm4::Stream& stream, const render::Rows* copies, size_t count);                                                       \
    void settle##WHO(pm4::Stream& stream, const Settle& s);
ARCTURUS_ENGINE_PASS_PACKETS(Cpp)
#ifdef ARCTURUS_ENGINE_RUST
ARCTURUS_ENGINE_PASS_PACKETS(Rust)
#endif
#undef ARCTURUS_ENGINE_PASS_PACKETS

void start(pm4::Stream& stream, uint32_t w, uint32_t h, uint64_t border, uint32_t what);
void tail(pm4::Stream& stream, uint64_t table, uint32_t what);
void flush(pm4::Stream& stream, uint64_t table, bool cache);
void fill(pm4::Stream& stream, const Fill& f, const Settle& after);
void copy(pm4::Stream& stream, const Copy& c, const Settle& after);
void rows(pm4::Stream& stream, const render::Rows* copies, size_t count);   // (no flush after them: settle)
void settle(pm4::Stream& stream, const Settle& s);

}  // namespace arcturus::engine::pass_packets
