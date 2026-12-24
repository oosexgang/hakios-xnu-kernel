// Rows of bytes cut into rectangles for the 2D engine (rows.hpp).
//
// SPDX-License-Identifier: MIT
#include "core/rows.hpp"

#include <algorithm>

namespace arcturus::engine::rows {

#ifdef ARCTURUS_ENGINE_RUST
Cut cut(const render::Rows& rows) { return cutRust(rows); }
bool next(Cut* cut, Piece* out) { return nextRust(cut, out); }
#else
Cut cut(const render::Rows& rows) { return cutCpp(rows); }
bool next(Cut* cut, Piece* out) { return nextCpp(cut, out); }
#endif

Cut cutCpp(const render::Rows& r) {
    // Rows apart by what both pitch registers can say go down together; others one at a time, as turnip's
    // copy_buffer_to_image and copy_image_to_buffer take a buffer whose rows are not 64-aligned -- and so do rows that,
    // counted from the 64 bytes below their start, would reach past their own stride
    const uint64_t row = r.width * r.bytes;
    auto strides = [row](uint64_t at, uint64_t pitch) { return pitch % 64 == 0 && pitch < 0x200000 && (at & 63) + row <= pitch; };
    const bool together = r.height > 1 && strides(r.from, r.fromPitch) && strides(r.to, r.toPitch);
    Cut c{r.from, r.to, r.fromPitch, r.toPitch, r.width, 0, r.width != 0 ? r.height : 0, r.bytes, together ? kSide : 1, 0};
    // (an address or a stride that is no whole number of texels: the same bytes, one a texel)
    if ((r.from | r.to | (r.height > 1 ? r.fromPitch | r.toPitch : 0)) % r.bytes != 0) c.width = row, c.bytes = 1;
    return c;
}

bool nextCpp(Cut* c, Piece* out) {
    if (c->height == 0) return false;
    const uint64_t from = c->from + c->done * c->bytes, to = c->to + c->done * c->bytes;
    const uint32_t fromX = uint32_t(from & 63) / c->bytes, toX = uint32_t(to & 63) / c->bytes, h = std::min(c->height, c->down);
    const uint32_t w = uint32_t(std::min<uint64_t>(c->width - c->done, kSide - std::max(fromX, toX)));
    // one row's pitch is the row rounded up to 64 bytes (never stepped past, but it still says how wide a row is)
    auto pitch = [&](uint64_t apart, uint32_t x) { return h > 1 ? uint32_t(apart) : ((x + w) * c->bytes + 63) & ~63u; };
    *out = {from & ~uint64_t(63), to & ~uint64_t(63), fromX, toX, w, h, pitch(c->fromPitch, fromX), pitch(c->toPitch, toX), c->bytes, 0};
    c->done += w;
    if (c->done == c->width) {
        c->done = 0;
        c->from += h * c->fromPitch;
        c->to += h * c->toPitch;
        c->height -= h;
    }
    return true;
}

}  // namespace arcturus::engine::rows
