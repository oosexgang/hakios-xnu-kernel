//! What the 32 pixels that wait for a fragment stage are given by their triangles: the shares of the vertices at each, in
//! the window and with the perspective, how those change from a pixel to the next, and the depth. `cpu/pixels.cpp` has the
//! C++, and the two agree to the bit: what is multiplied and added in one step is [`fused`], and nothing else is.

use crate::float::{fused, least, most};
use crate::setup::Tri;

/// The lanes of a block.
const LANES: usize = 32;
/// Where each lies in it, and so each of a quad's four in the quad.
const PLACES: ([f32; LANES], [f32; LANES]) = {
    let (mut x, mut y) = ([0.0; LANES], [0.0; LANES]);
    let mut i = 0;
    while i < LANES {
        (x[i], y[i]) = (((i >> 2 & 3) * 2 + (i & 1)) as f32, ((i >> 4) * 2 + (i >> 1 & 1)) as f32);
        i += 1;
    }
    (x, y)
};

/// Quads of two by two pixels, four lanes each.
#[derive(Clone, Copy, Debug)]
pub struct Quads<'a> {
    /// whose they are, as many as there are; the first alone where they are `whole`
    pub tri: [Option<&'a Tri>; 8],
    /// the first pixel of each
    pub x: [i32; 8],
    /// and its row
    pub y: [i32; 8],
    /// how many there are
    pub count: usize,
    /// they are one block of one triangle, its eight in their order
    pub whole: bool,
}
impl<'a> Quads<'a> {
    /// None yet.
    pub const NONE: Quads<'static> = Quads { tri: [None; 8], x: [0; 8], y: [0; 8], count: 0, whole: false };
    /// The block at `x`, `y`, all of it in `t`.
    pub fn block(t: &'a Tri, x: i32, y: i32) -> Quads<'a> {
        let column = |k: i32| x + (k & 3) * 2;
        let row = |k: i32| y + (k >> 2) * 2;
        let all = [0, 1, 2, 3, 4, 5, 6, 7];
        Quads { tri: [Some(t), None, None, None, None, None, None, None], x: all.map(column), y: all.map(row), count: 8, whole: true }
    }
    /// The one quad `k` is of.
    #[inline(always)]
    pub(crate) fn of(&self, k: usize) -> Option<&'a Tri> {
        self.tri[if self.whole { 0 } else { k }]
    }
    /// Sample `sample` of `samples` of their pixels.
    pub(crate) fn spots(&self, samples: u32, sample: u32) -> crate::target::Spots<'_> {
        crate::target::Spots { x: &self.x, y: &self.y, whole: self.whole, samples, sample }
    }
}

/// What is made for them (pixels.hpp: `Values`).
#[derive(Clone, Debug)]
#[repr(C, align(64))]
pub struct Values {
    /// the second vertex's share and the third's, linear in the window
    pub line: [[f32; LANES]; 2],
    /// and with the perspective
    pub correct: [[f32; LANES]; 2],
    /// 1 / w
    pub w: [f32; LANES],
    /// what a pixel right adds: to the two of `correct`, then of `line`
    pub right: [[f32; LANES]; 4],
    /// and one down
    pub down: [[f32; LANES]; 4],
}

impl Quads<'_> {
    /// `of` a triangle, for a run of its lanes: a block's 32 at once, or a quad's four.
    #[inline(always)]
    fn each(&self, mut of: impl FnMut(&Tri, usize, usize)) {
        match self.tri[0] {
            Some(t) if self.whole => of(t, 0, LANES),
            _ => self.tri.iter().flatten().enumerate().for_each(|(k, t)| of(t, 4 * k, 4)),
        }
    }
}

/// [`Values::line`] at `sx`, `sy` of each pixel.
pub fn lines(q: &Quads, sx: f32, sy: f32, v: &mut Values) {
    let [l1, l2] = &mut v.line;
    q.each(|t, from, count| {
        let ([ox, oy], [ax, ay], [bx, by]) = (t.origin, t.share1, t.share2);
        // (whole numbers this small are added as floats to the bit)
        let (x, y) = (q.x[from / 4] as f32, q.y[from / 4] as f32);
        let lines = l1[from..][..count].iter_mut().zip(&mut l2[from..][..count]);
        for (((l1, l2), dx), dy) in lines.zip(&PLACES.0).zip(&PLACES.1) {
            let (x, y) = (x + dx + sx - ox, y + dy + sy - oy);
            (*l1, *l2) = (fused(ax, x, ay * y), fused(bx, x, by * y));
        }
    });
}

/// The depth at each of [`Values::line`], held to `low` and `high`.
pub fn depths(q: &Quads, v: &Values, low: f32, high: f32, z: &mut [f32; LANES]) {
    q.each(|t, from, count| {
        let [z0, z1, z2] = t.z;
        let (z1, z2) = (z1 - z0, z2 - z0);
        let lines = v.line[0][from..][..count].iter().zip(&v.line[1][from..][..count]);
        for (z, (l1, l2)) in z[from..][..count].iter_mut().zip(lines) {
            *z = least(most(fused(z2, *l2, fused(z1, *l1, z0)), low), high);
        }
    });
}

/// [`Values::correct`] and [`Values::w`], and with `moves` [`Values::right`] and [`Values::down`], from [`Values::line`].
pub fn correct(q: &Quads, moves: bool, v: &mut Values) {
    let Values { line: [l1, l2], correct: [c1, c2], w, right, down } = v;
    q.each(|t, from, count| {
        let [w0, t1, t2] = t.w;
        let (w1, w2) = (t1 - w0, t2 - w0);
        let (l1, l2, w) = (&l1[from..][..count], &l2[from..][..count], &mut w[from..][..count]);
        let (c1, c2) = (&mut c1[from..][..count], &mut c2[from..][..count]);
        for ((w, l1), l2) in w.iter_mut().zip(l1).zip(l2) {
            *w = fused(w2, *l2, fused(w1, *l1, w0));
        }
        let level = t.level != 0;
        for (c, l, of) in [(&mut *c1, l1, t1), (&mut *c2, l2, t2)] {
            if level {
                c.copy_from_slice(l);
            } else {
                c.iter_mut().zip(l).zip(&*w).for_each(|((c, l), w)| *c = l * of / w);
            }
        }
        if !moves {
            return;
        }
        for (way, out) in [&mut *right, &mut *down].into_iter().enumerate() {
            let (a, b) = (t.share1[way], t.share2[way]);
            let by = fused(w1, a, w2 * b);
            let [o1, o2, o3, o4] = out;
            o3[from..][..count].fill(a);
            o4[from..][..count].fill(b);
            for (o, c, a, of) in [(o1, &*c1, a, t1), (o2, &*c2, b, t2)] {
                let o = &mut o[from..][..count];
                if level {
                    o.fill(a);
                } else {
                    o.iter_mut().zip(c).zip(&*w).for_each(|((o, c), w)| *o = fused(-c, by, a * of) / w);
                }
            }
        }
    });
}
