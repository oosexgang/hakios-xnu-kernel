//! Rows of bytes cut into the rectangles the 2D engine copies. A rectangle starts at a multiple of 64 bytes and some texels
//! on, its rows are a multiple of 64 bytes apart, and it is at most [`SIDE`] texels wide and high, those before it with it.

/// The widest and the highest rectangle.
pub const SIDE: u32 = 0x4000;
/// What an address and a pitch are multiples of.
const ALIGN: u64 = 64;
/// The first pitch the registers do not hold.
const PITCHES: u64 = 0x20_0000;

/// `height` rows of `width` texels of `bytes` each to be copied (render.hpp: `Rows`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Rows {
    /// the first row's address, and where it goes
    pub from: u64,
    /// where it goes
    pub to: u64,
    /// from one row to the next, in bytes
    pub from_pitch: u64,
    /// and where they go
    pub to_pitch: u64,
    /// a row's texels
    pub width: u64,
    /// the rows
    pub height: u32,
    /// a texel's bytes: 1, 2, 4, 8 or 16
    pub bytes: u32,
}

/// One rectangle (rows.hpp: `Piece`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct Piece {
    /// a multiple of 64 at or before the first texel
    pub from: u64,
    /// and before the first written
    pub to: u64,
    /// the texels from there to the first
    pub from_x: u32,
    /// and to the first written
    pub to_x: u32,
    /// the texels across
    pub w: u32,
    /// the rows
    pub h: u32,
    /// from one row to the next, in bytes
    pub from_pitch: u32,
    /// and where they go
    pub to_pitch: u32,
    /// a texel's bytes
    pub bytes: u32,
    /// (nothing)
    pub pad: u32,
}

/// What is left to cut (rows.hpp: `Cut`): an iterator over the rectangles.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Cut {
    from: u64,
    to: u64,
    from_pitch: u64,
    to_pitch: u64,
    width: u64,
    done: u64,
    height: u32,
    bytes: u32,
    down: u32,
    pad: u32,
}

impl Rows {
    /// The rows, uncut.
    pub fn cut(&self) -> Cut {
        let row = self.width.saturating_mul(self.bytes.into());
        let steps = |at: u64, pitch: u64| pitch.is_multiple_of(ALIGN) && pitch < PITCHES && (at % ALIGN).saturating_add(row) <= pitch;
        // rows the pitch registers can step over go together, any others one by one
        let together = self.height > 1 && steps(self.from, self.from_pitch) && steps(self.to, self.to_pitch);
        let pitches = if self.height > 1 { self.from_pitch | self.to_pitch } else { 0 };
        // an address or a pitch that is no whole number of texels: the same bytes, one a texel
        let whole = (self.from | self.to | pitches).is_multiple_of(self.bytes.into());
        Cut {
            from: self.from,
            to: self.to,
            from_pitch: self.from_pitch,
            to_pitch: self.to_pitch,
            width: if whole { self.width } else { row },
            done: 0,
            height: if self.width != 0 { self.height } else { 0 },
            bytes: if whole { self.bytes } else { 1 },
            down: if together { SIDE } else { 1 },
            pad: 0,
        }
    }
}

impl Cut {
    /// Nothing to cut.
    pub const NONE: Cut = Cut { from: 0, to: 0, from_pitch: 0, to_pitch: 0, width: 0, done: 0, height: 0, bytes: 1, down: 1, pad: 0 };
}

impl Iterator for Cut {
    type Item = Piece;

    fn next(&mut self) -> Option<Piece> {
        if self.height == 0 {
            return None;
        }
        let (bytes, h) = (self.bytes, self.height.min(self.down));
        let done = self.done.wrapping_mul(bytes.into());
        let (from, to) = (self.from.wrapping_add(done), self.to.wrapping_add(done));
        let texels = |at: u64| (at % ALIGN) as u32 / bytes;
        let (from_x, to_x) = (texels(from), texels(to));
        let w = (self.width - self.done).min((SIDE - from_x.max(to_x)).into()) as u32;
        // one row's pitch is never stepped over, but it still says how wide the row is
        let pitch = |apart: u64, x: u32| if h > 1 { apart as u32 } else { ((x + w) * bytes).next_multiple_of(ALIGN as u32) };
        let piece = Piece {
            from: from - from % ALIGN,
            to: to - to % ALIGN,
            from_x,
            to_x,
            w,
            h,
            from_pitch: pitch(self.from_pitch, from_x),
            to_pitch: pitch(self.to_pitch, to_x),
            bytes,
            pad: 0,
        };
        self.done += u64::from(w);
        if self.done == self.width {
            self.done = 0;
            self.from = self.from.wrapping_add(self.from_pitch.wrapping_mul(h.into()));
            self.to = self.to.wrapping_add(self.to_pitch.wrapping_mul(h.into()));
            self.height -= h;
        }
        Some(piece)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The bytes a cut moves, as (from, to, bytes) runs in the order of the rows, the engine's limits held.
    fn runs(rows: &Rows) -> Vec<(u64, u64, u64)> {
        let mut all = Vec::new();
        for p in rows.cut() {
            assert!(p.from % 64 == 0 && p.to % 64 == 0 && p.from_pitch % 64 == 0 && p.to_pitch % 64 == 0, "{p:?}");
            assert!(p.w > 0 && p.h > 0 && p.h <= SIDE && p.from_x.max(p.to_x) + p.w <= SIDE, "{p:?}");
            assert!((p.from_x + p.w) * p.bytes <= p.from_pitch && (p.to_x + p.w) * p.bytes <= p.to_pitch, "{p:?}");
            assert!(u64::from(p.from_pitch.max(p.to_pitch)) < PITCHES, "{p:?}");
            for y in 0..u64::from(p.h) {
                let at = |base: u64, pitch: u32, x: u32| base + y * u64::from(pitch) + u64::from(x * p.bytes);
                all.push((at(p.from, p.from_pitch, p.from_x), at(p.to, p.to_pitch, p.to_x), u64::from(p.w * p.bytes)));
            }
        }
        all.sort_unstable();
        all
    }

    /// Every byte of every row goes where it should, once, and no other byte is touched.
    #[test]
    fn every_byte_once() {
        let mut seed = 1u64;
        let mut random = |n: u64| {
            seed = seed.wrapping_mul(6_364_136_223_846_793_005).wrapping_add(1_442_695_040_888_963_407);
            (seed >> 33) % n
        };
        for _ in 0..20_000 {
            let bytes = 1u32 << random(5);
            let width = if random(4) == 0 { 1 + random(40_000) } else { 1 + random(200) };
            let row = width * u64::from(bytes);
            let step = [1, u64::from(bytes), 64][random(3) as usize];
            let mut pitch = || row + random(5) * step;
            let (from_pitch, to_pitch) = (pitch().next_multiple_of(step), pitch().next_multiple_of(step));
            let (from, to) = (0x1000_0000 + random(65) * step, 0x9000_0000 + random(65) * step);
            let rows = Rows { from, to, from_pitch, to_pitch, width, height: 1 + random(20) as u32, bytes };
            let mut at = 0;
            let runs = runs(&rows);
            for y in 0..u64::from(rows.height) {
                let mut x = 0;
                while x < row {
                    let (f, t, n) = runs[at];
                    assert_eq!((f, t), (from + y * from_pitch + x, to + y * to_pitch + x), "{rows:?}");
                    x += n;
                    at += 1;
                }
                assert_eq!(x, row, "{rows:?}");
            }
            assert_eq!(at, runs.len(), "{rows:?}");
        }
    }

    #[test]
    fn rows_go_together_where_the_pitch_allows() {
        let r = Rows { from: 0x1000, to: 0x2000, from_pitch: 256, to_pitch: 512, width: 64, height: 40_000, bytes: 4 };
        assert_eq!(r.cut().map(|p| p.h).collect::<Vec<_>>(), [0x4000, 0x4000, 40_000 - 0x8000]);
        assert_eq!(Rows { from: 0x1004, height: 5, ..r }.cut().count(), 5); // past its stride, counted from 0x1000
        assert_eq!(Rows { from_pitch: 260, height: 5, ..r }.cut().count(), 5);
        assert_eq!(Rows { to_pitch: PITCHES, height: 5, ..r }.cut().count(), 5);
        assert_eq!(Rows { width: 0, ..r }.cut().count() + Rows { height: 0, ..r }.cut().count(), 0);
        assert_eq!(Rows { from: 0x1002, height: 1, ..r }.cut().map(|p| (p.bytes, p.from_x, p.w)).collect::<Vec<_>>(), [(1, 2, 256)]);
    }
}
