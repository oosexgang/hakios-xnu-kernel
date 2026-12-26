//! How a pass's bins lie in GMEM, the memory inside the GPU: the bins' size and the grid over the part of the window the
//! draws reach, each attachment's first share of GMEM, and GMEM given again among those that were drawn into. Which passes
//! can be drawn so stays in `adreno/render_gmem.cpp` (`gmemPlan`).

/// The colour attachments a pass can have.
pub const COLOURS: usize = 8;

const ALIGN_W: u32 = 32;
const ALIGN_H: u32 = 16;
const MAX_W: u32 = 1024;
const MAX_H: u32 = 1008;
/// Bins of whole granules fit a share that begins on this, whatever their shape.
const SHARE: u32 = 0x4000;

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

    /// GMEM, `top` bytes of it, shared by bytes a pixel among all there are but the unplanned: the colours in order, then the
    /// depth, then the stencil. Each begins on [`SHARE`]; an unplanned one keeps what base and room it had.
    pub fn first_shares(&mut self, top: u32) {
        let bytes = self.bins().map(|b| b.bpp).sum::<u32>().max(1);
        let start = |before: u32| (u64::from(top) * u64::from(before) / u64::from(bytes)) as u32 / SHARE * SHARE;
        let unplanned = self.unplanned;
        let colours = self.colour.iter_mut().enumerate().filter(|(i, _)| unplanned >> i & 1 == 0).map(|(_, b)| b);
        let mut before = 0;
        for b in colours.chain([&mut self.depth, &mut self.stencil]).filter(|b| b.bpp != 0) {
            b.base = start(before);
            before += b.bpp;
            b.room = start(before) - b.base;
        }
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

/// Where a draw can be seen: its viewport and its scissor (x, y, width, height; a scissor of width 0 is none) in a window.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Seen {
    pub viewport: [f64; 4],
    pub scissor: [u32; 4],
    pub window: [u32; 2],
}

impl Seen {
    /// The pixels it can touch, the first and the last (x, y, x, y); none for a draw that is refused for them.
    #[must_use]
    pub fn area(&self) -> Option<[u32; 4]> {
        let ([x0, x1], [y0, y1]) = (self.along(0)?, self.along(1)?);
        Some([x0, y0, x1, y1])
    }

    /// The first and the last pixel in one direction.
    fn along(&self, i: usize) -> Option<[u32; 2]> {
        let (from, size, window) = (self.viewport[i], self.viewport[i + 2], self.window[i]);
        let to = from + size;
        if window == 0 || !from.is_finite() || !size.is_finite() || size <= 0.0 || from >= f64::from(window) || to <= 0.0 {
            return None;
        }
        // (a cast cuts off what is past the point, and is 0 below 0; the last pixel is the one `to` lies in or ends)
        let whole = to as u32;
        let end = whole.saturating_add(u32::from(f64::from(whole) < to)).min(window);
        let (first, last) = (from as u32, end - 1);
        let (at, count) = (self.scissor[i], self.scissor[i + 2]);
        let [first, last] = if self.scissor[2] == 0 {
            [first, last]
        } else if count == 0 || u64::from(at) + u64::from(count) > u64::from(window) {
            return None;
        } else {
            [first.max(at), last.min(at + count - 1)]
        };
        (first <= last).then_some([first, last])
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
    fn a_draw_is_seen_in_its_viewport_and_scissor() {
        let seen = |viewport, scissor| Seen { viewport, scissor, window: [100, 50] }.area();
        assert_eq!(seen([0.0, 0.0, 100.0, 50.0], [0; 4]), Some([0, 0, 99, 49]));
        assert_eq!(seen([-3.5, 1.5, 10.0, 1.0], [0; 4]), Some([0, 1, 6, 2]));
        assert_eq!(seen([-1e300, 0.0, 1.5e300, 1e308], [90, 3, 10, 4]), Some([90, 3, 99, 6]));
        assert_eq!(seen([0.0, 0.0, 10.0, 10.0], [10, 0, 5, 5]), None); // (beside each other)
        assert_eq!(seen([0.0, 0.0, 10.0, 10.0], [96, 0, 5, 5]), None); // (a scissor out of the window)
        assert_eq!(Seen { viewport: [-1.0, 0.0, 5.0, 5.0], scissor: [0; 4], window: [0, 5] }.area(), None);
        assert_eq!((seen([0.0, 0.0, f64::NAN, 1.0], [0; 4]), seen([100.0, 0.0, 1.0, 1.0], [0; 4]), seen([-1.0, 0.0, 1.0, 1.0], [0; 4])), (None, None, None));
    }

    #[test]
    fn the_first_shares_are_by_bytes() {
        let mut p = one(0, 0);
        p.colour[1].bpp = 8; // (unplanned)
        p.colour[2].bpp = 8;
        p.depth.bpp = 4;
        p.unplanned = 2;
        p.first_shares(1 << 20);
        assert_eq!((p.colour[0].base, p.colour[0].room, p.colour[2].base, p.colour[2].room), (0, 1 << 18, 1 << 18, 1 << 19));
        assert_eq!((p.depth.base, p.depth.room, p.colour[1].room, p.stencil), (3 << 18, 1 << 18, 0, Bin::default()));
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
