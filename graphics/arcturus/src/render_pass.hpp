// What a draw's encoder (render.cpp) takes of a pass's start, Clears and tail (render_pass.cpp).
//
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

#include "arcturus-engine/a6xx.hpp"
#include "arcturus-engine/pm4.hpp"
#include "arcturus-engine/texture.hpp"
#include "render_shared.hpp"

namespace arcturus::engine::render {

// what the RB, SP_FS_MRT and the 2D engine's destination are given: the colour column of fd6_format_table.c, which
// differs from the TP's FMT for RGB10A2 (10_10_10_2_UNORM_DEST)
inline a6xx::a6xx_format colorFmt(const FormatInfo& f) { return f.rbFmt != a6xx::FMT6_NONE ? f.rbFmt : f.fmt6; }

// What a Clear writes: the 2D engine's intermediate format and RB_2D_SRC_SOLID_C0..3, the clear colour packed per
// channel as r2d_clear_value packs it (tu_clear_blit.cc:166-231). The channels a format does not have stay 0 (the
// swizzle > W skip), RGBA order whatever the memory order: RB_2D_DST_INFO's swap places them. Metal hands the colour
// as doubles; an integer target takes it as integers, which must be whole and in range to mean anything.
struct ClearWords {
    uint32_t ifmt;
    uint32_t value[4];
};

// the first attachment the pass has, colour before depth
const Texture* firstAttachment(const RenderPass& pass);

// the table's words the stream addresses, zeroed before the GPU sees them
void tableStart(uint8_t* tableCpu);
// the batch start, the CCU set to sysmem, the pass begin, for a window of W by H
void passStart(pm4::Stream& stream, uint32_t W, uint32_t H, uint64_t table, const Options& o);
// the Clear words of every attachment that asks for a Clear (the rest left zero)
bool clearsOf(const RenderPass& pass, ClearWords out[kMaxColorOutputs], std::string* why);
// the colour attachments' Clears, and the depth's and the stencil's; SKIP's bits are cleared elsewhere
void clearAll(pm4::Stream& stream, const RenderPass& pass, const ClearWords c[kMaxColorOutputs], uint64_t table, uint32_t skip = 0);
void zsClears(pm4::Stream& stream, const RenderPass& pass, uint64_t table, uint32_t skip = 0);
// what puts the pass's pixels in memory, waited for; DEPTH: a depth attachment is bound
void passTail(pm4::Stream& stream, uint64_t table, const Options& o, bool depth = false);

}  // namespace arcturus::engine::render
