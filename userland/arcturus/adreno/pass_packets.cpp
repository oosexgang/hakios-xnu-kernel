// The packets around a pass's draws (pass_packets.hpp).
//
// SPDX-License-Identifier: MIT
#include "adreno/pass_packets.hpp"

#include "adreno/a6xx.hpp"
#include "adreno/packets.hpp"

namespace arcturus::engine::pass_packets {

using namespace a6xx;
using namespace packets;

#ifdef ARCTURUS_ENGINE_RUST
#define ARCTURUS_ENGINE_PASS_PACKETS(NAME) NAME##Rust
#else
#define ARCTURUS_ENGINE_PASS_PACKETS(NAME) NAME##Cpp
#endif
void start(pm4::Stream& stream, uint32_t w, uint32_t h, uint64_t border, uint32_t what) { ARCTURUS_ENGINE_PASS_PACKETS(start)(stream, w, h, border, what); }
void tail(pm4::Stream& stream, uint64_t table, uint32_t what) { ARCTURUS_ENGINE_PASS_PACKETS(tail)(stream, table, what); }
void flush(pm4::Stream& stream, uint64_t table, bool cache) { ARCTURUS_ENGINE_PASS_PACKETS(flush)(stream, table, cache); }
void fill(pm4::Stream& stream, const Fill& f, const Settle& after) { ARCTURUS_ENGINE_PASS_PACKETS(fill)(stream, f, after); }
void copy(pm4::Stream& stream, const Copy& c, const Settle& after) { ARCTURUS_ENGINE_PASS_PACKETS(copy)(stream, c, after); }
void rows(pm4::Stream& stream, const render::Rows* copies, size_t count) { ARCTURUS_ENGINE_PASS_PACKETS(rows)(stream, copies, count); }
void settle(pm4::Stream& stream, const Settle& s) { ARCTURUS_ENGINE_PASS_PACKETS(settle)(stream, s); }
#undef ARCTURUS_ENGINE_PASS_PACKETS

void startCpp(pm4::Stream& stream, uint32_t w, uint32_t h, uint64_t border, uint32_t what) {
    // 1. batch start: fd6_emit_restore (fd6_emit.cc:1090-1160) with turnip's tu6_init_hw as the second witness
    // (tu_cmd_buffer.cc:1584-1660): CP_SET_MODE 0; the three invalidates (fd6_cache_inv, fd6_emit.h:271-276; turnip's A6XX
    // path has CACHE_INVALIDATE alone, the kernel already emits both CCU invalidates per submit); HLSQ_INVALIDATE_CMD;
    // a WFI; the static tables a6xx.hpp documents, in Gallium's order; CP_SET_DRAW_STATE disable-all (no state
    // group is left pending by a previous owner of the GPU, and r3d needs none active: tu_clear_blit.cc:3960-3967); the
    // 32 VFD_FETCH sizes zeroed so a stale BASE is never fetched; the two border colour bases at the table's zero entry.
    // Where the two witnesses' tables differ the table keeps fd6's (SP_FLOAT_CNTL F16_NO_INF, GRAS_UNKNOWN_8110 2);
    // both are --bisect items the lead must run.
    if ((what & kBatch) != 0 && (what & kQuick) == 0) {
        command1(stream, CP_SET_MODE, 0);
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        event(stream, CACHE_INVALIDATE);
        reg(stream, REG_A6XX_HLSQ_INVALIDATE_CMD, hlsqInvalidateCmdAll());
        stream.waitForIdle();
        for (const RegWrite& w : kStaticState) reg(stream, w.reg, w.value);
        {
            uint32_t w[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
            stream.packet(CP_SET_DRAW_STATE, w, 3);
        }
        for (const RegWrite& w : kStaticStateAfterDrawState) reg(stream, w.reg, w.value);
        for (uint32_t i = 0; i < kVfdFetchCount; i++) reg(stream, vfdFetchSize(i), 0);
        reg64(stream, REG_A6XX_SP_TP_BORDER_COLOR_BASE_ADDR, border);
        reg64(stream, REG_A6XX_SP_PS_TP_BORDER_COLOR_BASE_ADDR, border);
        for (const RegWrite& w : kStaticStateTail) reg(stream, w.reg, w.value);
    } else if ((what & kBatch) != 0) {
        event(stream, PC_CCU_INVALIDATE_COLOR);
        event(stream, PC_CCU_INVALIDATE_DEPTH);
        event(stream, CACHE_INVALIDATE);
    }
    // 2. RB_CCU_CNTL for sysmem after a WFI ("isn't pipelined", tu_cmd_buffer.cc:373-377; fd6_emit.cc:828 "early a6xx
    // needed this"): 0x10000000 in both witnesses (rbCcuCntlSysmem); bit 2, CONCURRENT_RESOLVE, is what darwin's kernel
    // wrote at boot (darwin.adreno.c:2904) and Mesa never sets for this chip -- the switch is the bisect's
    if ((what & kCcu) != 0) {
        stream.waitForIdle();
        reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | ((what & kCcuResolve) != 0 ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    }
    // fd6's LRZ_FLUSH at the start of a sysmem pass (fd6_gmem.cc:2001); turnip has none here. Under lrzOff with the LRZ
    // registers below, since it is the LRZ it flushes
    if ((what & kLrz) != 0) {
        event(stream, LRZ_FLUSH);
    }
    // 3. pass begin (tu6_sysmem_render_begin, tu_cmd_buffer.cc:2093-2142; fd6_emit_sysmem_prep, fd6_gmem.cc:2020-2056):
    // the window scissor is the whole target (BR inclusive: tu6_emit_window_scissor :736-747), GRAS_2D_RESOLVE_CNTL_1/2
    // beside it (:745-746), the four A6XX window offsets 0 (set_window_offset, fd6_gmem.cc:1223-1235; turnip's
    // A7XX_SP_PS_2D_WINDOW_OFFSET is not copied), GRAS/RB_BIN_CONTROL with BUFFERS_IN_SYSMEM and no bins (0x00c00000 as
    // fd6 and r3d; 0x03c00000 with turnip's LRZ feedback mask under binControlLrzFeedback), RB_BIN_CONTROL2 0, the
    // RM6_DIRECT_RENDER marker, CP_SKIP_IB2_ENABLE_GLOBAL 0, CP_SET_VISIBILITY_OVERRIDE 1 (what makes a draw without a
    // visibility stream legal), CP_SET_MODE 0. VPC_SO_DISABLE stays at the static table's 1 (turnip's; fd6 writes 0
    // here, fd6_gmem.cc:2053): not switchable in render::Options, named for the lead.
    if ((what & kPass) != 0) {
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(0, 0), regXY(w - 1, h - 1)});
        regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {regXY(0, 0), regXY(w - 1, h - 1)});
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, regXY(0, 0));
        reg(stream, REG_A6XX_SP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binControlSysmem((what & kLrzFeedback) != 0));
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binControlSysmem((what & kLrzFeedback) != 0));
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, 0);
    }
    if ((what & kMarker) != 0) {
        command1(stream, CP_SET_MARKER, setMarker0(RM6_DIRECT_RENDER));
    }
    if ((what & kPass) != 0) {
        command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 0);
    }
}

void tailCpp(pm4::Stream& stream, uint64_t table, uint32_t what) {
    // 19. the tail: a WFI (as compute's), then what puts the colour in memory -- PC_CCU_FLUSH_COLOR_TS as a 4-word event
    // writing 1 (turnip's form, tu_cmd_buffer.cc:48-70, with a value where turnip writes a dummy) and a wait for it
    // (neither witness waits: both let the kernel's fence follow; the kernel's own fence here has no CCU flush,
    // darwin.adreno.c:3496-3516, so the wait is cheap insurance); LRZ_FLUSH as both witnesses end a pass (tu_lrz.cc:465,
    // fd6_gmem.cc:2114); RB_DONE_TS only under tailRbDone (in neither witness's render end); CACHE_FLUSH_TS writing 2 and
    // CP_WAIT_MEM_GTE for it, compute's measured tail
    stream.waitForIdle();
    {
        const uint64_t ts = table + render::kTableTimestampsAt;
        const bool timestamp = (what & kTailTimestamp) != 0;
        if ((what & kTailColour) != 0) {
            eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, ts, 1, timestamp);
            waitForWord(stream, ts, 1);
        }
        // with a depth attachment its CCU too (tu6_emit_flushes' FD_CCU_CLEAN_DEPTH, the 4-word PC_CCU_FLUSH_DEPTH_TS on
        // A6XX): every draw is a pass of its own here, so the next draw's depth test must find this one's depth in memory
        if ((what & kTailDepth) != 0) {
            eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, table + render::kTableDepthFlushAt, render::kDepthFlushValue, false);
            waitForWord(stream, table + render::kTableDepthFlushAt, render::kDepthFlushValue);
        }
        if ((what & kTailLrz) != 0) {
            event(stream, LRZ_FLUSH);
        }
        if ((what & kTailDone) != 0) {
            eventTimestamp(stream, RB_DONE_TS, ts + 8, 3, timestamp);
            waitForWord(stream, ts + 8, 3);
        }
        if ((what & kTailCache) != 0) {
            eventTimestamp(stream, CACHE_FLUSH_TS, ts + 4, 2, timestamp);
            waitForWordAtLeast(stream, ts + 4, 2);
        }
    }
}

void flushCpp(pm4::Stream& stream, uint64_t table, bool cache) {
    tailCpp(stream, table, cache ? kTailColour | kTailCache : uint32_t(kTailColour));
    if (!cache) event(stream, CACHE_INVALIDATE);
}

// What tu_clear_sysmem_attachment does after a fill (tu_clear_blit.cc:4480-4489): the colour CCU cleaned -- the 2D engine
// writes through it -- in the 4-word form, waited for, as the tail does it, and invalidated; after a depth or stencil one
// (:4480-4483) the depth CCU, which holds both, cleaned and invalidated instead, so that a draw's test reads the fill. Then a
// WFI, so that the draw's writes, which go through the same caches, start after the fill has landed.
void settleCpp(pm4::Stream& stream, const Settle& s) {
    eventTimestamp(stream, PC_CCU_FLUSH_COLOR_TS, s.colourAt, s.colour, false);
    waitForWord(stream, s.colourAt, s.colour);
    if (s.depth != 0) {
        eventTimestamp(stream, PC_CCU_FLUSH_DEPTH_TS, s.depthAt, s.depth, false);
        waitForWord(stream, s.depthAt, s.depth);
    }
    event(stream, s.depth != 0 ? PC_CCU_INVALIDATE_DEPTH : PC_CCU_INVALIDATE_COLOR);
    stream.waitForIdle();
}

namespace {

// what the engine is told of a format (r2d_setup_common, tu_clear_blit.cc:455-521), for every rectangle until the next
void format(pm4::Stream& stream, const Surface& to, uint32_t blit) {
    reg(stream, REG_A6XX_RB_2D_UNKNOWN_8C01, 0);
    reg(stream, REG_A6XX_RB_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_GRAS_2D_BLIT_CNTL, blit);
    reg(stream, REG_A6XX_SP_2D_DST_FORMAT, sp2dDstFormat(to.format, (to.kind & kSint) != 0, (to.kind & kUint) != 0, (to.kind & kSrgb) != 0));
}

// where it writes (r2d_dst, tu_clear_blit.cc:396-413, over fdl6_view_init's RB_2D_DST_INFO). A compressed one's flag buffer
// the engine writes with the data
void written(pm4::Stream& stream, const Surface& to) {
    regs(stream, REG_A6XX_RB_2D_DST_INFO, {rb2dDstInfo(to.format, to.tile, to.swap, (to.kind & kSrgb) != 0) | ((to.kind & kFlags) != 0 ? A6XX_RB_2D_DST_INFO_FLAGS : 0u),
                                            uint32_t(to.at), uint32_t(to.at >> 32), A6XX_RB_2D_DST_PITCH(to.pitch)});
    regs(stream, REG_A6XX_RB_2D_DST_FLAGS, {uint32_t(to.flags), uint32_t(to.flags >> 32), A6XX_RB_2D_DST_FLAGS_PITCH(to.flagPitch)});
}

// one rectangle, its format told already: read (r2d_src, tu_clear_blit.cc:268-301; fdl6_view_init's SP_PS_2D_SRC_INFO,
// fd6_view.c:320-332), written, run
void rectangle(pm4::Stream& stream, const Copy& c) {
    // (the source rectangle then the destination one: six consecutive registers, BR inclusive in both)
    regs(stream, REG_A6XX_GRAS_2D_SRC_TL_X, {gras2dSrc(c.read[0]), gras2dSrc(c.read[0] + c.read[2] - 1), gras2dSrc(c.read[1]), gras2dSrc(c.read[1] + c.read[3] - 1),
                                            regXY(c.write[0], c.write[1]), regXY(c.write[0] + c.write[2] - 1, c.write[1] + c.write[3] - 1)});
    const uint32_t info = sp2dSrcInfo(c.from.format, c.from.swap, (c.from.kind & kSrgb) != 0, c.filter != 0) |
                          field(c.from.tile, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__SHIFT, A6XX_SP_PS_2D_SRC_INFO_TILE_MODE__MASK) |
                          ((c.from.kind & kFlags) != 0 ? A6XX_SP_PS_2D_SRC_INFO_FLAGS : 0u) | A6XX_SP_PS_2D_SRC_INFO_SAMPLES(a3xx_msaa_samples(c.samples)) |
                          (c.average != 0 ? A6XX_SP_PS_2D_SRC_INFO_SAMPLES_AVERAGE : 0u);
    regs(stream, REG_A6XX_SP_PS_2D_SRC_INFO, {info, sp2dSrcSize(c.size[0], c.size[1]), uint32_t(c.from.at), uint32_t(c.from.at >> 32), sp2dSrcPitch(c.from.pitch)});
    regs(stream, REG_A6XX_SP_PS_2D_SRC_FLAGS, {uint32_t(c.from.flags), uint32_t(c.from.flags >> 32), A6XX_SP_PS_2D_SRC_FLAGS_PITCH(c.from.flagPitch)});
    written(stream, c.to);
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
}

// a format of BYTES a texel whose copy gives every bit back as it was, and the intermediate it goes through (what
// encodeBlit falls back to): 8-bit unorm up to 4 bytes, 32-bit uint for 8 and 16
struct RawFormat {
    a6xx_format fmt;
    uint32_t ifmt, kind;
};
RawFormat rawOf(uint32_t bytes) {
    switch (bytes) {
    case 1: return {FMT6_8_UNORM, R2D_UNORM8, 0};
    case 2: return {FMT6_8_8_UNORM, R2D_UNORM8, 0};
    case 4: return {FMT6_8_8_8_8_UNORM, R2D_UNORM8, 0};
    case 8: return {FMT6_32_32_UINT, R2D_INT32, kUint};
    default: return {FMT6_32_32_32_32_UINT, R2D_INT32, kUint};
    }
}

}  // namespace

// (clear_sysmem_attachment, tu_clear_blit.cc:4402-4444, with r2d_setup_common, r2d_coords :145-163, r2d_clear_value, r2d_dst
// and r2d_run :551-570)
void fillCpp(pm4::Stream& stream, const Fill& f, const Settle& after) {
    format(stream, f.to, rb2dBlitCntlClear(f.to.format, f.between));
    regs(stream, REG_A6XX_GRAS_2D_DST_TL, {regXY(0, 0), regXY(f.w - 1, f.h - 1)});
    regs(stream, REG_A6XX_RB_2D_SRC_SOLID_C0, {f.value[0], f.value[1], f.value[2], f.value[3]});
    written(stream, f.to);
    command1(stream, CP_BLIT, cpBlit0(BLIT_OP_SCALE));
    settleCpp(stream, after);
}

void copyCpp(pm4::Stream& stream, const Copy& c, const Settle& after) {
    format(stream, c.to, rb2dBlitCntlCopy(c.to.format, c.between) | (c.rotate & A6XX_RB_2D_BLIT_CNTL_ROTATE__MASK));
    rectangle(stream, c);
    settleCpp(stream, after);
}

void rowsCpp(pm4::Stream& stream, const render::Rows* copies, size_t count) {
    uint32_t bytes = 0;   // the texel the registers are set for
    Copy c;
    for (size_t i = 0; i < count; i++) {
        rows::Cut cut = rows::cutCpp(copies[i]);
        for (rows::Piece p; rows::nextCpp(&cut, &p);) {
            const RawFormat raw = rawOf(p.bytes);
            c.from.format = c.to.format = raw.fmt;
            c.from.kind = c.to.kind = raw.kind;
            if (p.bytes != bytes) format(stream, c.to, rb2dBlitCntlCopy(raw.fmt, raw.ifmt));
            bytes = p.bytes;
            c.from.at = p.from, c.from.pitch = p.fromPitch;
            c.to.at = p.to, c.to.pitch = p.toPitch;
            c.read[0] = p.fromX, c.write[0] = p.toX;
            c.read[2] = c.write[2] = p.w, c.read[3] = c.write[3] = p.h;
            c.size[0] = p.fromX + p.w, c.size[1] = p.h;
            rectangle(stream, c);
        }
    }
}

}  // namespace arcturus::engine::pass_packets
