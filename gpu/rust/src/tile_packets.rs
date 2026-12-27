//! The packets of a pass drawn tile by tile in the memory inside the GPU: the binning pass, then each tile's loads and
//! clears, the draws, its stores. `adreno/tile_packets.cpp` has the C++ and says why each packet is there and where it was
//! read; `adreno/render.cpp` decides what is loaded and stored, `adreno/render_gmem.cpp` how the tiles lie.

use crate::a6xx::{self, Event};
use crate::ffi::Span;
use crate::packets::{hi, lo, when, xy, Common};
use crate::pm4::Words;

/// Bits of [`Tiles::is`] (tile_packets.hpp: `Tiles::Is`).
pub mod tiled {
    #![allow(missing_docs)] // (the header has them)
    pub const GROUPED: u32 = 1;
    pub const RESET_CONTROL: u32 = 2;
    pub const CONDITIONAL: u32 = 4;
    pub const CONDITIONAL_DRAWS: u32 = 8;
    pub const FETCH: u32 = 16;
    pub const FETCH_WAITS: u32 = 32;
    pub const TILE_WAITS: u32 = 64;
    pub const LRZ_FEEDBACK: u32 = 128;
    pub const CONCURRENT_RESOLVE: u32 = 256;
    pub const TRACE: u32 = 512;
}

/// The binning's output of a pipe and where it is in the streams' memory (render.hpp: `kVscDrawPitch` and its neighbours).
const PIPES: u32 = 32;
/// The tiles a pipe can have: `VSC_STATE`'s bits.
const PIPE_TILES: u32 = 32;
const DRAW_PITCH: u32 = 0x4000;
const PRIMITIVE_PITCH: u32 = 0x2_0000;
const SIZES: u64 = PIPES as u64 * DRAW_PITCH as u64;
const PRIMITIVES: u64 = SIZES + 0x1000;
const OVERFLOW: u64 = SIZES + 0x7f0;
const TRACE: u64 = SIZES + 0x800;
/// The words of the pass's table the flushes write (render.hpp: `kTableBinFlushAt`, `kTableBlitFlushAt`).
const BIN_FLUSH: (u64, u32) = (76, 12);
const BLIT_FLUSH: (u64, u32) = (72, 11);

/// An attachment's bin loaded from its memory, or stored there.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Blit {
    /// `RB_BLIT_DST_INFO`: how it is there, where, its pitch
    pub memory: [u32; 4],
    /// `RB_BLIT_FLAG_DST`: the flag buffer, zeros for none
    pub flags: [u32; 3],
    /// `RB_BLIT_BASE_GMEM`: where the bin is
    pub bin: u32,
    /// not 0: in a tile no primitive reaches as well
    pub always: u32,
}

/// An attachment's bin filled.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Clear {
    /// `RB_BLIT_DST_INFO`: its format
    pub info: u32,
    /// where the bin is
    pub bin: u32,
    /// `RB_BLIT_CLEAR_COLOR`
    pub value: [u32; 4],
}

/// The draws' words in memory: what one `CP_INDIRECT_BUFFER` takes.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Body {
    /// where they are
    pub at: u64,
    /// how many
    pub words: u32,
    /// (nothing)
    pub pad: u32,
}

/// A pass and its tiles (tile_packets.hpp: `Tiles`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Tiles<'a> {
    /// what each tile starts with
    pub loads: Span<'a, Blit>,
    /// what it leaves in memory
    pub stores: Span<'a, Blit>,
    /// what is filled in place of a load
    pub clears: Span<'a, Clear>,
    /// the draws
    pub bodies: Span<'a, Body>,
    /// the pass's table
    pub table: u64,
    /// the visibility streams' memory, 0 for no binning
    pub streams: u64,
    /// of [`tiled`]
    pub is: u32,
    /// a part of the binning left out, to find which one hangs (render.hpp: `gmemBinningStage`); 0 is all of it
    pub stage: u32,
    /// samples a pixel
    pub samples: u32,
    /// the first pixel loads and stores touch
    pub from: [u32; 2],
    /// the last
    pub to: [u32; 2],
    /// the first tile's corner
    pub corner: [u32; 2],
    /// a tile's size
    pub bin: [u32; 2],
    /// how many across
    pub columns: u32,
    /// and down
    pub rows: u32,
    /// (nothing)
    pub pad: u32,
}

/// How the tiles are shared among the pipes the binning writes streams for: each has `across` by `down` of them.
#[derive(Clone, Copy)]
struct Pipes {
    across: u32,
    down: u32,
    columns: u32,
    rows: u32,
}

/// A tile's stream: the pipe it is in, its place there, and how many tiles that pipe has.
struct Slot {
    pipe: u32,
    place: u32,
    tiles: u32,
}

impl Pipes {
    fn of(columns: u32, rows: u32) -> Self {
        let (mut across, mut down) = (1, 1);
        while rows.div_ceil(down) > PIPES {
            down += 2;
        }
        while rows.div_ceil(down) * columns.div_ceil(across) > PIPES {
            across += 1;
        }
        Pipes { across, down, columns, rows }
    }
    /// No pipe has more tiles than it can tell apart.
    fn fit(&self) -> bool {
        self.across * self.down <= PIPE_TILES
    }
    fn wide(&self) -> u32 {
        self.columns.div_ceil(self.across)
    }
    fn count(&self) -> u32 {
        self.wide() * self.rows.div_ceil(self.down)
    }
    /// The first tile of the pipe at `x` and `y` among the pipes, and how many it has each way.
    fn tiles(&self, x: u32, y: u32) -> [u32; 4] {
        let (left, top) = (x * self.across, y * self.down);
        [left, top, self.across.min(self.columns - left), self.down.min(self.rows - top)]
    }
    fn slot(&self, x: u32, y: u32) -> Slot {
        let (across, down) = (x / self.across, y / self.down);
        let [left, top, width, height] = self.tiles(across, down);
        Slot { pipe: down * self.wide() + across, place: (y - top) * width + x - left, tiles: width * height }
    }
}

impl Tiles<'_> {
    fn is(&self, bit: u32) -> bool {
        self.is & bit != 0
    }
    /// `GRAS_BIN_CONTROL` for tiles in the GPU's memory.
    fn control(&self, binning: bool) -> u32 {
        self.size() | when(binning, 1 << 18) | if self.is(tiled::LRZ_FEEDBACK) { 2 << 24 } else { 1 << 21 }
    }
    /// ...and its two fields of a tile's size, which are all of `RB_BIN_CONTROL2`.
    fn size(&self) -> u32 {
        self.bin[0] >> 5 & 0x3f | (self.bin[1] >> 4 & 0x7f) << 8
    }
    /// The loads and stores of a tile no primitive reaches are left out.
    fn conditional(&self) -> bool {
        self.binned() && self.stage == 0 && self.is(tiled::CONDITIONAL)
    }
    /// The tiles draw what the streams name.
    fn binned(&self) -> bool {
        self.streams != 0 && !matches!(self.stage, 1 | 2)
    }
    /// Where the command processor has got to, written down for whoever looks after a hang.
    fn trace(&self, w: &mut Words, at: u32) {
        if self.is(tiled::TRACE) && self.streams != 0 {
            let to = self.streams.wrapping_add(TRACE);
            w.command(a6xx::CP_MEM_WRITE, [lo(to), hi(to), at]);
        }
    }
    fn draws(&self, w: &mut Words) {
        for body in self.bodies.get() {
            w.command(a6xx::CP_INDIRECT_BUFFER, [lo(body.at), hi(body.at), body.words]);
        }
    }
}

const MARKER_USES_TILES: u32 = 0x10;

/// The packets of `t`, after a pass's start and before its tail.
pub fn write(w: &mut Words, t: &Tiles) {
    let samples = match t.samples {
        4 => 2 << 3,
        2 => 1 << 3,
        _ => 0,
    };
    // the colour cache out of the tiles' way
    w.wait_for_idle();
    w.reg(a6xx::RB_CCU_CNTL, a6xx::CCU_TILES);
    w.registers(a6xx::RB_BLIT_SCISSOR_TL, [xy(t.from[0], t.from[1]), xy(t.to[0], t.to[1])]);
    w.reg(a6xx::RB_BLIT_GMEM_MSAA_CNTL, samples);
    w.reg(a6xx::RB_UNKNOWN_88D0, 0);
    let pipes = Pipes::of(t.columns, t.rows);
    // (too fine a grid for the streams: every draw in every tile)
    let t = &Tiles { streams: if pipes.fit() { t.streams } else { 0 }, ..*t };
    t.trace(w, 0xa);
    if t.streams != 0 {
        binning(w, t, &pipes);
    }
    let last = (t.columns * t.rows).wrapping_sub(1);
    for n in 0..t.columns * t.rows {
        tile(w, t, &pipes, if t.stage == 8 { last - n } else { n }, samples);
    }
    if t.is(tiled::GROUPED) {
        w.command(a6xx::CP_SET_DRAW_STATE, [a6xx::DISABLE_ALL_GROUPS, 0, 0]);
    }
    // the stores in memory, and the colour cache where every other pass has it
    let (at, value) = (t.table.wrapping_add(BLIT_FLUSH.0), BLIT_FLUSH.1);
    w.event_value(Event::ResolveTs, at, value, false);
    w.wait_equal(at, value);
    w.wait_for_idle();
    w.reg(a6xx::RB_CCU_CNTL, a6xx::CCU_SYSMEM | when(t.is(tiled::CONCURRENT_RESOLVE), a6xx::CCU_CONCURRENT_RESOLVE));
    t.trace(w, 0x999);
}

/// Every draw once over the whole window, its pixels left out: which primitives reach which tile, written to the streams.
fn binning(w: &mut Words, t: &Tiles, pipes: &Pipes) {
    const LIMITS: [(u32, u32); 2] = [(0x0c78, DRAW_PITCH - 64), (0x0c58, PRIMITIVE_PITCH - 64)]; // (VSC_DRAW_STRM_SIZE, VSC_PRIM_STRM_SIZE)
    let [x, y] = t.corner;
    let (sizes, primitives) = (t.streams.wrapping_add(SIZES), t.streams.wrapping_add(PRIMITIVES));
    w.registers(a6xx::GRAS_SC_WINDOW_SCISSOR_TL, [xy(x, y), xy(x + t.columns * t.bin[0] - 1, y + t.rows * t.bin[1] - 1)]);
    w.command(a6xx::CP_SET_MARKER, [2]); // (RM6_BIN_VISIBILITY)
    w.command(a6xx::CP_SET_VISIBILITY_OVERRIDE, [1]);
    w.command(a6xx::CP_SET_MODE, [1]);
    w.wait_for_idle();
    w.reg(a6xx::VFD_MODE_CNTL, 1);
    w.reg(a6xx::GRAS_BIN_CONTROL, t.control(true));
    w.reg(a6xx::RB_BIN_CONTROL, t.control(true));
    w.reg(a6xx::RB_BIN_CONTROL2, t.size());
    w.reg(a6xx::VSC_BIN_SIZE, t.bin[0] >> 5 | t.bin[1] >> 4 << 8);
    w.registers(a6xx::VSC_DRAW_STRM_SIZE_ADDRESS, [lo(sizes), hi(sizes)]);
    w.reg(a6xx::VSC_BIN_COUNT, t.columns << 1 | t.rows << 11);
    let mut each = [0; PIPES as usize];
    for (n, pipe) in (0..pipes.count()).zip(&mut each) {
        let [x, y, width, height] = pipes.tiles(n % pipes.wide(), n / pipes.wide());
        *pipe = x | y << 10 | width << 20 | height << 26;
    }
    w.registers(a6xx::VSC_PIPE_CONFIG_REG, each);
    w.registers(a6xx::VSC_PRIM_STRM_ADDRESS, [lo(primitives), hi(primitives), PRIMITIVE_PITCH, PRIMITIVE_PITCH - 64]);
    w.registers(a6xx::VSC_DRAW_STRM_ADDRESS, [lo(t.streams), hi(t.streams), DRAW_PITCH, DRAW_PITCH - 64]);
    w.reg(a6xx::PC_POWER_CNTL, 1);
    w.reg(a6xx::VFD_POWER_CNTL, 1);
    w.event(Event::BinningStarts);
    w.reg(a6xx::RB_WINDOW_OFFSET, 0);
    w.reg(a6xx::SP_TP_WINDOW_OFFSET, 0);
    if t.is(tiled::RESET_CONTROL) {
        w.reg(a6xx::SP_FS_CTRL_REG0, 0);
    }
    if t.stage != 1 {
        t.draws(w);
    }
    w.event(Event::BinningEnds);
    // the streams in memory before the command processor reads them
    w.wait_for_idle();
    let (at, value) = (t.table.wrapping_add(BIN_FLUSH.0), BIN_FLUSH.1);
    w.event_value(Event::CacheFlushTs, at, value, false);
    w.wait_equal(at, value);
    w.command(a6xx::CP_WAIT_FOR_ME, []);
    t.trace(w, 1);
    // a stream longer than its room was cut short, and draws with it: a word says so, and the next pass is not binned
    let flag = t.streams.wrapping_add(OVERFLOW);
    for pipe in 0..pipes.count() {
        for (k, (size, limit)) in (1u32..).zip(LIMITS) {
            w.command(a6xx::CP_COND_WRITE5, [5 | 1 << 8, size + pipe, 0, limit, !0, lo(flag), hi(flag), k]); // (WRITE_GE, to memory)
        }
    }
    w.command(a6xx::CP_WAIT_MEM_WRITES, []);
    if t.is(tiled::TRACE) {
        for k in 0..3 {
            let at = t.streams.wrapping_add(TRACE + 0x80 * u64::from(k + 1));
            w.command(a6xx::CP_REG_TO_MEM, [(a6xx::VSC_STATE + 0x20 * k) | 32 << 18, lo(at), hi(at)]);
        }
    }
}

fn blits(w: &mut Words, all: &[Blit], conditional: bool, kind: u32) {
    for b in all {
        w.behind(conditional && b.always == 0, |w| {
            w.registers(a6xx::RB_BLIT_DST_INFO, b.memory);
            w.registers(a6xx::RB_BLIT_FLAG_DST, b.flags);
            w.reg(a6xx::RB_BLIT_BASE_GMEM, b.bin);
            w.reg(a6xx::RB_BLIT_INFO, kind);
            w.event(Event::Blit);
        });
    }
}

/// The tile `place`, counted along the rows.
fn tile(w: &mut Words, t: &Tiles, pipes: &Pipes, place: u32, samples: u32) {
    const STORE: u32 = 0;
    const CLEAR: u32 = 2 | 0xf << 4; // (all four components)
    const LOAD: u32 = 3;
    let (x, y) = (place % t.columns, place / t.columns);
    let [left, top] = [t.corner[0] + x * t.bin[0], t.corner[1] + y * t.bin[1]];
    let (from, to) = (xy(left, top), xy(left + t.bin[0] - 1, top + t.bin[1] - 1));
    w.command(a6xx::CP_SET_MARKER, [4 | MARKER_USES_TILES]); // (RM6_BIN_RENDER_START)
    w.reg(a6xx::GRAS_BIN_CONTROL, t.control(false));
    w.reg(a6xx::RB_BIN_CONTROL, t.control(false));
    w.reg(a6xx::RB_BIN_CONTROL2, t.size());
    w.reg(a6xx::VFD_MODE_CNTL, 0);
    w.registers(a6xx::GRAS_SC_WINDOW_SCISSOR_TL, [from, to]);
    w.registers(a6xx::GRAS_2D_RESOLVE_CNTL_1, [from, to]);
    for offset in [a6xx::RB_WINDOW_OFFSET, a6xx::RB_WINDOW_OFFSET2, a6xx::SP_WINDOW_OFFSET, a6xx::SP_TP_WINDOW_OFFSET] {
        w.reg(offset, from);
    }
    let conditional = t.conditional();
    if t.binned() {
        let Slot { pipe, place: slot, tiles } = pipes.slot(x, y);
        t.trace(w, 0x100 + place);
        w.command(a6xx::CP_WAIT_FOR_ME, []);
        w.command(a6xx::CP_SET_MODE, [0]);
        let first = tiles << 16 | slot << 22;
        match t.stage {
            6 => (),
            7 => {
                let at = |start: u64, pitch: u32| t.streams.wrapping_add(start + u64::from(pipe) * u64::from(pitch));
                let (d, s, p) = (at(0, DRAW_PITCH), at(SIZES, 4), at(PRIMITIVES, PRIMITIVE_PITCH));
                w.command(a6xx::CP_SET_BIN_DATA5, [first, lo(d), hi(d), lo(s), hi(s), lo(p), hi(p)]);
            }
            _ => w.command(a6xx::CP_SET_BIN_DATA5_OFFSET, [first, pipe * DRAW_PITCH, pipe * 4, pipe * PRIMITIVE_PITCH]),
        }
        if conditional {
            // (whether any primitive reaches it, for what is behind it below)
            w.command(a6xx::CP_REG_TEST, [(a6xx::VSC_STATE + pipe) | (slot & 31) << 20 | 1 << 25]);
        }
        w.command(a6xx::CP_SET_VISIBILITY_OVERRIDE, [u32::from(t.stage == 5)]);
        if t.stage != 4 {
            w.command(a6xx::CP_SKIP_IB2_ENABLE_GLOBAL, [1]);
        }
        t.trace(w, 0x200 + place);
    } else {
        w.command(a6xx::CP_SET_VISIBILITY_OVERRIDE, [1]);
        w.command(a6xx::CP_SET_MODE, [0]);
    }
    // (again, and once more below: a draw's state sets it to 0)
    if t.samples > 1 {
        w.reg(a6xx::RB_BLIT_GMEM_MSAA_CNTL, samples);
    }
    blits(w, t.loads.get(), conditional, LOAD);
    for c in t.clears.get() {
        w.reg(a6xx::RB_BLIT_DST_INFO, c.info);
        w.reg(a6xx::RB_BLIT_INFO, CLEAR);
        w.reg(a6xx::RB_BLIT_BASE_GMEM, c.bin);
        w.reg(a6xx::RB_UNKNOWN_88D0, 0);
        w.registers(a6xx::RB_BLIT_CLEAR_COLOR_DW0, c.value);
        w.event(Event::Blit);
    }
    // the draws; before them, for one that reads its target, the last tile's pixels out of the texture caches
    let fetch = |w: &mut Words| {
        if t.is(tiled::FETCH) {
            if t.is(tiled::FETCH_WAITS) {
                w.wait_for_idle();
            }
            w.event(Event::CacheInvalidate);
        }
    };
    let reset = |w: &mut Words| {
        if t.is(tiled::RESET_CONTROL) {
            w.reg(a6xx::SP_FS_CTRL_REG0, 0);
        }
    };
    if conditional && t.is(tiled::CONDITIONAL_DRAWS) {
        reset(w);
        w.behind(true, |w| {
            fetch(w);
            t.draws(w);
        });
    } else {
        fetch(w);
        reset(w);
        t.draws(w);
    }
    t.trace(w, 0x300 + place);
    if t.binned() && t.stage != 9 {
        // (the tile's streams let go: the command processor holds two)
        w.command(a6xx::CP_SET_MARKER, [5 | MARKER_USES_TILES]); // (RM6_BIN_END_OF_DRAWS)
    }
    w.command(a6xx::CP_SKIP_IB2_ENABLE_GLOBAL, [0]);
    w.command(a6xx::CP_SET_MARKER, [6 | MARKER_USES_TILES]); // (RM6_BIN_RESOLVE)
    if t.samples > 1 {
        w.reg(a6xx::RB_BLIT_GMEM_MSAA_CNTL, samples);
    }
    blits(w, t.stores.get(), conditional, STORE);
    if t.is(tiled::TILE_WAITS) {
        w.wait_for_idle();
    }
    w.command(a6xx::CP_SET_MARKER, [7]); // (RM6_BIN_RENDER_END)
    t.trace(w, 0x400 + place);
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Whatever the grid, each tile has a place of its own in a pipe, and the pipes are never more than there are; nor are
    /// the tiles in one, of a grid that is binned.
    #[test]
    fn every_tile_is_in_one_pipe() {
        for columns in 1..24 {
            for rows in 1..70 {
                let pipes = Pipes::of(columns, rows);
                assert!(pipes.count() <= PIPES);
                if !pipes.fit() {
                    assert!(columns * rows > PIPE_TILES * PIPES / 2, "{columns}x{rows}: given up for nothing");
                    continue;
                }
                let mut seen = [0u32; PIPES as usize];
                for y in 0..rows {
                    for x in 0..columns {
                        let s = pipes.slot(x, y);
                        assert!(s.place < s.tiles && s.tiles <= PIPE_TILES && s.pipe < pipes.count(), "{columns}x{rows}: {x}, {y}");
                        assert_eq!(seen[s.pipe as usize] >> s.place & 1, 0, "{columns}x{rows}: {x}, {y}");
                        seen[s.pipe as usize] |= 1 << s.place;
                    }
                }
                assert_eq!(seen.iter().map(|s| s.count_ones()).sum::<u32>(), columns * rows);
            }
        }
    }
}
