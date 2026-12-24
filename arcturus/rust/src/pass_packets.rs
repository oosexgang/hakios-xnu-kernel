//! The packets around a pass's draws: how it starts, how what it drew gets into memory, and the 2D engine's work, a
//! rectangle filled or copied. `adreno/pass_packets.cpp` has the C++ and says where each register's value was read.

use crate::a6xx::{self, Event};
use crate::pm4::Words;
use crate::rows::{Cut, Rows};

/// The most words one call of [`start`], [`tail`], [`flush`], [`fill`], [`copy`] or [`settle`] writes (pass_packets.hpp: `kMostWords`).
pub const MOST: usize = 512;
/// The most words of one rectangle, the registers of its format with it.
const RECTANGLE: usize = 40;

/// Bits of `what` in [`start`] (pass_packets.hpp: `Start`).
pub mod starts {
    /// the state no draw sets, all of it
    pub const BATCH: u32 = 1;
    /// (with BATCH) the caches alone: a pass before this one has set that state
    pub const QUICK: u32 = 2;
    /// the colour cache set up for memory
    pub const CCU: u32 = 4;
    /// ...with `CONCURRENT_RESOLVE`
    pub const CCU_RESOLVE: u32 = 8;
    /// the low resolution depth flushed
    pub const LRZ: u32 = 16;
    /// the window and no bins
    pub const PASS: u32 = 32;
    /// ...with turnip's LRZ feedback
    pub const LRZ_FEEDBACK: u32 = 64;
    /// `CP_SET_MARKER`
    pub const MARKER: u32 = 128;
}

/// Bits of `what` in [`tail`] (pass_packets.hpp: `Tail`).
pub mod tails {
    /// the colour cache flushed and waited for
    pub const COLOUR: u32 = 1;
    /// the depth cache
    pub const DEPTH: u32 = 2;
    /// the low resolution depth
    pub const LRZ: u32 = 4;
    /// `RB_DONE_TS`
    pub const DONE: u32 = 8;
    /// the caches between the GPU and memory
    pub const CACHE: u32 = 16;
    /// the event's TIMESTAMP bit, which has to stay clear on a phone
    pub const TIMESTAMP: u32 = 32;
}

/// Bits of [`Surface::kind`].
pub mod kinds {
    /// signed integers
    pub const SINT: u32 = 1;
    /// unsigned ones
    pub const UINT: u32 = 2;
    /// converted from and to sRGB
    pub const SRGB: u32 = 4;
    /// compressed (UBWC): `flags` is where its flag buffer is
    pub const FLAGS: u32 = 8;
}

/// Where the depth cache's flush of a pass is written in the pass's table, and the value (render.hpp: `kTableDepthFlushAt`).
const DEPTH_FLUSH: (u64, u32) = (16, 5);

/// A picture in memory, as the 2D engine is told of it.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Surface {
    /// its first byte's address
    pub at: u64,
    /// its flag buffer's, 0 for none
    pub flags: u64,
    /// `a6xx_format`
    pub format: u32,
    /// `a3xx_color_swap`
    pub swap: u32,
    /// `a6xx_tile_mode`
    pub tile: u32,
    /// from one row to the next, in bytes
    pub pitch: u32,
    /// the same of the flag buffer
    pub flag_pitch: u32,
    /// of [`kinds`]
    pub kind: u32,
}

/// A flush after the 2D engine's work: the colour cache's, which it writes through, and where `depth` is not 0 the depth
/// cache's after it. Each writes its value at its address when it is done, and is waited for.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Settle {
    /// where the colour cache's value goes
    pub colour_at: u64,
    /// and the depth cache's
    pub depth_at: u64,
    /// the colour cache's value
    pub colour: u32,
    /// the depth cache's; 0: it is left alone
    pub depth: u32,
}

/// A rectangle from the top left filled with one value.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Fill {
    /// what is filled
    pub to: Surface,
    /// the value, a word a channel
    pub value: [u32; 4],
    /// the rectangle's width
    pub w: u32,
    /// and height
    pub h: u32,
    /// what the engine works in between (`a6xx_2d_ifmt`)
    pub between: u32,
    /// (nothing)
    pub pad: u32,
}

/// A rectangle copied.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Copy {
    /// what is read
    pub from: Surface,
    /// what is written
    pub to: Surface,
    /// the rectangle read: x, y, width, height
    pub read: [u32; 4],
    /// the rectangle written
    pub write: [u32; 4],
    /// the width and height of the whole picture read
    pub size: [u32; 2],
    /// what the engine works in between (`a6xx_2d_ifmt`)
    pub between: u32,
    /// `a6xx_rotation`
    pub rotate: u32,
    /// `a3xx_msaa_samples` of what is read
    pub samples: u32,
    /// not 0: they are averaged
    pub average: u32,
    /// not 0: a scale is filtered
    pub filter: u32,
    /// (nothing)
    pub pad: u32,
}

const fn lo(a: u64) -> u32 {
    a as u32
}
const fn hi(a: u64) -> u32 {
    (a >> 32) as u32
}
/// A corner, as the window's and the 2D engine's registers have it.
const fn xy(x: u32, y: u32) -> u32 {
    x & 0x3fff | (y << 16) & 0x3fff_0000
}
const fn when(on: bool, bits: u32) -> u32 {
    if on {
        bits
    } else {
        0
    }
}

impl Words<'_> {
    fn reg(&mut self, reg: u32, value: u32) {
        self.registers(reg, [value]);
    }
    fn table(&mut self, table: &[(u32, u32)]) {
        for &(reg, value) in table {
            self.reg(reg, value);
        }
    }
    fn wait_for_idle(&mut self) {
        self.command(a6xx::CP_WAIT_FOR_IDLE, []);
    }
    fn event(&mut self, event: Event) {
        self.command(a6xx::CP_EVENT_WRITE, [event as u32]);
    }
    /// The event, and `value` written at `at` when it is done.
    fn event_value(&mut self, event: Event, at: u64, value: u32, timestamp: bool) {
        self.command(a6xx::CP_EVENT_WRITE, [event as u32 | when(timestamp, 1 << 30), lo(at), hi(at), value]);
    }
    fn wait_equal(&mut self, at: u64, value: u32) {
        self.command(a6xx::CP_WAIT_REG_MEM, [a6xx::WAIT_MEMORY_EQUAL, lo(at), hi(at), value, !0, a6xx::DELAY_CYCLES]);
    }
    fn wait_at_least(&mut self, at: u64, value: u32) {
        self.command(a6xx::CP_WAIT_MEM_GTE, [0, lo(at), hi(at), value]);
    }
}

/// How a pass starts: the state nothing after it sets, the caches, a window of `width` by `height`. `table` is the pass's
/// table and `border` where in it the border colours are.
pub fn start(w: &mut Words, width: u32, height: u32, border: u64, what: u32) {
    let on = |bit: u32| what & bit != 0;
    if on(starts::BATCH) {
        if !on(starts::QUICK) {
            w.command(a6xx::CP_SET_MODE, [0]);
        }
        w.event(Event::InvalidateColour);
        w.event(Event::InvalidateDepth);
        w.event(Event::CacheInvalidate);
        if !on(starts::QUICK) {
            w.reg(a6xx::HLSQ_INVALIDATE_CMD, a6xx::INVALIDATE_ALL);
            w.wait_for_idle();
            w.table(&a6xx::STATIC);
            w.command(a6xx::CP_SET_DRAW_STATE, [a6xx::DISABLE_ALL_GROUPS, 0, 0]);
            w.table(&a6xx::STATIC_AFTER);
            // (a size left from before would have its buffer read)
            for i in 0..a6xx::VFD_FETCHES {
                w.reg(a6xx::VFD_FETCH_SIZE + i * a6xx::VFD_FETCH_STRIDE, 0);
            }
            w.registers(a6xx::SP_TP_BORDER_COLOR_BASE_ADDR, [lo(border), hi(border)]);
            w.registers(a6xx::SP_PS_TP_BORDER_COLOR_BASE_ADDR, [lo(border), hi(border)]);
            w.table(&a6xx::STATIC_TAIL);
        }
    }
    if on(starts::CCU) {
        w.wait_for_idle();
        w.reg(a6xx::RB_CCU_CNTL, a6xx::CCU_SYSMEM | when(on(starts::CCU_RESOLVE), a6xx::CCU_CONCURRENT_RESOLVE));
    }
    if on(starts::LRZ) {
        w.event(Event::LrzFlush);
    }
    if on(starts::PASS) {
        let window = [xy(0, 0), xy(width.wrapping_sub(1), height.wrapping_sub(1))];
        w.registers(a6xx::GRAS_SC_WINDOW_SCISSOR_TL, window);
        w.registers(a6xx::GRAS_2D_RESOLVE_CNTL_1, window);
        for offset in [a6xx::RB_WINDOW_OFFSET, a6xx::RB_WINDOW_OFFSET2, a6xx::SP_WINDOW_OFFSET, a6xx::SP_TP_WINDOW_OFFSET] {
            w.reg(offset, xy(0, 0));
        }
        let bins = a6xx::BINS_SYSMEM | when(on(starts::LRZ_FEEDBACK), a6xx::BINS_LRZ_FEEDBACK);
        w.reg(a6xx::GRAS_BIN_CONTROL, bins);
        w.reg(a6xx::RB_BIN_CONTROL, bins);
        w.reg(a6xx::RB_BIN_CONTROL2, 0);
    }
    if on(starts::MARKER) {
        w.command(a6xx::CP_SET_MARKER, [a6xx::DIRECT_RENDER]);
    }
    if on(starts::PASS) {
        w.command(a6xx::CP_SKIP_IB2_ENABLE_GLOBAL, [0]);
        w.command(a6xx::CP_SET_VISIBILITY_OVERRIDE, [1]);
        w.command(a6xx::CP_SET_MODE, [0]);
    }
}

/// What puts a pass's pixels in memory, waited for. `table` is the pass's table, whose first words the flushes write.
pub fn tail(w: &mut Words, table: u64, what: u32) {
    let on = |bit: u32| what & bit != 0;
    let timestamp = on(tails::TIMESTAMP);
    w.wait_for_idle();
    if on(tails::COLOUR) {
        w.event_value(Event::FlushColourTs, table, 1, timestamp);
        w.wait_equal(table, 1);
    }
    if on(tails::DEPTH) {
        let (at, value) = (table.wrapping_add(DEPTH_FLUSH.0), DEPTH_FLUSH.1);
        w.event_value(Event::FlushDepthTs, at, value, false);
        w.wait_equal(at, value);
    }
    if on(tails::LRZ) {
        w.event(Event::LrzFlush);
    }
    if on(tails::DONE) {
        w.event_value(Event::RbDoneTs, table.wrapping_add(8), 3, timestamp);
        w.wait_equal(table.wrapping_add(8), 3);
    }
    if on(tails::CACHE) {
        w.event_value(Event::CacheFlushTs, table.wrapping_add(4), 2, timestamp);
        w.wait_at_least(table.wrapping_add(4), 2);
    }
}

/// The colour cache's pixels in memory in the middle of a pass; and the caches before memory flushed as well, or only
/// emptied for what is read next.
pub fn flush(w: &mut Words, table: u64, cache: bool) {
    tail(w, table, tails::COLOUR | when(cache, tails::CACHE));
    if !cache {
        w.event(Event::CacheInvalidate);
    }
}

/// The flush after the 2D engine's work.
pub fn settle(w: &mut Words, s: &Settle) {
    w.event_value(Event::FlushColourTs, s.colour_at, s.colour, false);
    w.wait_equal(s.colour_at, s.colour);
    if s.depth != 0 {
        w.event_value(Event::FlushDepthTs, s.depth_at, s.depth, false);
        w.wait_equal(s.depth_at, s.depth);
        w.event(Event::InvalidateDepth);
    } else {
        w.event(Event::InvalidateColour);
    }
    w.wait_for_idle();
}

/// What the engine is told of a format, for every rectangle until the next: `RB_2D_BLIT_CNTL` with `bits`.
fn format(w: &mut Words, to: &Surface, between: u32, bits: u32) {
    let kind = |bit: u32, set: u32| when(to.kind & bit != 0, set);
    let blit = bits | (to.format << 8) & 0xff00 | 0xf0_0000 | (between << 24) & 0x1f00_0000;
    w.reg(a6xx::RB_2D_UNKNOWN_8C01, 0);
    w.reg(a6xx::RB_2D_BLIT_CNTL, blit);
    w.reg(a6xx::GRAS_2D_BLIT_CNTL, blit);
    w.reg(a6xx::SP_2D_DST_FORMAT, kind(kinds::SINT, 2) | kind(kinds::UINT, 4) | (to.format << 3) & 0x7f8 | kind(kinds::SRGB, 0x800) | 0xf000);
}

impl Surface {
    /// `RB_2D_DST_INFO`, and `SP_PS_2D_SRC_INFO`'s low bits, which are the same
    fn info(&self) -> u32 {
        let kind = |bit: u32, set: u32| when(self.kind & bit != 0, set);
        self.format & 0xff | (self.tile << 8) & 0x300 | (self.swap << 10) & 0xc00 | kind(kinds::FLAGS, 0x1000) | kind(kinds::SRGB, 0x2000)
    }
    /// The flag buffer's three words, zeros for none
    fn flag_words(&self) -> [u32; 3] {
        [lo(self.flags), hi(self.flags), (self.flag_pitch >> 6) & 0xff]
    }
    fn written(&self, w: &mut Words) {
        w.registers(a6xx::RB_2D_DST_INFO, [self.info(), lo(self.at), hi(self.at), (self.pitch >> 6) & 0xffff]);
        w.registers(a6xx::RB_2D_DST_FLAGS, self.flag_words());
    }
}

/// `f`, and the flush after it.
pub fn fill(w: &mut Words, f: &Fill, after: &Settle) {
    format(w, &f.to, f.between, 0x80); // (SOLID_COLOR)
    w.registers(a6xx::GRAS_2D_DST_TL, [xy(0, 0), xy(f.w.wrapping_sub(1), f.h.wrapping_sub(1))]);
    w.registers(a6xx::RB_2D_SRC_SOLID_C0, f.value);
    f.to.written(w);
    w.command(a6xx::CP_BLIT, [a6xx::BLIT_SCALE]);
    settle(w, after);
}

/// The rectangle itself, its format told already.
fn rectangle(w: &mut Words, c: &Copy) {
    let last = |at: u32, n: u32| at.wrapping_add(n).wrapping_sub(1);
    let pixel = |v: u32| (v << 8) & 0x1ff_ff00;
    let ([x, y, width, height], [to_x, to_y, to_width, to_height]) = (c.read, c.write);
    w.registers(
        a6xx::GRAS_2D_SRC_TL_X,
        [pixel(x), pixel(last(x, width)), pixel(y), pixel(last(y, height)), xy(to_x, to_y), xy(last(to_x, to_width), last(to_y, to_height))],
    );
    let how = (c.samples << 14) & 0xc000 | when(c.filter != 0, 0x1_0000) | when(c.average != 0, 0x4_0000) | 0x50_0000;
    let size = c.size[0] & 0x7fff | (c.size[1] << 15) & 0x3fff_8000;
    w.registers(a6xx::SP_PS_2D_SRC_INFO, [c.from.info() | how, size, lo(c.from.at), hi(c.from.at), (c.from.pitch >> 6 << 9) & 0xff_fe00]);
    w.registers(a6xx::SP_PS_2D_SRC_FLAGS, c.from.flag_words());
    c.to.written(w);
    w.command(a6xx::CP_BLIT, [a6xx::BLIT_SCALE]);
}

/// `c`, and the flush after it.
pub fn copy(w: &mut Words, c: &Copy, after: &Settle) {
    format(w, &c.to, c.between, c.rotate & 7);
    rectangle(w, c);
    settle(w, after);
}

/// Where the copying of rows has got to (pass_packets.hpp: `RowsAt`). It starts as zeros.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct RowsAt {
    /// what is left of the copy being made
    cut: Cut,
    /// the copies before the one after it
    next: u64,
    /// the texel the engine was last told of, in bytes
    bytes: u32,
    /// (nothing)
    pad: u32,
}

impl RowsAt {
    /// Nothing copied yet.
    pub const START: RowsAt = RowsAt { cut: Cut::NONE, next: 0, bytes: 0, pad: 0 };
}

/// The format a texel of `bytes` is copied as, every bit as it was: its number, what the engine works in, its kind.
const fn raw(bytes: u32) -> (u32, u32, u32) {
    match bytes {
        1 => (0x03, 0x10, 0),            // FMT6_8_UNORM, R2D_UNORM8
        2 => (0x0f, 0x10, 0),            // FMT6_8_8_UNORM
        4 => (0x30, 0x10, 0),            // FMT6_8_8_8_8_UNORM
        8 => (0x68, 0x07, kinds::UINT),  // FMT6_32_32_UINT, R2D_INT32
        _ => (0x83, 0x07, kinds::UINT),  // FMT6_32_32_32_32_UINT
    }
}

/// As many rectangles of `copies` as `w` has room for, from `at` on. False: the last is written.
pub fn rows(w: &mut Words, copies: &[Rows], at: &mut RowsAt) -> bool {
    while w.room() >= RECTANGLE {
        let Some(p) = at.cut.next() else {
            let Some(copy) = usize::try_from(at.next).ok().and_then(|i| copies.get(i)) else { return false };
            at.cut = copy.cut();
            at.next += 1;
            continue;
        };
        let (number, between, kind) = raw(p.bytes);
        let side = |at: u64, pitch: u32| Surface { at, pitch, format: number, kind, ..Surface::default() };
        let c = Copy {
            from: side(p.from, p.from_pitch),
            to: side(p.to, p.to_pitch),
            read: [p.from_x, 0, p.w, p.h],
            write: [p.to_x, 0, p.w, p.h],
            size: [p.from_x + p.w, p.h],
            between,
            ..Copy::default()
        };
        if at.bytes != p.bytes {
            at.bytes = p.bytes;
            format(w, &c.to, between, 0);
        }
        rectangle(w, &c);
    }
    true
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::pm4::{self, Header};

    /// The packets `write` makes, as (register or opcode, words); every header's parity right, and all of them inside.
    fn packets(room: usize, write: impl FnOnce(&mut Words)) -> Vec<(u32, Vec<u32>)> {
        let mut memory = vec![0; room];
        let mut w = Words::new(&mut memory);
        write(&mut w);
        let n = w.len();
        assert!(n <= room, "{n} words");
        let (mut at, mut all) = (0, Vec::new());
        while at < n {
            let (which, count) = match pm4::decode(memory[at]).unwrap() {
                Header::Registers { reg, count } => (reg, count as usize),
                Header::Command { opcode, count } => (opcode, count as usize),
            };
            all.push((which, memory[at + 1..at + 1 + count].to_vec()));
            at += 1 + count;
        }
        assert_eq!(at, n);
        all
    }

    #[test]
    fn everything_fits() {
        let all = packets(MOST, |w| start(w, 1, 1, !0, !starts::QUICK));
        assert_eq!(all.iter().filter(|p| p.0 == a6xx::CP_EVENT_WRITE).count(), 4);
        assert!(all.contains(&(a6xx::GRAS_SC_WINDOW_SCISSOR_TL, vec![0, 0])));
        packets(MOST, |w| tail(w, 0x1_0000_0000, !0));
        let after = Settle { colour_at: 0x10, depth_at: 0x20, colour: 1, depth: 2 };
        packets(MOST, |w| fill(w, &Fill::default(), &after));
        packets(MOST, |w| copy(w, &Copy::default(), &after));
    }

    /// Nothing reads the pixels before the cache they are in has been flushed and waited for.
    #[test]
    fn a_flush_is_waited_for_where_it_writes() {
        for what in 0..64 {
            let all = packets(MOST, |w| tail(w, 0x1_2345_6000, what));
            for (i, (which, words)) in all.iter().enumerate() {
                if *which == a6xx::CP_EVENT_WRITE && words.len() == 4 {
                    let (then, wait) = &all[i + 1];
                    assert!(*then == a6xx::CP_WAIT_REG_MEM || *then == a6xx::CP_WAIT_MEM_GTE, "{what:#x}");
                    assert_eq!(wait[1..4], words[1..4], "{what:#x}");
                }
            }
        }
    }

    /// Rows written a buffer at a time are the rows written at once, and a buffer is never run over.
    #[test]
    fn rows_go_on_where_they_stopped() {
        let row = |from, width, height, bytes| Rows { from, to: 0x9_0000_0040, from_pitch: 70_000, to_pitch: 80_000, width, height, bytes };
        let copies = [row(0x1003, 9000, 7, 1), row(0x2000, 0, 3, 4), row(0x4000, 40_000, 2, 1), row(0x8000, 100, 5, 16)];
        let whole = packets(100_000, |w| assert!(!rows(w, &copies, &mut { RowsAt::START })));
        assert_eq!(whole.iter().filter(|p| p.0 == a6xx::CP_BLIT).count(), copies.iter().map(|r| r.cut().count()).sum::<usize>());
        assert_eq!(whole.iter().filter(|p| p.0 == a6xx::SP_2D_DST_FORMAT).count(), 2);
        for room in [RECTANGLE, 57, 100, 512] {
            let (mut at, mut parts, mut more) = (RowsAt::START, Vec::new(), true);
            while more {
                parts.extend(packets(room, |w| more = rows(w, &copies, &mut at)));
            }
            assert_eq!(parts, whole, "{room}");
        }
    }
}
