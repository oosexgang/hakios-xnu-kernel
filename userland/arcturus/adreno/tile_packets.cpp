// The packets of a pass drawn tile by tile (tile_packets.hpp), as turnip writes them (tu_cmd_buffer.cc, tu_clear_blit.cc) with
// fd6 (fd6_gmem.cc) as the second witness.
//
// SPDX-License-Identifier: MIT
#include "adreno/tile_packets.hpp"

#include <algorithm>

#include "adreno/a6xx.hpp"
#include "adreno/packets.hpp"

namespace arcturus::engine::tile_packets {

using namespace a6xx;
using namespace packets;
using render::kVscDrawPitch;
using render::kVscPrimPitch;

namespace {

constexpr uint32_t kMaxPipeTiles = 32;
constexpr uint32_t divUp(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

// BODY's packets onto STREAM behind a CP_COND_REG_EXEC: they run only if the predicate the last CP_REG_TEST set holds
// (turnip's tu_cond_exec_start and tu_cond_exec_end around a load's or a store's blit)
void condExec(pm4::Stream& stream, const pm4::Stream& body) {
    if (body.size() == 0) return;
    const uint32_t c[2] = {kCondRegExecPredTest, uint32_t(body.size())};
    stream.packet(CP_COND_REG_EXEC, c, 2);
    stream.appendWords(body.words());
}

void blit(pm4::Stream& stream, const Blit& b, a6xx_blit_event_type type) {
    regs(stream, REG_A6XX_RB_BLIT_DST_INFO, {b.info, b.lo, b.hi, b.pitch});
    regs(stream, REG_A6XX_RB_BLIT_FLAG_DST, {b.flagLo, b.flagHi, b.flagPitch});
    reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, b.bin);
    reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(type, false));
    event(stream, BLIT);
}

}  // namespace

void writeCpp(pm4::Stream& stream, const Tiles& t) {
    auto is = [&](uint32_t bit) { return (t.is & bit) != 0; };
    // the colour cache out of the tiles' way (it is not pipelined: after a WFI, as the sysmem value is written)
    stream.waitForIdle();
    reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlGmem());
    // the event blit's state common to every load and store (event_blit_setup)
    regs(stream, REG_A6XX_RB_BLIT_SCISSOR_TL, {regXY(t.fromX, t.fromY), regXY(t.toX, t.toY)});
    // (the bins' sample count, every attachment's: event_blit_setup's RB_BLIT_GMEM_MSAA_CNTL. A destination of as many
    // samples is loaded and stored sample for sample, one of one sample is the resolve -- each pixel's samples averaged)
    const uint32_t samples = A6XX_RB_BLIT_GMEM_MSAA_CNTL_SAMPLES(t.samples == 4 ? MSAA_FOUR : t.samples == 2 ? MSAA_TWO : MSAA_ONE);
    reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, samples);
    reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
    const uint32_t bin = binControlGmem(is(Tiles::kLrzFeedback), t.binW, t.binH);
    const uint32_t bin2 = A6XX_RB_BIN_CONTROL2_BINW(t.binW) | A6XX_RB_BIN_CONTROL2_BINH(t.binH);
    // The pipes: as fd's gmem layout groups bins (freedreno_gmem.c: tpp_y up by 2 until the rows fit the pipes, then
    // tpp_x up by 1), and each tile's place in its pipe the order the tiles are drawn in
    uint32_t tppX = 1, tppY = 1;
    while (divUp(t.rows, tppY) > kNumVscPipes) tppY += 2;
    while (divUp(t.rows, tppY) * divUp(t.cols, tppX) > kNumVscPipes) tppX++;
    const uint32_t pipesX = divUp(t.cols, tppX), pipesY = divUp(t.rows, tppY);
    // (a tile's place in its pipe is five bits of CP_SET_BIN_DATA5 and a bit of VSC_STATE's 32: a grid that needs more in a pipe
    // is drawn without binning, every draw in every tile. The draws' USE_VISIBILITY is ignored under the override)
    const uint64_t vsc = tppX * tppY <= kMaxPipeTiles ? t.vsc : 0;
    const uint64_t drawStrm = vsc, drawSizes = vsc + uint64_t(kNumVscPipes) * kVscDrawPitch, primStrm = drawSizes + render::kVscSizesBytes;
    auto crumb = [&](uint32_t v) {
        if (is(Tiles::kTrace) && vsc != 0) stream.memWrite(drawSizes + render::kVscTraceAt, &v, 1);
    };
    crumb(0xa);
    if (vsc != 0) {
        // the binning pass (emit_binning_pass): the whole window, RM6_BIN_VISIBILITY, the bins' layout, every draw once
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {regXY(t.x0, t.y0), regXY(t.x0 + t.cols * t.binW - 1, t.y0 + t.rows * t.binH - 1)});
        command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_VISIBILITY));
        command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
        command1(stream, CP_SET_MODE, 1);
        stream.waitForIdle();
        reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(BINNING_PASS));
        const uint32_t binning = binControl(BINNING_PASS, BUFFERS_IN_GMEM, is(Tiles::kLrzFeedback) ? LRZ_FEEDBACK_EARLY_LRZ_LATE_Z : LRZ_FEEDBACK_NONE,
                                            t.binW, t.binH) | (is(Tiles::kLrzFeedback) ? 0u : A6XX_GRAS_BIN_CONTROL_FORCE_LRZ_WRITE_DIS);
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL, binning);
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, bin2);
        reg(stream, REG_A6XX_VSC_BIN_SIZE, vscBinSize(t.binW, t.binH));
        reg64(stream, REG_A6XX_VSC_DRAW_STRM_SIZE_ADDRESS, drawSizes);
        reg(stream, REG_A6XX_VSC_BIN_COUNT, vscBinCount(t.cols, t.rows));
        uint32_t pipes[kNumVscPipes] = {};
        for (uint32_t p = 0; p < pipesX * pipesY; p++) {
            const uint32_t x = p % pipesX * tppX, y = p / pipesX * tppY;
            pipes[p] = vscPipeConfig(x, y, std::min(tppX, t.cols - x), std::min(tppY, t.rows - y));
        }
        stream.registers(REG_A6XX_VSC_PIPE_CONFIG_REG, pipes, kNumVscPipes);
        regs(stream, REG_A6XX_VSC_PRIM_STRM_ADDRESS, {uint32_t(primStrm), uint32_t(primStrm >> 32), kVscPrimPitch, kVscPrimPitch - 64});
        regs(stream, REG_A6XX_VSC_DRAW_STRM_ADDRESS, {uint32_t(drawStrm), uint32_t(drawStrm >> 32), kVscDrawPitch, kVscDrawPitch - 64});
        reg(stream, REG_A6XX_PC_POWER_CNTL, kMagicPcPowerCntl);
        reg(stream, REG_A6XX_VFD_POWER_CNTL, kMagicPcPowerCntl);
        event(stream, UNK_2C);
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, regXY(0, 0));
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, regXY(0, 0));
        if (is(Tiles::kResetControl)) reg(stream, REG_A6XX_SP_FS_CTRL_REG0, 0);
        for (size_t i = 0; t.stage != 1 && i < t.bodies.count; i++) stream.indirect(t.bodies.at[i].at, t.bodies.at[i].words);
        event(stream, UNK_2D);
        // the VSC wrote through the UCHE and the command processor reads the streams uncached: flushed and waited for
        stream.waitForIdle();
        eventTimestamp(stream, CACHE_FLUSH_TS, t.table + render::kTableBinFlushAt, render::kBinFlushValue, false);
        waitForWord(stream, t.table + render::kTableBinFlushAt, render::kBinFlushValue);
        stream.waitForMe();
        crumb(1);
        // A stream past its pipe's limit is cut short and its tiles would miss draws: the command processor compares each
        // used pipe's sizes with the limits (turnip's emit_vsc_overflow_test) and marks the queue's word, which turns the
        // binning off from then on (CommandBuffer::finish) -- this frame is what it is, the next ones draw every draw
        const uint64_t flag = drawSizes + render::kVscOverflowAt;
        for (uint32_t p = 0; p < pipesX * pipesY; p++) {
            for (uint32_t k = 0; k < 2; k++) {
                const uint32_t limit = k == 0 ? kVscDrawPitch - 64 : kVscPrimPitch - 64;
                const uint32_t w[8] = {uint32_t(WRITE_GE) | 1u << 8, (k == 0 ? 0x0c78u : 0x0c58u) + p, 0, limit, ~0u, uint32_t(flag), uint32_t(flag >> 32), 1u + k};
                stream.packet(CP_COND_WRITE5, w, 8);
            }
        }
        stream.packet(CP_WAIT_MEM_WRITES, nullptr, 0);
        // (and what the VSC says it wrote: VSC_STATE, VSC_PRIM_STRM_SIZE and VSC_DRAW_STRM_SIZE, 32 pipes each, after the word)
        for (uint32_t k = 0; is(Tiles::kTrace) && k < 3; k++) {
            const uint64_t at = drawSizes + render::kVscTraceAt + 0x80 * (k + 1);
            const uint32_t w[3] = {(0x0c38u + 0x20u * k) | 32u << CP_REG_TO_MEM_0_CNT__SHIFT, uint32_t(at), uint32_t(at >> 32)};
            stream.packet(CP_REG_TO_MEM, w, 3);
        }
    }
    const bool streams = vsc != 0 && (t.stage == 0 || t.stage >= 3);
    // Turnip's conditional loads and stores (tu_render_pass_cond_config): where the binning pass found no primitive the
    // tile is left as memory has it -- no load, no store. Not an attachment's the tiles clear (a Clear is no primitive:
    // its tiles must be stored), nor a resolve (stored whatever the draws): Blit::always.
    const bool conditional = streams && t.stage == 0 && is(Tiles::kConditional);
    static thread_local pm4::Stream some;
    auto blits = [&](const Span<Blit>& all, a6xx_blit_event_type type) {
        for (size_t i = 0; i < all.count; i++) {
            if (conditional && all.at[i].always == 0) {
                some.clear();
                blit(some, all.at[i], type);
                condExec(stream, some);
            } else {
                blit(stream, all.at[i], type);
            }
        }
    };
    for (uint32_t n = 0; n < t.cols * t.rows; n++) {
        const uint32_t place = t.stage == 8 ? t.cols * t.rows - 1 - n : n;   // (the bisect's: the tiles last to first)
        const uint32_t tx = place % t.cols, ty = place / t.cols;
        const uint32_t x1 = t.x0 + tx * t.binW, y1 = t.y0 + ty * t.binH;
        const uint32_t from = regXY(x1, y1), to = regXY(x1 + t.binW - 1, y1 + t.binH - 1);
        // tu6_emit_tile_select without a binning pass: every draw visits every tile, the window scissor keeping
        // what it writes inside this one; the window offset makes the tile's corner GMEM's origin. The window is
        // the whole bin even past the target's edge, as turnip's is: the draws' own scissors stop at the edge, and
        // the event blit's granules there are in the bin
        command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_START) | A6XX_CP_SET_MARKER_0_USES_GMEM);
        reg(stream, REG_A6XX_GRAS_BIN_CONTROL, bin);
        reg(stream, REG_A6XX_RB_BIN_CONTROL, bin);
        reg(stream, REG_A6XX_RB_BIN_CONTROL2, bin2);
        reg(stream, REG_A6XX_VFD_MODE_CNTL, A6XX_VFD_MODE_CNTL_RENDER_MODE(RENDERING_PASS));
        regs(stream, REG_A6XX_GRAS_SC_WINDOW_SCISSOR_TL, {from, to});
        regs(stream, REG_A6XX_GRAS_2D_RESOLVE_CNTL_1, {from, to});
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET, from);
        reg(stream, REG_A6XX_RB_WINDOW_OFFSET2, from);
        reg(stream, REG_A6XX_SP_WINDOW_OFFSET, from);
        reg(stream, REG_A6XX_SP_TP_WINDOW_OFFSET, from);
        if (streams) {
            // this tile's streams: its pipe's, and its place in the pipe (fd6_emit_tile_prep)
            const uint32_t pipe = (ty / tppY) * pipesX + tx / tppX;
            const uint32_t px = (tx / tppX) * tppX, py = (ty / tppY) * tppY;
            const uint32_t pw = std::min(tppX, t.cols - px), ph = std::min(tppY, t.rows - py);
            const uint32_t slot = (ty - py) * pw + (tx - px);
            crumb(0x100 + place);
            stream.waitForMe();
            command1(stream, CP_SET_MODE, 0);
            // (by offsets from the VSC registers the binning pass set, as turnip on A6XX; fd6's CP_SET_BIN_DATA5 with the
            // addresses works as well, stage 7, once RM6_BIN_END_OF_DRAWS lets each tile's streams go)
            const uint32_t w[4] = {cpSetBinData5_0(pw * ph, slot), pipe * kVscDrawPitch, pipe * 4, pipe * kVscPrimPitch};
            if (t.stage == 7) {
                const uint64_t d = drawStrm + uint64_t(pipe) * kVscDrawPitch, z = drawSizes + pipe * 4ull, q = primStrm + uint64_t(pipe) * kVscPrimPitch;
                const uint32_t a[7] = {w[0], uint32_t(d), uint32_t(d >> 32), uint32_t(z), uint32_t(z >> 32), uint32_t(q), uint32_t(q >> 32)};
                stream.packet(CP_SET_BIN_DATA5, a, 7);
            } else if (t.stage != 6) {
                stream.packet(CP_SET_BIN_DATA5_OFFSET, w, 4);
            }
            // the tile's bit of what the binning pass left in its pipe's VSC_STATE, as the predicate of the conditional
            // loads and stores below (tu6_emit_tile_select's tu6_emit_cond_for_load_stores, after the CP_WAIT_FOR_ME above)
            if (conditional) command1(stream, CP_REG_TEST, cpRegTest0(REG_A6XX_VSC_STATE_REG(pipe), slot, true));
            command1(stream, CP_SET_VISIBILITY_OVERRIDE, t.stage == 5 ? 1 : 0);
            if (t.stage != 4) command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 1);   // (fd6_emit_tile_prep's, with a binning pass)
            crumb(0x200 + place);
        } else {
            command1(stream, CP_SET_VISIBILITY_OVERRIDE, 1);
            command1(stream, CP_SET_MODE, 0);
        }
        // (the bins' samples again: a draw's MSAA state sets RB_BLIT_GMEM_MSAA_CNTL to 0, and the last tile's draws ran)
        if (t.samples > 1) reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, samples);
        blits(t.loads, BLIT_EVENT_LOAD);
        for (size_t i = 0; i < t.clears.count; i++) {
            const Clear& c = t.clears.at[i];
            reg(stream, REG_A6XX_RB_BLIT_DST_INFO, c.info);
            reg(stream, REG_A6XX_RB_BLIT_INFO, rbBlitInfo(BLIT_EVENT_CLEAR, false, 0xf));
            reg(stream, REG_A6XX_RB_BLIT_BASE_GMEM, c.bin);
            reg(stream, REG_A6XX_RB_UNKNOWN_88D0, 0);
            regs(stream, REG_A6XX_RB_BLIT_CLEAR_COLOR_DW0, {c.value[0], c.value[1], c.value[2], c.value[3]});
            event(stream, BLIT);
        }
        // A framebuffer fetch reads GMEM through the texture caches, which still hold what the last tile's fetches
        // read at the same GMEM addresses (probe "GMEM: framebuffer fetch": 9221 pixels of 24 tiles from the tile
        // before): dropped once a tile, the loads waited for first
        // (and, under kConditionalDraws, both the invalidation and the draws behind the tile's bit: where no primitive
        // reaches the tile nothing of the draws can, and a fetch has nothing to read -- the CC's glass passes, a few
        // draws over 56 tiles of which most stay empty, each ran its draws' words and dropped the texture caches)
        some.clear();
        pm4::Stream& into = conditional && is(Tiles::kConditionalDraws) ? some : stream;
        if (is(Tiles::kFetch)) {
            if (is(Tiles::kFetchWaits)) into.waitForIdle();
            event(into, CACHE_INVALIDATE);
        }
        if (is(Tiles::kResetControl)) reg(stream, REG_A6XX_SP_FS_CTRL_REG0, 0);
        // (an IB2: the draws' words once in memory, not once a tile in the stream; IB2s, past what one IB_SIZE counts)
        for (size_t i = 0; i < t.bodies.count; i++) into.indirect(t.bodies.at[i].at, t.bodies.at[i].words);
        if (&into == &some) condExec(stream, some);
        crumb(0x300 + place);
        // The command processor queues each tile's streams and lets one go only at this marker (tu6_render_tile's,
        // under hw binning): without it the third tile's CP_SET_BIN_DATA5 found the queue full and its draws hung
        // in PC, in whichever order the tiles ran (probe --bin-trace)
        if (streams && t.stage != 9) command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_END_OF_DRAWS) | A6XX_CP_SET_MARKER_0_USES_GMEM);
        command1(stream, CP_SKIP_IB2_ENABLE_GLOBAL, 0);
        command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RESOLVE) | A6XX_CP_SET_MARKER_0_USES_GMEM);
        if (t.samples > 1) reg(stream, REG_A6XX_RB_BLIT_GMEM_MSAA_CNTL, samples);
        blits(t.stores, BLIT_EVENT_STORE);
        if (is(Tiles::kTileWaits)) stream.waitForIdle();
        command1(stream, CP_SET_MARKER, setMarker0(RM6_BIN_RENDER_END));
        crumb(0x400 + place);
    }
    // (the draw-state groups put away: a draw after this pass, in sysmem, would otherwise have the last of them run before it)
    if (is(Tiles::kGrouped)) {
        const uint32_t off[3] = {setDrawState0(0, CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0), 0, 0};
        stream.packet(CP_SET_DRAW_STATE, off, 3);
    }
    // the stores out of the blit cache (tu6_tile_render_end's FD_CCU_CLEAN_BLIT_CACHE: PC_CCU_RESOLVE_TS on A6XX), waited
    // for as the tail waits for its flushes; then the CCU back where every other pass here expects it
    eventTimestamp(stream, PC_CCU_RESOLVE_TS, t.table + render::kTableBlitFlushAt, render::kBlitFlushValue, false);
    waitForWord(stream, t.table + render::kTableBlitFlushAt, render::kBlitFlushValue);
    stream.waitForIdle();
    reg(stream, REG_A6XX_RB_CCU_CNTL, rbCcuCntlSysmem() | (is(Tiles::kConcurrentResolve) ? A6XX_RB_CCU_CNTL_CONCURRENT_RESOLVE : 0u));
    crumb(0x999);
}

}  // namespace arcturus::engine::tile_packets
