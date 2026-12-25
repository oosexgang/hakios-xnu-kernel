//! A block's 32 colours laid on what a target holds, as an attachment's blend has it. `cpu/blend.cpp` has the C++, and the
//! two agree to the bit: what is multiplied and added in one step is [`fused`], and nothing else is.

use crate::float::{fused, least, most, of_byte, to_byte};

/// Bits of [`How::is`].
pub mod blends {
    #![allow(missing_docs)] // (the header has them)
    pub const ON: u32 = 1;
    pub const LONG: u32 = 2;
}

/// An attachment's blend (blend.hpp: `How`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct How {
    /// [`blends`]
    pub is: u32,
    /// those written: R 1, G 2, B 4, A 8
    pub channels: u32,
    /// the numbers the target's format holds: 1 of 0 to 1, 2 of -1 to 1, 0 floats
    pub range: u32,
    /// MTLBlendOperations: of the colour, of the alpha
    pub ops: [u32; 2],
    /// MTLBlendFactors: the source's and the target's of the colour, then of the alpha
    pub factors: [[u32; 2]; 2],
    /// the encoder's blend colour
    pub constant: [f32; 4],
}

/// A channel of a block.
pub type Lanes = [f32; 32];

/// Each lane of three.
fn each(a: &Lanes, b: &Lanes, c: &Lanes, of: impl Fn(f32, f32, f32) -> f32) -> Lanes {
    let mut out = [0.0; 32];
    for (((out, a), b), c) in out.iter_mut().zip(a).zip(b).zip(c) {
        *out = of(*a, *b, *c);
    }
    out
}
fn less(v: &Lanes) -> Lanes {
    v.map(|v| 1.0 - v)
}

/// The factor `f` for channel `c`.
fn factor(f: u32, c: usize, constant: &[f32; 4], src: &[Lanes; 4], dst: &[Lanes; 4], second: &[Lanes; 4]) -> Lanes {
    match f {
        0 => [0.0; 32],
        2 => src[c],
        3 => less(&src[c]),
        4 => src[3],
        5 => less(&src[3]),
        6 => dst[c],
        7 => less(&dst[c]),
        8 => dst[3],
        9 => less(&dst[3]),
        10 if c != 3 => each(&src[3], &dst[3], &dst[3], |s, d, _| least(s, 1.0 - d)),
        11 => [constant[c]; 32],
        12 => [1.0 - constant[c]; 32],
        13 => [constant[3]; 32],
        14 => [1.0 - constant[3]; 32],
        15 => second[c],
        16 => less(&second[c]),
        17 => second[3],
        18 => less(&second[3]),
        _ => [1.0; 32],
    }
}

/// `color`, and the stage's `second`, laid on `dst` into `out`: all four channels.
pub fn colours(h: &How, color: &[Lanes; 4], second: Option<&[Lanes; 4]>, dst: &[Lanes; 4], out: &mut [Lanes; 4]) {
    // (a format of 0 to 1, or -1 to 1, holds what goes into the blend to that, not its result alone)
    let held = |v: &[Lanes; 4]| match h.range {
        0 => *v,
        range => {
            let low = if range == 1 { 0.0 } else { -1.0 };
            v.map(|v| v.map(|v| least(most(v, low), 1.0)))
        }
    };
    let src = held(color);
    let over = |[s, d]: [u32; 2]| (s == 1 || s == 4) && d == 5;
    if h.ops == [0, 0] && over(h.factors[0]) && over(h.factors[1]) && h.is & blends::LONG == 0 {
        // source over, the colour multiplied by its alpha already or here: what nearly every layer of a screen is
        let rest = less(&src[3]);
        for (c, out) in out.iter_mut().enumerate() {
            let lanes = out.iter_mut().zip(&src[c]).zip(&dst[c]).zip(&rest);
            if h.factors[usize::from(c == 3)][0] == 1 {
                lanes.for_each(|(((out, s), d), rest)| *out = s + d * rest);
            } else {
                lanes.zip(&src[3]).for_each(|((((out, s), d), rest), a)| *out = fused(*s, *a, d * rest));
            }
        }
        return;
    }
    let second = second.map_or([[0.0; 32]; 4], held);
    for (c, out) in out.iter_mut().enumerate() {
        let part = usize::from(c == 3);
        let (s, d, [fs, fd]) = (&src[c], &dst[c], h.factors[part]);
        match h.ops[part] {
            3 => {
                *out = each(s, d, d, |s, d, _| least(s, d));
                continue;
            }
            op if op > 3 => {
                *out = each(s, d, d, |s, d, _| most(s, d));
                continue;
            }
            _ => {}
        }
        let fs = factor(fs, c, &h.constant, &src, dst, &second);
        let fd = factor(fd, c, &h.constant, &src, dst, &second);
        let under = each(d, &fd, &fd, |d, f, _| d * f);
        *out = match h.ops[part] {
            0 => each(s, &fs, &under, fused),
            1 => each(s, &fs, &under, |s, f, under| s * f - under),
            _ => each(s, &fs, &under, |s, f, under| under - s * f),
        };
    }
}

/// [`colours`] for 32 texels of RGBA8Unorm, or BGRA8Unorm, held as words; where there is no blend they are laid down as they
/// are. A channel that is not written stays.
pub fn words(h: &How, bgra: bool, color: &[Lanes; 4], second: Option<&[Lanes; 4]>, raw: &mut [u32; 32]) {
    let shifts = if bgra { [16, 8, 0, 24] } else { [0, 8, 16, 24] };
    let mut laid = [[0.0; 32]; 4];
    let color = if h.is & blends::ON != 0 {
        let mut dst = [[0.0; 32]; 4];
        for (dst, shift) in dst.iter_mut().zip(shifts) {
            for (dst, raw) in dst.iter_mut().zip(raw.iter()) {
                *dst = of_byte(raw >> shift & 0xff);
            }
        }
        colours(h, color, second, &dst, &mut laid);
        &laid
    } else {
        color
    };
    if h.channels & 15 == 15 {
        let [r, g, b, a] = color;
        let [first, third] = [shifts[0], shifts[2]];
        for ((((raw, r), g), b), a) in raw.iter_mut().zip(r).zip(g).zip(b).zip(a) {
            *raw = to_byte(*r) << first | to_byte(*g) << 8 | to_byte(*b) << third | to_byte(*a) << 24;
        }
        return;
    }
    let written = |c: usize| h.channels >> c & 1 != 0;
    let keep = (0..4).fold(0, |keep, c| if written(c) { keep } else { keep | 0xff << shifts[c] });
    for raw in raw.iter_mut() {
        *raw &= keep;
    }
    for c in (0..4).filter(|&c| written(c)) {
        for (raw, f) in raw.iter_mut().zip(&color[c]) {
            *raw |= to_byte(*f) << shifts[c];
        }
    }
}
