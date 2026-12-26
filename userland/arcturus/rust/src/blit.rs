//! A rectangle of pixels written from another: pixel for pixel, turned, scaled, or each from its samples. `cpu/blit.cpp` has
//! the C++, and the two write the same bytes.

use crate::exec::LANES;
use crate::ffi::{floor, fused, of_bytes, of_halves, to_bytes, to_halves, Blit, Way};

type Row = [u32; LANES];

/// The rows `first` up to `last` of what is written.
pub fn rows(b: &Blit, first: u32, last: u32) {
    let last = last.min(b.height);
    match b.way {
        Way::Copy => (first..last).for_each(|y| b.carry([0, y], [0, y], b.width)),
        Way::Turn | Way::Nearest => match b.bpp {
            1 => moved::<u8>(b, first, last),
            2 => moved::<u16>(b, first, last),
            4 => moved::<u32>(b, first, last),
            8 => moved::<u64>(b, first, last),
            _ => moved::<[u64; 2]>(b, first, last),
        },
        way => {
            let row = match (way, b.plain) {
                (Way::Linear, 1) => filtered::<Bytes>,
                (Way::Linear, 2) => filtered::<Halves>,
                (Way::Linear, _) => filtered_any,
                (Way::Mean, 1) => mean::<Bytes>,
                (Way::Mean, 2) => mean::<Halves>,
                _ => resolved,
            };
            (first..last).for_each(|y| row(b, y));
        }
    }
}

/// Every pixel one of the other's. A `T` is a pixel, or one of 16 bytes stands for any other size.
fn moved<T: Copy + Default>(b: &Blit, first: u32, last: u32) {
    let same = size_of::<T>() == b.bpp as usize;
    let one = |to: [u32; 2], from: [u32; 2]| if same { b.write(to[0], to[1], b.read::<T, 1>(from[0], from[1])) } else { b.carry(to, from, 1) };
    let (right, bottom) = (b.from_width.wrapping_sub(1), b.from_height.wrapping_sub(1));
    match (b.way, b.turn) {
        (Way::Turn, 5) => (first..last).for_each(|y| b.carry([0, y], [0, bottom.wrapping_sub(y)], b.width)),
        (Way::Turn, turn @ (2 | 4)) => {
            for y in first..last {
                let v = if turn == 2 { bottom.wrapping_sub(y) } else { y };
                let (eights, rest) = (b.width / 8 * 8, b.width % 8);
                for x in (0..eights).step_by(8).filter(|_| same) {
                    let mut eight: [T; 8] = b.read(right.wrapping_sub(x).wrapping_sub(7), v);
                    eight.reverse();
                    b.write(x, y, eight);
                }
                (if same { b.width - rest } else { 0 }..b.width).for_each(|x| one([x, y], [right.wrapping_sub(x), v]));
            }
        }
        (Way::Turn, turn) => {
            // (a row of what is read is a column of what is written: so many rows at once that both stay in the cache)
            const ROWS: usize = 16;
            for y in (first..last).step_by(ROWS) {
                let rows = (last - y).min(ROWS as u32);
                for x in 0..b.width {
                    let v = if turn == 1 { bottom.wrapping_sub(x) } else { x };
                    if same && rows == ROWS as u32 {
                        let from: [T; ROWS] = b.read(if turn == 1 { y } else { right.wrapping_sub(y).wrapping_sub(ROWS as u32 - 1) }, v);
                        for (k, y) in (y..last).take(ROWS).enumerate() {
                            b.write(x, y, [from[if turn == 1 { k } else { ROWS - 1 - k }]]);
                        }
                        continue;
                    }
                    (y..y + rows).for_each(|y| one([x, y], [if turn == 1 { y } else { right.wrapping_sub(y) }, v]));
                }
            }
        }
        _ => {
            // (2 * `x` + 1) * `from_width` / (2 * `width`), a step and what is left over added at each
            let (all, size) = (2 * u64::from(b.width.max(1)), u64::from(b.from_width));
            let (step, over) = (2 * size / all, 2 * size % all);
            for y in first..last {
                let v = ((2 * u64::from(y) + 1) * u64::from(b.from_height) / (2 * u64::from(b.height))) as u32;
                let (mut u, mut left) = (size / all, size % all);
                for x in 0..b.width {
                    one([x, y], [u as u32, v]);
                    (u, left) = (u + step, left + over);
                    if left >= all {
                        (u, left) = (u + 1, left - all);
                    }
                }
            }
        }
    }
}

/// The formats that are read and written here, four pixels at a time.
trait Plain {
    type Pixel: Copy + Default;
    fn floats(four: [Self::Pixel; 4]) -> [[f32; 4]; 4];
    fn pixels(channels: [[f32; 4]; 4]) -> [Self::Pixel; 4];
}
/// Four bytes, in whatever order: each is treated as the others are, and goes back where it was.
struct Bytes;
impl Plain for Bytes {
    type Pixel = u32;
    #[inline(always)]
    fn floats(four: [u32; 4]) -> [[f32; 4]; 4] {
        of_bytes(four)
    }
    #[inline(always)]
    fn pixels(channels: [[f32; 4]; 4]) -> [u32; 4] {
        to_bytes(channels)
    }
}
struct Halves;
impl Plain for Halves {
    type Pixel = u64;
    #[inline(always)]
    fn floats(four: [u64; 4]) -> [[f32; 4]; 4] {
        of_halves(four)
    }
    #[inline(always)]
    fn pixels(channels: [[f32; 4]; 4]) -> [u64; 4] {
        to_halves(channels)
    }
}
/// Four pixels at `x`, `y`, or as many as the row has yet.
#[inline(always)]
fn put<P: Plain>(b: &Blit, x: u32, y: u32, sum: [[f32; 4]; 4]) {
    let pixels = P::pixels(sum);
    if b.width - x >= 4 {
        return b.write(x, y, pixels);
    }
    (x..b.width).zip(pixels).for_each(|(x, pixel)| b.write(x, y, [pixel]));
}

/// Row `y`, every pixel the mean of its samples.
fn mean<P: Plain>(b: &Blit, y: u32) {
    let share = 1.0 / b.samples as f32;
    for x in (0..b.width).step_by(4) {
        // (past the end of a row: the last pixel again)
        let first = [0, 1, 2, 3].map(|i| (x + i).min(b.width - 1) * b.samples);
        let mut sum = [[0.0; 4]; 4];
        for k in 0..b.samples {
            let v = P::floats(first.map(|x| b.read::<P::Pixel, 1>(x + k, y)[0]));
            for (sum, v) in sum.iter_mut().zip(v) {
                *sum = [sum[0] + v[0], sum[1] + v[1], sum[2] + v[2], sum[3] + v[3]];
            }
        }
        put::<P>(b, x, y, sum.map(|sum| sum.map(|sum| sum * share)));
    }
}
/// The same of any format, or every pixel its first sample.
fn resolved(b: &Blit, y: u32) {
    let share = 1.0 / b.samples as f32;
    for x in (0..b.width).step_by(LANES) {
        let n = (b.width - x).min(LANES as u32);
        let first: Row = core::array::from_fn(|i| (x + i as u32).min(b.width - 1) * b.samples);
        let mut v = [[0; LANES]; 4];
        if b.way == Way::First {
            b.texels(&first, y, n, &mut v);
            b.put_texels(x, y, n, &v);
            continue;
        }
        let mut sum = [[0.0f32; LANES]; 4];
        for k in 0..b.samples {
            b.texels(&first.map(|x| x + k), y, n, &mut v);
            for (sum, v) in sum.iter_mut().zip(&v) {
                sum.iter_mut().zip(v).for_each(|(sum, v)| *sum += f32::from_bits(*v));
            }
        }
        b.put_texels(x, y, n, &sum.map(|sum| sum.map(|sum| (sum * share).to_bits())));
    }
}

/// Where a filtered pixel falls along a side: the two of `last` + 1 around it, and the second's share.
#[inline(always)]
fn around(x: u32, scale: f32, last: u32) -> ([u32; 2], f32) {
    let at = fused(x as f32 + 0.5, scale, -0.5);
    let whole = floor(at);
    let held = |x: i32| (x.max(0) as u32).min(last);
    ([held(whole as i32), held(whole as i32 + 1)], at - whole)
}
/// Row `y`, every pixel of the four around where it falls.
fn filtered<P: Plain>(b: &Blit, y: u32) {
    let (sx, sy) = (b.from_width as f32 / b.width as f32, b.from_height as f32 / b.height as f32);
    let (right, bottom) = (b.from_width.wrapping_sub(1), b.from_height.wrapping_sub(1));
    let (rows, below) = around(y, sy, bottom);
    for x in (0..b.width).step_by(4) {
        let at = [0, 1, 2, 3].map(|i| around((x + i).min(b.width - 1), sx, right));
        let across = at.map(|(_, share)| share);
        let mut sum = [[0.0; 4]; 4];
        for (row, down) in rows.into_iter().zip([1.0 - below, below]) {
            for (k, part) in [across.map(|x| 1.0 - x), across].into_iter().enumerate() {
                let v = P::floats(at.map(|(at, _)| b.read::<P::Pixel, 1>(at[k], row)[0]));
                for (sum, v) in sum.iter_mut().zip(v) {
                    *sum = [0, 1, 2, 3].map(|i| fused(v[i] * down, part[i], sum[i]));
                }
            }
        }
        put::<P>(b, x, y, sum);
    }
}
/// The same of any format.
fn filtered_any(b: &Blit, y: u32) {
    let (sx, sy) = (b.from_width as f32 / b.width as f32, b.from_height as f32 / b.height as f32);
    let (right, bottom) = (b.from_width.wrapping_sub(1), b.from_height.wrapping_sub(1));
    let (rows, below) = around(y, sy, bottom);
    for x in (0..b.width).step_by(LANES) {
        let n = (b.width - x).min(LANES as u32);
        let (mut at, mut across) = ([[0; LANES]; 2], [0.0; LANES]);
        for i in 0..LANES {
            ([at[0][i], at[1][i]], across[i]) = around((x + i as u32).min(b.width - 1), sx, right);
        }
        let (mut v, mut sum) = ([[0; LANES]; 4], [[0.0f32; LANES]; 4]);
        for (row, down) in rows.into_iter().zip([1.0 - below, below]) {
            for (k, at) in at.iter().enumerate() {
                b.texels(at, row, n, &mut v);
                for (sum, v) in sum.iter_mut().zip(&v) {
                    for i in 0..LANES {
                        let part = if k == 1 { across[i] } else { 1.0 - across[i] };
                        sum[i] = fused(f32::from_bits(v[i]) * down, part, sum[i]);
                    }
                }
            }
        }
        b.put_texels(x, y, n, &sum.map(|sum| sum.map(f32::to_bits)));
    }
}
