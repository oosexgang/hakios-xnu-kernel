//! What a triangle, or a point's square, covers of a tile: blocks of eight by four pixels with a bit a pixel, or runs of
//! pixels. `cpu/cover.cpp` has the C++, and the two agree to the bit.

use crate::setup::Tri;

/// The steps of a pixel.
const SUB: i64 = 256;
/// A tile's sides, in pixels.
pub const TILE: usize = 64;
/// A block's: four quads of two by two a row, two rows, a lane a pixel.
const BLOCK_W: i32 = 8;
const BLOCK_H: i32 = 4;
/// The blocks of a tile.
pub const MOST_BLOCKS: usize = TILE / BLOCK_W as usize * (TILE / BLOCK_H as usize);
/// The samples of a pixel.
pub const MOST_SAMPLES: usize = 4;

/// Where in a pixel each sample lies, in sixteenths.
const ONE: [[i32; 2]; 1] = [[8, 8]];
const TWO: [[i32; 2]; 2] = [[12, 12], [4, 4]];
const FOUR: [[i32; 2]; 4] = [[6, 2], [14, 6], [2, 10], [10, 14]];

fn places(samples: u32) -> &'static [[i32; 2]] {
    match samples {
        2 => &TWO,
        4 => &FOUR,
        _ => &ONE,
    }
}
/// Where in a pixel sample `s` of `samples` lies.
pub(crate) fn place(samples: u32, s: usize) -> [f32; 2] {
    places(samples)[s].map(|at| at as f32 / 16.0)
}

/// Pixels (cover.hpp: `Rect`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Rect {
    /// the first column
    pub x0: i32,
    /// and row
    pub y0: i32,
    /// past the last column
    pub x1: i32,
    /// and row
    pub y1: i32,
}

/// Eight by four pixels (cover.hpp: `Block`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Block {
    /// its first column
    pub x: i32,
    /// and row
    pub y: i32,
    /// the lanes covered, a sample
    pub hit: [u32; MOST_SAMPLES],
}

/// Pixels of a row, none where `from` is not less (cover.hpp: `Run`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Run {
    /// the first
    pub from: i32,
    /// past the last
    pub to: i32,
}

/// The pixel of a block that each lane is.
const LANES: ([i32; 32], [i32; 32]) = {
    let (mut x, mut y) = ([0; 32], [0; 32]);
    let mut i = 0;
    while i < 32 {
        (x[i], y[i]) = ((i as i32 >> 2 & 3) * 2 + (i as i32 & 1), (i as i32 >> 4) * 2 + (i as i32 >> 1 & 1));
        i += 1;
    }
    (x, y)
};

/// A bit a lane.
fn lanes(of: impl Fn(usize) -> bool) -> u32 {
    (0..32).fold(0, |bits, i| bits | u32::from(of(i)) << i)
}

/// The lanes in the first columns of a block, and in its first rows, by how many of them.
const COLUMNS: [u32; 9] = first(&LANES.0);
const ROWS: [u32; 5] = first(&LANES.1);
const fn first<const N: usize>(of: &[i32; 32]) -> [u32; N] {
    let mut bits = [0; N];
    let mut i = 0;
    while i < 32 * N {
        if of[i % 32] < (i / 32) as i32 {
            bits[i / 32] |= 1 << (i % 32);
        }
        i += 1;
    }
    bits
}
/// Those of [`COLUMNS`] or [`ROWS`] that the block from `at` on has between `from` and `to`.
fn between<const N: usize>(bits: &[u32; N], at: i32, from: i32, to: i32) -> u32 {
    let of = |v: i32| bits[v.saturating_sub(at).clamp(0, N as i32 - 1) as usize];
    of(to) & !of(from)
}

/// (32 bits by 32 always go into 64)
fn times(a: i32, b: i32) -> i64 {
    i64::from(a) * i64::from(b)
}

/// An edge a tile's blocks have to be held to.
#[derive(Clone, Copy)]
struct Edge {
    /// what a pixel right adds, and one down
    a: i32,
    b: i32,
    /// each sample's value in the window's first pixel
    at: [i64; MOST_SAMPLES],
    /// what a lane adds, at the least and the most
    least: i64,
    most: i64,
    step: [i32; 32],
}

impl Edge {
    const NONE: Edge = Edge { a: 0, b: 0, at: [0; MOST_SAMPLES], least: 0, most: 0, step: [0; 32] };

    fn of(t: &Tri, e: usize, samples: &[[i32; 2]]) -> Edge {
        let (a, b) = (t.a[e], t.b[e]);
        let (across, down) = (times(a, BLOCK_W - 1), times(b, BLOCK_H - 1));
        let mut at = [0; MOST_SAMPLES];
        for (at, s) in at.iter_mut().zip(samples) {
            // (a whole pixel adds whole steps, so that what is below one may go first)
            *at = (times(a, s[0] * 16) + times(b, s[1] * 16) + t.c[e]) >> 8;
        }
        // (a lane is one of eight columns and four rows; a step is of 27 bits at most)
        let step = core::array::from_fn(|i| a.wrapping_mul(LANES.0[i]).wrapping_add(b.wrapping_mul(LANES.1[i])));
        Edge { a, b, at, least: across.min(0) + down.min(0), most: across.max(0) + down.max(0), step }
    }

    /// The lanes of the block from pixel `x`, `y` on whose sample `s` is on the inner side.
    fn inside(&self, s: usize, x: i32, y: i32) -> u32 {
        let v = times(self.a, x) + times(self.b, y) + self.at[s];
        if v + self.most < 0 {
            0
        } else if v + self.least >= 0 {
            !0
        } else {
            // (the block straddles the edge, so the value here is within the block's own reach: 32 bits hold it)
            let from = v as i32;
            !lanes(|i| from.wrapping_add(self.step[i]) < 0)
        }
    }
}

/// Whether any of the box from `x0`, `y0` to `x1`, `y1`, in steps, is off the inner side of edge `e`.
fn cuts(t: &Tri, e: usize, [x0, y0, x1, y1]: [i64; 4]) -> bool {
    let (a, b) = (i64::from(t.a[e]), i64::from(t.b[e]));
    a * if a < 0 { x1 } else { x0 } + b * if b < 0 { y1 } else { y0 } + t.c[e] < 0
}

/// The blocks of `r`, row by row, that `of` (a sample, a block's place in the window) finds lanes of.
fn walk(r: &Rect, samples: usize, out: &mut [Block; MOST_BLOCKS], of: impl Fn(usize, i32, i32) -> u32) -> usize {
    let mut count = 0;
    for y in (r.y0 & !(BLOCK_H - 1)..r.y1).step_by(BLOCK_H as usize) {
        let rows = between(&ROWS, y, r.y0, r.y1);
        for x in (r.x0 & !(BLOCK_W - 1)..r.x1).step_by(BLOCK_W as usize) {
            let mut b = Block { x, y, hit: [0; MOST_SAMPLES] };
            let mut any = 0;
            let within = rows & between(&COLUMNS, x, r.x0, r.x1);
            for (s, hit) in b.hit.iter_mut().enumerate().take(samples) {
                *hit = of(s, x, y) & within;
                any |= *hit;
            }
            if any != 0 {
                let Some(to) = out.get_mut(count) else { return count };
                *to = b;
                count += 1;
            }
        }
    }
    count
}

/// The blocks that `t` covers any of within `r`, which is not empty and lies in one tile, for a pass of `samples` (1, 2, 4),
/// row by row: how many.
pub fn blocks(t: &Tri, r: &Rect, samples: u32, out: &mut [Block; MOST_BLOCKS]) -> usize {
    let at = places(samples);
    if t.square != 0.0 {
        return walk(r, at.len(), out, |s, x, y| {
            let (sx, sy) = (at[s][0] as f32 / 16.0, at[s][1] as f32 / 16.0);
            lanes(|i| {
                let (px, py) = (x.wrapping_add(LANES.0[i]), y.wrapping_add(LANES.1[i]));
                let (fx, fy) = (px as f32 + sx - t.origin[0], py as f32 + sy - t.origin[1]);
                (fx >= 0.0) & (fx < t.square) & (fy >= 0.0) & (fy < t.square)
            })
        });
    }
    // (every sample of every block walked: most triangles of a layer have no edge in most tiles)
    let (low, high) = if at.len() == 1 { (128, 128) } else { (0, SUB) };
    let last = |v: i32, side: i32| i64::from((v + side - 1) & !(side - 1)) - 1;
    let reach = [
        i64::from(r.x0 & !(BLOCK_W - 1)) * SUB + low,
        i64::from(r.y0 & !(BLOCK_H - 1)) * SUB + low,
        last(r.x1, BLOCK_W) * SUB + high,
        last(r.y1, BLOCK_H) * SUB + high,
    ];
    let mut edges = [Edge::NONE; 3];
    let mut count = 0;
    for e in 0..3 {
        if cuts(t, e, reach) {
            edges[count] = Edge::of(t, e, at);
            count += 1;
        }
    }
    let edges = &edges[..count];
    walk(r, at.len(), out, |s, x, y| edges.iter().fold(!0, |hit, e| if hit == 0 { 0 } else { hit & e.inside(s, x, y) }))
}

/// The edges of the triangle `t`, a bit each, that do not have the centre of every pixel of `r` on their inner side.
pub(crate) fn open(t: &Tri, r: &Rect) -> u32 {
    let centre = |v: i32| i64::from(v) * SUB + SUB / 2;
    let reach = [centre(r.x0), centre(r.y0), centre(r.x1 - 1), centre(r.y1 - 1)];
    (0..3).fold(0, |bits, e| bits | u32::from(cuts(t, e, reach)) << e)
}

/// The pixels of each row of `r` that the triangle `t` covers, for one sample. True: it covers all of `r`, and `out` is as it
/// was.
pub fn runs(t: &Tri, r: &Rect, out: &mut [Run]) -> bool {
    let centre = |v: i32| i64::from(v) * SUB + SUB / 2;
    let reach = [centre(r.x0), centre(r.y0), centre(r.x1 - 1), centre(r.y1 - 1)];
    let cut = [0, 1, 2].map(|e| cuts(t, e, reach));
    if cut == [false; 3] {
        return true;
    }
    out.fill(Run { from: r.x0, to: r.x1 });
    for e in (0..3).filter(|&e| cut[e]) {
        // the pixels of a row with a * x + v >= 0
        let (a, b) = (i64::from(t.a[e]) * SUB, i64::from(t.b[e]) * SUB);
        let mut v = i64::from(t.a[e]) * reach[0] + i64::from(t.b[e]) * reach[1] + t.c[e];
        for row in out.iter_mut() {
            if a > 0 {
                if v < 0 {
                    row.from = row.from.max((i64::from(r.x0) + (a - 1 - v) / a).min(r.x1.into()) as i32);
                }
            } else if v < 0 {
                row.to = r.x0;
            } else if a < 0 {
                row.to = i64::from(row.to).min(i64::from(r.x0) + v / -a + 1) as i32;
            }
            v += b;
        }
    }
    false
}
