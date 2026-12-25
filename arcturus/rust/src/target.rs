//! What a pass draws into, a batch of pixels at a time: colours laid on what is there, the depth and stencil tests against it,
//! what a stage reads back. `cpu/target.cpp` has the C++, and the two leave the same bytes.

use crate::blend::{self, blends, How};
use crate::cover::Rect;
use crate::depth::{self, done, Tests};
use crate::ffi::{decode_words, encode_one, encode_words, of_halves, through, to_halves, Surface};

/// A channel of a batch, and four of them.
pub type Lanes = blend::Lanes;
/// Red, green, blue, alpha.
pub type Colour = [Lanes; 4];

const ALL: u32 = !0;
// (core/texture.hpp: `PixelFormat`)
const R32_FLOAT: u32 = 55;
const RGBA16_FLOAT: u32 = 115;

/// The pixels of a batch: quads of two by two, and which sample of each is meant.
#[derive(Clone, Copy, Debug)]
pub struct Spots<'a> {
    /// the first pixel of each quad
    pub x: &'a [i32; 8],
    /// and its row
    pub y: &'a [i32; 8],
    /// they are a block of eight by four, in their order
    pub whole: bool,
    /// how many samples a pixel has
    pub samples: u32,
    /// the one of now
    pub sample: u32,
}
impl Spots<'_> {
    /// Where lane `i` is.
    #[inline(always)]
    pub(crate) fn lane(&self, i: usize) -> [i32; 2] {
        [self.x[i / 4 % 8].wrapping_add((i & 1) as i32), self.y[i / 4 % 8].wrapping_add((i >> 1 & 1) as i32)]
    }
    /// The lanes of `mask` are rows of pixels.
    fn rows(&self, mask: u32) -> bool {
        self.whole && self.samples == 1 && mask == ALL
    }
}

/// The pixel of a block that a lane is: quads of two by two, four a row.
#[inline(always)]
fn lanes<T: Copy>(rows: &[[T; 8]; 4]) -> [T; 32] {
    core::array::from_fn(|i| rows[i >> 4 << 1 | i >> 1 & 1][(i >> 2 & 3) << 1 | i & 1])
}
#[inline(always)]
fn rows<T: Copy>(lanes: &[T; 32]) -> [[T; 8]; 4] {
    core::array::from_fn(|y| core::array::from_fn(|x| lanes[y >> 1 << 4 | x >> 1 << 2 | (y & 1) << 1 | x & 1]))
}
fn each(mask: u32) -> impl Iterator<Item = usize> {
    (0..32).filter(move |i| mask >> i & 1 != 0)
}

/// What the lanes of `mask` have there, 0 in the others.
#[inline(always)]
fn read<T: Copy + Default>(t: &Surface, q: &Spots, mask: u32) -> [T; 32] {
    if q.rows(mask) {
        return t.block(q.x[0], q.y[0]).map_or([T::default(); 32], |rows| lanes(&rows));
    }
    let mut to = [T::default(); 32];
    each(mask).for_each(|i| to[i] = t.get(q.lane(i), q.samples, q.sample));
    to
}
#[inline(always)]
fn write<T: Copy>(t: &mut Surface, q: &Spots, mask: u32, v: &[T; 32]) {
    if q.rows(mask) {
        return t.put_block(q.x[0], q.y[0], &rows(v));
    }
    each(mask).for_each(|i| t.put(q.lane(i), q.samples, q.sample, v[i]));
}

/// `color`, and the stage's `second`, laid by `h` into the lanes of `mask`.
pub fn lay(t: &mut Surface, h: &How, q: &Spots, mask: u32, color: &Colour, second: Option<&Colour>) {
    let (blended, all) = (h.is & blends::ON != 0, h.channels & 15 == 15);
    match (t.bytes, t.format) {
        (1 | 2, _) => {
            let mut raw: [u32; 32] = if blended || !all { read(t, q, mask) } else { [0; 32] };
            blend::words(h, t.bytes == 2, color, second, &mut raw);
            write(t, q, mask, &raw);
        }
        (_, RGBA16_FLOAT) => {
            let was: [u64; 32] = if blended || !all { read(t, q, mask) } else { [0; 32] };
            let mut laid = [[0.0; 32]; 4];
            let color = if blended {
                blend::colours(h, color, second, &halves(&was), &mut laid);
                &laid
            } else {
                color
            };
            let written = (0..4).fold(0, |bits, c| if h.channels >> c & 1 != 0 { bits | 0xffff << (16 * c) } else { bits });
            let mut now = [0; 32];
            for (k, now) in now.as_chunks_mut::<4>().0.iter_mut().enumerate() {
                *now = to_halves([0, 1, 2, 3].map(|c| [color[c][4 * k], color[c][4 * k + 1], color[c][4 * k + 2], color[c][4 * k + 3]]));
            }
            if !all {
                now.iter_mut().zip(was).for_each(|(now, was)| *now = *now & written | was & !written);
            }
            write(t, q, mask, &now);
        }
        (_, R32_FLOAT) if !blended => {
            if h.channels & 1 != 0 {
                write(t, q, mask, &color[0]);
            }
        }
        _ => {
            let at = t.places(q, mask);
            if !blended {
                return t.put_texels(&at, h.channels, color);
            }
            let (mut there, mut laid) = ([[0.0; 32]; 4], [[0.0; 32]; 4]);
            t.texels(&at, &mut there);
            blend::colours(h, color, second, &there, &mut laid);
            t.put_texels(&at, h.channels, &laid);
        }
    }
}
fn halves(raw: &[u64; 32]) -> Colour {
    let mut out = [[0.0; 32]; 4];
    for (k, four) in raw.as_chunks::<4>().0.iter().enumerate() {
        for (out, of) in out.iter_mut().zip(of_halves(*four)) {
            out[4 * k..4 * k + 4].copy_from_slice(&of);
        }
    }
    out
}

/// What the lanes of `mask` have there, as the format's channels.
pub fn held(t: &Surface, q: &Spots, mask: u32, out: &mut Colour) {
    if t.format == RGBA16_FLOAT {
        *out = halves(&read(t, q, mask));
    } else {
        t.texels(&t.places(q, mask), out);
    }
}

/// The depth and the stencil test, as `asked`, of the depths `z` against what `at` hold: the lanes of `mask` that pass, `front`
/// being those that face the eye. With `writes` those leave their depth.
pub fn test(at: &mut [Surface; 2], asked: &Tests, writes: bool, q: &Spots, mask: u32, front: u32, z: &Lanes) -> u32 {
    let [deep, stencil] = at;
    let (tests, stencils) = (asked.is & done::DEPTH != 0, asked.is & done::STENCIL != 0);
    // (a block whole is read and written whole, whatever its lanes)
    let lanes = if q.whole && q.samples == 1 { ALL } else { mask };
    let was: Lanes = if tests { read(deep, q, lanes) } else { [0.0; 32] };
    let there: [u8; 32] = if stencils { read(stencil, q, lanes) } else { [0; 32] };
    let mut now = there;
    let pass = depth::run(asked, mask, front, z, &was, &mut now);
    if stencils && now != there {
        write(stencil, q, lanes, &now);
    }
    if tests && writes && pass != 0 {
        if pass == ALL {
            write(deep, q, ALL, z);
        } else if lanes == ALL {
            write(deep, q, ALL, &core::array::from_fn(|i| if pass >> i & 1 != 0 { z[i] } else { was[i] }));
        } else {
            write(deep, q, pass, z);
        }
    }
    pass
}

/// What one colour does to a pixel of a target, whatever pixel it is (target.hpp: `Wash`).
#[derive(Clone, Debug)]
#[repr(C)]
pub struct Wash {
    /// it is
    pub made: bool,
    /// one value, whatever was there
    pub fills: bool,
    /// the colour it was made of
    pub key: [u32; 4],
    /// that value
    pub value: [u8; 16],
    /// or what each byte of a pixel becomes
    pub to: [[u8; 256]; 4],
}

impl Wash {
    /// None yet.
    pub const NONE: Wash = Wash { made: false, fills: false, key: [0; 4], value: [0; 16], to: [[0; 256]; 4] };
}

/// The wash that `color` is, every lane of it the same.
pub fn mix(t: &Surface, h: &How, color: &Colour, w: &mut Wash) {
    w.key = [0, 1, 2, 3].map(|c| color[c][0].to_bits());
    (w.made, w.fills) = (true, true);
    let blended = h.is & blends::ON != 0;
    if !blended && h.channels == 15 {
        w.value = encode_one(t.format, color);
        return;
    }
    let mut first = 0;
    for from in (0..256).step_by(32) {
        let mut words: [u32; 32] = core::array::from_fn(|i| (from + i) as u32 * 0x0101_0101);
        if matches!(t.bytes, 1 | 2) {
            blend::words(h, t.bytes == 2, color, None, &mut words);
        } else {
            let mut laid = *color;
            if blended {
                let mut there = [[0.0; 32]; 4];
                decode_words(t.format, &words, &mut there);
                blend::colours(h, color, None, &there, &mut laid);
            }
            encode_words(t.format, h.channels, &laid, &mut words);
        }
        if from == 0 {
            first = words[0];
        }
        for (i, word) in words.into_iter().enumerate() {
            w.to.iter_mut().zip(word.to_le_bytes()).for_each(|(to, byte)| to[from + i] = byte);
            w.fills &= word == first;
        }
    }
    w.value[..4].copy_from_slice(&first.to_le_bytes());
}

/// `w` over the pixels of `r`.
pub fn wash(t: &mut Surface, w: &Wash, r: &Rect) {
    let bpp = t.bpp as usize;
    for y in r.y0..r.y1 {
        let row = t.row(r.x0, r.x1, y);
        match (w.fills, bpp) {
            (false, _) => through(&w.to, row),
            (true, 4) => row.as_chunks_mut::<4>().0.fill([w.value[0], w.value[1], w.value[2], w.value[3]]),
            (true, 1..=16) => row.chunks_exact_mut(bpp).for_each(|pixel| pixel.copy_from_slice(&w.value[..bpp])),
            _ => {}
        }
    }
}
