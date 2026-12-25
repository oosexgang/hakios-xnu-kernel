//! One tile of a pass, painted from the triangles that reach it: what they cover, the fragment stage over it, the tests, and
//! what is left in the attachments. `cpu/tile.cpp` has the C++, and the two leave the same bytes.

use crate::cover::{self, Block, Rect, Run, MOST_BLOCKS, MOST_SAMPLES, TILE};
use crate::depth::done;
use crate::ffi::{one_colour, spent, Draw, Item, Pass, Stage, Surface, Washes};
use crate::float::{least, most};
use crate::pixels::{self, Quads};
use crate::setup::Tri;
use crate::target;

/// Bits of [`Draw::is`] (tile.hpp).
mod bits {
    pub const DUAL: u32 = 1;
    pub const WRITES_DEPTH: u32 = 2;
    pub const WRITES_MASK: u32 = 4;
    pub const EARLY: u32 = 8;
    pub const FETCHES: u32 = 16;
    pub const PER_SAMPLE: u32 = 32;
    pub const TO_COVERAGE: u32 = 64;
    pub const ONLY_COLOURS: u32 = 128;
    pub const MOVES: u32 = 256;
    pub const WASHES: u32 = 512;
    pub const KEEPS_DEPTH: u32 = 1024;
}
/// The numbers of the pipeline that a fragment stage may ask for (cpu.hpp: `System`).
mod system {
    pub const X: usize = 6;
    pub const Y: usize = 7;
    pub const Z: usize = 8;
    pub const W: usize = 9;
    pub const FRONT: usize = 10;
    pub const SAMPLE: usize = 11;
    pub const MASK_IN: usize = 12;
    pub const POINT_X: usize = 13;
    pub const POINT_Y: usize = 14;
    pub const PRIMITIVE: usize = 15;
    pub const HELPER: usize = 16;
    pub const BARY_X: usize = 17;
    pub const BARY_Y: usize = 18;
    pub const BARY_Z: usize = 19;
}

type Cover = [u32; MOST_SAMPLES];
/// The least of a tile a triangle has to reach for a wash to be worth it, in pixels.
const LEAST_WASH: i32 = 256;

/// The quads of one tile waiting for their fragment stage, and all it works with.
struct Painter<'a, 's> {
    pass: &'a Pass<'a>,
    color: [Surface<'a>; 8],
    /// the depth and the stencil
    planes: [Surface<'a>; 2],
    /// the tile's pixels
    tile: Rect,
    stage: &'s mut Stage<'a>,
    /// what waits, a sample
    q: Quads<'a>,
    cover: Cover,
    /// where in a pixel the stage's lines are worked out, if they are of what waits
    lined: Option<[f32; 2]>,
    /// the draw's pixels so far
    shaded: u64,
    wash: Washes,
    blocks: [Block; MOST_BLOCKS],
}

/// The tile `x`, `y` of `pass`, by what `list` has for it, in order.
pub(crate) fn paint<'a>(pass: &'a Pass<'a>, x: u32, y: u32, list: &'a [Item<'a>], stage: &mut Stage<'a>) {
    let side = TILE as i32;
    let (x0, y0) = (x as i32 * side, y as i32 * side);
    let mut p = Painter {
        pass,
        color: pass.color,
        planes: [pass.depth, pass.stencil],
        tile: Rect { x0, y0, x1: x0 + side, y1: y0 + side },
        stage,
        q: Quads::NONE,
        cover: [0; MOST_SAMPLES],
        lined: None,
        shaded: 0,
        wash: Washes::none(),
        blocks: [Block { x: 0, y: 0, hit: [0; MOST_SAMPLES] }; MOST_BLOCKS],
    };
    if pass.watched {
        spent(None, 0);
    }
    let (first, hidden) = if pass.short_ways { covering(pass, &p.tile, list) } else { (0, 0) };
    let (under, over) = list.split_at(first);
    let draws = |list: &'a [Item<'a>]| list.chunk_by(|a, b| core::ptr::eq(a.draw, b.draw));
    for run in draws(under) {
        if !run[0].draw.under(hidden) {
            p.draw(run);
        }
    }
    draws(over).for_each(|run| p.draw(run));
}

impl Draw<'_> {
    fn has(&self, bit: u32) -> bool {
        self.is & bit != 0
    }
    fn reads(&self, system: usize) -> bool {
        self.systems >> system & 1 != 0
    }
    /// It leaves nothing but colours, and those of `hidden` alone.
    fn under(&self, hidden: u32) -> bool {
        self.has(bits::ONLY_COLOURS) && self.lands & !hidden == 0
    }
    /// The colours it leaves anything of.
    fn colours(&self) -> impl Iterator<Item = usize> + use<> {
        set(self.lands & 0xff)
    }
}

/// The first of the last triangles in `list` that paint this tile over, whole and opaque (a screen's picture over the last
/// one's, a window over the wallpaper), and the colours they do it to. Nobody need draw there what comes before them.
fn covering(pass: &Pass, tile: &Rect, list: &[Item]) -> (usize, u32) {
    if pass.samples != 1 {
        return (0, 0);
    }
    let all = Rect { x1: tile.x1.min(pass.width as i32), y1: tile.y1.min(pass.height as i32), ..*tile };
    // the edges that do not have the whole tile on their inner side; none where it does not reach all of it
    let open = |t: &Tri| {
        let [x0, y0, x1, y1] = t.reach;
        let reaches = t.square == 0.0 && x0 <= all.x0 && y0 <= all.y0 && x1 >= all.x1 && y1 >= all.y1;
        reaches.then(|| cover::open(t, &all))
    };
    for i in (1..list.len()).rev() {
        let (d, t) = (list[i].draw, list[i].tri);
        if d.hides == 0 {
            continue;
        }
        let first = match open(t) {
            Some(0) => i,
            Some(mine) if mine.is_power_of_two() && core::ptr::eq(list[i - 1].draw, d) => {
                // the two halves of a layer: the edge between them is one, and what is not inside it for one is for the other
                let s = list[i - 1].tri;
                let Some(other) = open(s).filter(|other| other.is_power_of_two()) else { continue };
                let (j, k) = (mine.trailing_zeros() as usize, other.trailing_zeros() as usize);
                if t.a[j] != s.a[k].wrapping_neg() || t.b[j] != s.b[k].wrapping_neg() || t.c[j] + s.c[k] < -1 {
                    continue;
                }
                i - 1
            }
            _ => continue,
        };
        // (a stage under them that reads what is there, and has to run, would read what was left out)
        let reads = |x: &Item| !x.draw.under(d.hides) && x.draw.has(bits::FETCHES);
        if first != 0 && !list[..first].iter().any(reads) {
            return (first, d.hides);
        }
    }
    (0, 0)
}

/// The lanes, four for each quad.
#[inline(always)]
fn each_quad<T: Copy + Default>(of: impl Fn(usize) -> [T; 4]) -> [T; 32] {
    let mut to = [T::default(); 32];
    to.as_chunks_mut().0.iter_mut().enumerate().for_each(|(k, to)| *to = of(k));
    to
}
/// The bits of `mask` that are set, from the lowest.
fn set(mut mask: u32) -> impl Iterator<Item = usize> {
    core::iter::from_fn(move || {
        let k = mask.trailing_zeros();
        mask &= mask.wrapping_sub(1);
        (k < 32).then_some(k as usize)
    })
}
/// The pixels of a quad that `mask` has any of, whole.
fn quads(mask: u32) -> u32 {
    let two = mask | mask >> 1 & 0x5555_5555;
    ((two | two >> 2 & 0x3333_3333) & 0x1111_1111) * 15
}
/// A bit a lane.
fn lanes(of: impl Fn(usize) -> bool) -> u32 {
    (0..32).fold(0, |bits, i| bits | u32::from(of(i)) << i)
}

impl<'a> Painter<'a, '_> {
    /// The triangles of one draw.
    fn draw(&mut self, run: &'a [Item<'a>]) {
        let d = run[0].draw;
        self.stage.take(d);
        self.wash.forget();
        let mut ran = false;
        for item in run {
            let t = item.tri;
            let r = self.within(t);
            if r.x0 >= r.x1 || r.y0 >= r.y1 {
                continue;
            }
            if t.square != 0.0 || !d.has(bits::WASHES) || !self.washed(d, t, &r, &mut ran) {
                self.triangle(d, t, &r);
            }
        }
        self.flush(d);
        if self.pass.watched {
            spent(d.name, self.shaded);
        }
        self.shaded = 0;
    }

    /// The pixels of this tile that `t` may reach.
    fn within(&self, t: &Tri) -> Rect {
        let ([x0, y0, x1, y1], tile) = (t.reach, &self.tile);
        Rect { x0: x0.max(tile.x0), y0: y0.max(tile.y0), x1: x1.min(tile.x1), y1: y1.min(tile.y1) }
    }

    /// `t` of one colour, laid over what it covers of `r`; false, and nothing done, when its colour is not one or it is too
    /// small. `ran`: the stage has, for one before.
    fn washed(&mut self, d: &'a Draw<'a>, t: &'a Tri, r: &Rect, ran: &mut bool) -> bool {
        let varyings = d.varyings.get();
        if (r.x1 - r.x0) * (r.y1 - r.y0) < LEAST_WASH || !one_colour(t, varyings) {
            return false;
        }
        self.flush(d);
        if !*ran || !varyings.is_empty() {
            self.stage.values.line = [[0.0; 32]; 2];
            self.stage.level = true;
            self.stage.of(&Quads::block(t, 0, 0));
            self.stage.run(!0, !0, true);
            *ran = true;
        }
        for k in d.colours() {
            let color = &self.stage.outputs.colours[k];
            if self.wash.get(k).is_none_or(|w| (0..4).any(|c| w.key[c] != color[c][0].to_bits())) {
                target::mix(&self.color[k], &d.blend[k], color, self.wash.fresh(k));
            }
        }
        let mut lay = |r: Rect| {
            for k in d.colours() {
                if let Some(w) = self.wash.get(k) {
                    target::wash(&mut self.color[k], w, &r);
                }
            }
        };
        let mut rows = [Run { from: 0, to: 0 }; TILE];
        let rows = &mut rows[..(r.y1 - r.y0) as usize];
        if cover::runs(t, r, rows) {
            lay(*r);
            return true;
        }
        for (y0, run) in (r.y0..).zip(rows).filter(|(_, run)| run.from < run.to) {
            lay(Rect { x0: run.from, y0, x1: run.to, y1: y0 + 1 });
        }
        true
    }

    /// The pixels of `r` that `t` covers, eight by four at a time.
    fn triangle(&mut self, d: &'a Draw<'a>, t: &'a Tri, r: &Rect) {
        let samples = self.pass.samples;
        let count = cover::blocks(t, r, samples, &mut self.blocks);
        let mut left = count;
        if self.pass.short_ways && samples == 1 {
            // a block whole: its lanes are rows of pixels. (Two blocks of one triangle share no pixel, so those cut by an edge
            // may wait for the end; what other triangles left waiting may not)
            left = 0;
            for i in 0..count {
                let b = self.blocks[i];
                if b.hit[0] != !0 {
                    self.blocks[left] = b;
                    left += 1;
                    continue;
                }
                self.flush(d);
                self.q = Quads::block(t, b.x, b.y);
                self.cover[0] = !0;
                self.flush(d);
            }
        }
        for i in 0..left {
            let b = self.blocks[i];
            self.push(d, t, &b);
        }
    }
    fn push(&mut self, d: &'a Draw<'a>, t: &'a Tri, b: &Block) {
        let any = b.hit.iter().fold(0, |any, hit| any | hit);
        for k in (0..8i32).filter(|k| any >> (4 * k) & 15 != 0) {
            let (x, y) = (b.x + (k & 3) * 2, b.y + (k >> 2) * 2);
            // (the same pixels again: what is waiting goes first, or the blend would take both against the old value)
            if (0..self.q.count).any(|i| self.q.x[i] == x && self.q.y[i] == y) {
                self.flush(d);
            }
            let n = self.q.count;
            (self.q.tri[n], self.q.x[n], self.q.y[n]) = (Some(t), x, y);
            for (cover, hit) in self.cover.iter_mut().zip(b.hit).take(self.pass.samples as usize) {
                *cover |= (hit >> (4 * k) & 15) << (4 * n);
            }
            self.q.count = n + 1;
            if self.q.count == 8 {
                self.flush(d);
            }
        }
    }

    /// The lines at a place of each pixel, where they may be from the test of the depth, or are for the stage that runs next.
    fn lines(&mut self, at: [f32; 2]) {
        if self.lined != Some(at) {
            pixels::lines(&self.q, at[0], at[1], &mut self.stage.values);
            self.lined = Some(at);
        }
    }
    fn depths(&mut self, d: &Draw, at: [f32; 2], z: &mut target::Lanes) {
        self.lines(at);
        pixels::depths(&self.q, &self.stage.values, d.low, d.high, z);
    }
    /// The depth and the stencil test of sample `s` at the lanes of `mask`: those that pass, and what is written meanwhile.
    fn test(&mut self, d: &Draw, s: u32, mask: u32, z: &target::Lanes) -> u32 {
        let mut front = 0;
        if d.tests.is & done::STENCIL != 0 {
            front = (0..8).fold(0, |front, k| if self.q.of(k).is_some_and(|t| t.front != 0) { front | 15 << (4 * k) } else { front });
        }
        target::test(&mut self.planes, &d.tests, d.has(bits::KEEPS_DEPTH), &self.q.spots(self.pass.samples, s), mask, front, z)
    }
    fn count(&self, d: &Draw, cover: &[u32]) {
        if let Some(counter) = d.counter {
            let seen: u32 = cover.iter().map(|c| c.count_ones()).sum();
            if seen != 0 {
                counter.fetch_add(seen.into(), core::sync::atomic::Ordering::Relaxed);
            }
        }
    }

    /// What waits is shaded, and nothing does.
    fn flush(&mut self, d: &'a Draw<'a>) {
        if self.q.count == 0 {
            return;
        }
        let samples = self.pass.samples as usize;
        let mut cover = self.cover;
        if d.has(bits::EARLY) {
            if d.tests.is != 0 {
                let mut z = [0.0; 32];
                for (s, cover) in cover.iter_mut().enumerate().take(samples).filter(|(_, cover)| **cover != 0) {
                    self.depths(d, cover::place(self.pass.samples, s), &mut z);
                    *cover = self.test(d, s as u32, *cover, &z);
                }
            }
            self.count(d, &cover);
        }
        if d.has(bits::PER_SAMPLE) {
            (0..samples).for_each(|s| self.shade(d, &mut cover, s, s + 1));
        } else {
            self.shade(d, &mut cover, 0, samples);
        }
        if self.q.whole {
            self.q.tri[0] = None;
        } else {
            self.q.tri = [None; 8];
        }
        (self.q.count, self.q.whole) = (0, false);
        self.lined = None;
        self.cover = [0; MOST_SAMPLES];
    }

    /// The fragment stage once over what waits, for the samples `from` up to `to`, and what it leaves written.
    fn shade(&mut self, d: &'a Draw<'a>, cover: &mut Cover, from: usize, to: usize) {
        let samples = self.pass.samples;
        let any = cover[from..to].iter().fold(0, |any, c| any | c);
        if any == 0 {
            return;
        }
        self.shaded += u64::from(any.count_ones());
        // (a stage run once a sample is at that sample)
        let at = if to - from == 1 && samples > 1 { cover::place(samples, from) } else { [0.5; 2] };
        // the quads with a pixel left run whole: their other lanes are there for the differences
        let active = quads(any);
        self.lines(at);
        // (nothing to correct for, and nobody who asks for 1 / w)
        self.stage.level = self.q.whole && self.q.tri[0].is_some_and(|t| t.level != 0) && !d.has(bits::MOVES) && !d.reads(system::W);
        if !self.stage.level {
            pixels::correct(&self.q, d.has(bits::MOVES), &mut self.stage.values);
        }
        self.stage.of(&self.q);
        if d.systems != 0 {
            self.systems(d, at, &cover[from..to], from, any);
        }
        if d.has(bits::FETCHES) {
            let there = active & self.inside();
            for (surface, out) in self.color.iter().zip(&mut self.stage.targets).filter(|(surface, _)| surface.there()) {
                target::held(surface, &self.q.spots(samples, from as u32), there, out);
            }
        }
        let live = !self.stage.run(active, any, self.q.whole);
        let out = &mut self.stage.outputs;
        for (s, cover) in cover.iter_mut().enumerate().take(to).skip(from) {
            *cover &= live;
            if d.has(bits::WRITES_MASK) {
                *cover &= lanes(|i| out.mask[i] >> s & 1 != 0);
            }
            if d.has(bits::TO_COVERAGE) {
                // (sample S is one of the round(alpha x samples) drawn; an alpha that is no number draws none)
                *cover &= lanes(|i| out.colours[0][3][i] * samples as f32 >= s as f32 + 0.5);
            }
        }
        for k in set(d.to_one & 0xff) {
            out.colours[k][3] = [1.0; 32];
        }
        if !d.has(bits::EARLY) {
            if d.tests.is != 0 {
                let mut z = [0.0; 32];
                if d.has(bits::WRITES_DEPTH) {
                    z = out.depth.map(|z| least(most(z, d.low), d.high));
                }
                for (s, cover) in cover.iter_mut().enumerate().take(to).skip(from).filter(|(_, cover)| **cover != 0) {
                    if !d.has(bits::WRITES_DEPTH) {
                        self.depths(d, cover::place(samples, s), &mut z);
                    }
                    *cover = self.test(d, s as u32, *cover, &z);
                }
            }
            self.count(d, &cover[from..to]);
        }
        let out = &self.stage.outputs;
        for k in d.colours() {
            for s in (from..to).filter(|&s| cover[s] != 0) {
                let second = d.has(bits::DUAL).then_some(&out.second);
                target::lay(&mut self.color[k], &d.blend[k], &self.q.spots(samples, s as u32), cover[s], &out.colours[k], second);
            }
        }
    }
    /// The lanes whose pixel the window has: a quad at the edge of an odd window has helpers outside it.
    fn inside(&self) -> u32 {
        let (q, w, h) = (&self.q, self.pass.width as i32, self.pass.height as i32);
        lanes(|i| i < 4 * q.count && q.x[i / 4] + (i as i32 & 1) < w && q.y[i / 4] + (i as i32 >> 1 & 1) < h)
    }
    /// The numbers of the pipeline that the stage asks for.
    fn systems(&mut self, d: &Draw, at: [f32; 2], cover: &[u32], first: usize, any: u32) {
        let mut z = [0.0; 32];
        if d.reads(system::Z) {
            self.depths(d, at, &mut z);
        }
        let q = &self.q;
        let (shares, w, to) = self.stage.parts();
        // (all 32 lanes, though those of quads that are not there are nobody's)
        let columns = each_quad(|k| {
            let x = q.x[k];
            [x, x.wrapping_add(1), x, x.wrapping_add(1)].map(|x| x as f32 + at[0])
        });
        let rows = each_quad(|k| {
            let y = q.y[k];
            [y, y, y.wrapping_add(1), y.wrapping_add(1)].map(|y| y as f32 + at[1])
        });
        let words = |lanes: &target::Lanes| lanes.map(f32::to_bits);
        let of_tri = |of: fn(&Tri) -> u32| each_quad(|k| [q.of(k).map_or(0, of); 4]);
        // where in a point's square a lane lies, from 0 to 1
        let within = |lanes: &target::Lanes, side: usize| {
            each_quad(|k| {
                let (from, square) = q.of(k).map_or((0.0, 0.0), |t| (t.origin[side], t.square));
                [0, 1, 2, 3].map(|i| if square == 0.0 { 0 } else { ((lanes[4 * k + i] - from) / square).to_bits() })
            })
        };
        let every = |of: &dyn Fn(usize) -> u32| core::array::from_fn(of);
        for n in set(d.systems as u32) {
            to[n] = match n {
                system::X => words(&columns),
                system::Y => words(&rows),
                system::Z => words(&z),
                system::W => words(w),
                system::FRONT => of_tri(|t| if t.front != 0 { !0 } else { 0 }),
                system::PRIMITIVE => of_tri(|t| t.primitive),
                system::SAMPLE => [first as u32; 32],
                system::MASK_IN => every(&|i| cover.iter().zip(first..).fold(0, |m, (c, s)| m | (c >> i & 1) << s)),
                system::HELPER => every(&|i| if any >> i & 1 != 0 { 0 } else { !0 }),
                system::POINT_X => within(&columns, 0),
                system::POINT_Y => within(&rows, 1),
                system::BARY_X => every(&|i| (1.0 - shares[0][i] - shares[1][i]).to_bits()),
                system::BARY_Y => words(&shares[0]),
                system::BARY_Z => words(&shares[1]),
                _ => continue,
            };
        }
    }
}
