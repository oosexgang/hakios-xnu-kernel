//! How a pass's bins lie in GMEM, the memory inside the GPU: the bins' size and the grid over the part of the window the
//! draws reach, and GMEM given again among the attachments that were drawn into. Which passes can be drawn so, and each
//! attachment's first share, stay in `adreno/render_gmem.cpp` (`gmemPlan`), as do the packets.

/// The colour attachments a pass can have.
pub const COLOURS: usize = 8;

const ALIGN_W: u32 = 32;
const ALIGN_H: u32 = 16;
const MAX_W: u32 = 1024;
const MAX_H: u32 = 1008;

/// Where an attachment's bin lies and how much room it has; `bpp` 0 where there is none.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Bin {
    /// its first byte in GMEM
    pub base: u32,
    /// the bytes it may take
    pub room: u32,
    /// a pixel's bytes, all its samples'
    pub bpp: u32,
}

/// The part of `GmemPlan` (render.hpp) that is worked out here.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Plan {
    /// the colour attachments' bins
    pub colour: [Bin; COLOURS],
    /// the depth's
    pub depth: Bin,
    /// the stencil's
    pub stencil: Bin,
    /// the attachments given no share, a mask
    pub unplanned: u32,
    /// not 0: bins as near to square as fit
    pub square: u32,
    /// the grid's corner
    pub x0: u32,
    /// the grid's corner
    pub y0: u32,
    /// a bin's pixels across; 0 until they are chosen, and then they stay
    pub bin_w: u32,
    /// a bin's pixels down
    pub bin_h: u32,
    /// bins across
    pub cols: u32,
    /// bins down
    pub rows: u32,
}

impl Plan {
    /// The bins there are.
    fn bins(&self) -> impl Iterator<Item = &Bin> {
        let colour = self.colour.iter().enumerate().filter(|(i, _)| self.unplanned >> i & 1 == 0).map(|(_, b)| b);
        colour.chain([&self.depth, &self.stencil]).filter(|b| b.bpp != 0)
    }

    /// The rows a bin `w` wide holds in every room, a multiple of [`ALIGN_H`]; less than one: none fits.
    fn rows_of(&self, w: u32) -> u32 {
        self.bins().fold(MAX_H, |fit, b| fit.min(b.room / (w * b.bpp) / ALIGN_H * ALIGN_H))
    }

    /// The widest a bin `h` tall can be in every room, of `most` at most, a multiple of [`ALIGN_W`].
    fn width_of(&self, h: u32, most: u32) -> u32 {
        self.bins().fold(most, |fit, b| fit.min(b.room / (h * b.bpp))) / ALIGN_W * ALIGN_W
    }

    /// The bin's width for an area `w` x `h`: as few columns as [`MAX_W`] allows; or, `square`, of the bins GMEM holds (each
    /// height with the widest that fits it) the nearest to as tall as wide, while there are no more than a quarter more.
    fn choose_width(&self, w: u32, h: u32) -> u32 {
        let across = |cols: u32| w.div_ceil(cols).next_multiple_of(ALIGN_W);
        let cols = w.next_multiple_of(ALIGN_W).div_ceil(MAX_W);
        let strip = across(cols);
        let rows = self.rows_of(strip);
        if self.square == 0 || rows < ALIGN_H {
            return strip;
        }
        let most = cols * h.div_ceil(rows) * 5 / 4;
        let mut best: Option<(u32, u32)> = None;
        for bh in (ALIGN_H..=MAX_H.min(h.next_multiple_of(ALIGN_H))).step_by(ALIGN_H as usize) {
            let bw = self.width_of(bh, MAX_W.min(w.next_multiple_of(ALIGN_W)));
            if bw < ALIGN_W {
                break;
            }
            if w.div_ceil(bw) * h.div_ceil(bh) <= most && best.is_none_or(|b| squarer((bw, bh), b)) {
                best = Some((bw, bh));
            }
        }
        best.map_or(strip, |(bw, _)| across(w.div_ceil(bw)))
    }

    /// The bins over `area`, its first and last pixels (x, y, x, y), inside the window. False, and the plan as it was, where
    /// no bin fits.
    pub fn tile(&mut self, area: [u32; 4]) -> bool {
        let (x0, y0) = (area[0] / ALIGN_W * ALIGN_W, area[1] / ALIGN_H * ALIGN_H);
        let (w, h) = (area[2] + 1 - x0, area[3] + 1 - y0);
        // (a width once chosen stays: a framebuffer fetch's descriptor, already written, holds it as its pitch)
        let bin_w = if self.bin_w == 0 { self.choose_width(w, h) } else { self.bin_w };
        let fit = self.rows_of(bin_w);
        if fit < ALIGN_H {
            return false;
        }
        let rows = h.div_ceil(fit);
        *self = Plan { x0, y0, bin_w, cols: w.div_ceil(bin_w), rows, bin_h: h.div_ceil(rows).next_multiple_of(ALIGN_H), ..*self };
        true
    }

    /// GMEM, below `top`, given to the colour attachments in `touched` alone: each takes what lies after it up to the next
    /// one's base, and the others have no bin. The bases stay: the draws were encoded with them. Whether anything changed.
    pub fn share(&mut self, touched: u32, top: u32) -> bool {
        let before = self.colour;
        let mut end = if self.depth.bpp != 0 {
            self.depth.base
        } else if self.stencil.bpp != 0 {
            self.stencil.base
        } else {
            top
        };
        // (from the last back: the bases rise with the index, the depth's and the stencil's after them all)
        for (i, b) in self.colour.iter_mut().enumerate().rev().filter(|(_, b)| b.bpp != 0) {
            if touched >> i & 1 == 0 || self.unplanned >> i & 1 != 0 {
                (b.bpp, b.room) = (0, 0);
            } else {
                b.room = end.saturating_sub(b.base);
                end = b.base;
            }
        }
        before != self.colour
    }
}

/// Whether bin `a` is nearer to a square than `b`: the longer side in the shorter, compared without dividing.
fn squarer(a: (u32, u32), b: (u32, u32)) -> bool {
    let sides = |(w, h): (u32, u32)| (u64::from(w.max(h)), u64::from(w.min(h)));
    let ((al, a_s), (bl, bs)) = (sides(a), sides(b));
    al * bs < bl * a_s
}

#[cfg(test)]
mod tests {
    use super::*;

    /// One colour of 4 bytes a pixel with `room` to itself.
    fn one(room: u32, square: u32) -> Plan {
        let mut p = Plan { square, ..Plan::default() };
        p.colour[0] = Bin { base: 0, room, bpp: 4 };
        p
    }

    #[test]
    fn a_window_in_strips() {
        let mut p = one(1 << 20, 0);
        assert!(p.tile([0, 0, 1079, 2399]));
        // (two columns of 544; 1 MiB holds 480 rows of them, so five rows)
        assert_eq!((p.cols, p.rows, p.bin_w, p.bin_h), (2, 5, 544, 480));
        assert!(p.cols * p.bin_w >= 1080 && p.rows * p.bin_h >= 2400);
        // a corner of it, later: the same width
        assert!(p.tile([700, 1000, 710, 1010]));
        assert_eq!((p.x0, p.y0, p.cols, p.rows, p.bin_w), (672, 992, 1, 1, 544));
    }

    #[test]
    fn no_bin_leaves_the_plan() {
        let mut p = one(100, 1);
        let was = p;
        assert!(!p.tile([0, 0, 1079, 2399]));
        assert_eq!(p, was);
    }

    #[test]
    fn every_bin_fits_and_the_grid_covers() {
        for room in (1..200).map(|n| n * 8192) {
            for square in [0, 1] {
                for (w, h) in [(1, 1), (33, 17), (1024, 1008), (1080, 2400), (1125, 2436), (4096, 16)] {
                    let mut p = one(room, square);
                    if !p.tile([5.min(w - 1), 3.min(h - 1), w - 1, h - 1]) {
                        continue;
                    }
                    assert!(p.bin_w * p.bin_h * 4 <= room && p.bin_w <= MAX_W && p.bin_h <= MAX_H);
                    assert!(p.bin_w.is_multiple_of(ALIGN_W) && p.bin_h.is_multiple_of(ALIGN_H));
                    assert!(p.x0 + p.cols * p.bin_w >= w && p.y0 + p.rows * p.bin_h >= h);
                }
            }
        }
    }

    #[test]
    fn what_was_not_drawn_gives_its_room() {
        let mut p = one(100, 0);
        p.colour[1] = Bin { base: 100, room: 200, bpp: 8 };
        p.colour[2] = Bin { base: 300, room: 100, bpp: 4 };
        assert!(!p.share(7, 400));
        let mut q = p;
        assert!(q.share(5, 400));
        assert_eq!((q.colour[0].room, q.colour[1], q.colour[2].room), (300, Bin { base: 100, room: 0, bpp: 0 }, 100));
        q = p;
        q.depth = Bin { base: 400, room: 50, bpp: 4 };
        assert!(q.share(1, 450));
        assert_eq!(q.colour[0].room, 400);
    }
}
