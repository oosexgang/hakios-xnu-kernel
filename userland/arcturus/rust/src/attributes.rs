//! What a vertex stage is given of each vertex: its attributes, out of the buffers they lie in. `cpu/attributes.cpp` has the
//! C++, and the two answer the same bits.

use crate::exec::LANES;
use crate::ffi::{of_half, Memory};

type Row = [u32; LANES];
const ONE: u32 = 1.0f32.to_bits();

/// How a channel is written.
#[allow(missing_docs)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Number { Uint, Sint, Unorm, Snorm, Float }

/// Where an attribute is and what (attributes.hpp: `Attribute`).
#[derive(Debug)]
#[repr(C)]
pub struct Attribute<'a> {
    from: Memory<'a>,
    stride: u32,
    offset: u32,
    location: u32,
    rate: u32,
    pub(crate) number: Number,
    bits: u8,
    channels: u8,
    bgra: bool,
    per_instance: bool,
}

impl Attribute<'_> {
    /// Its number in the stage.
    pub(crate) fn location(&self) -> usize {
        self.location as usize
    }
    /// The instances that share an element, where they do and not a vertex has one each.
    pub(crate) fn rate(&self) -> Option<u32> {
        self.per_instance.then_some(self.rate)
    }
}

/// Four channels of the first `count` of the vertices whose elements `element` names: zeros where one ends past the buffer, and
/// 0, 0, 0 and 1 for channels the format has not.
pub fn fetch(f: &Attribute, element: &Row, count: u32, out: &mut [Row; 4]) {
    let channels = usize::from(f.channels).min(4);
    let whole = matches!(f.number, Number::Uint | Number::Sint);
    for (c, out) in out.iter_mut().enumerate().skip(channels) {
        *out = [if c < 3 { 0 } else if whole { 1 } else { ONE }; LANES];
    }
    let elements = &element[..(count as usize).min(LANES)];
    if f.bits == 32 {
        // (words that go as they are)
        return match channels {
            1 => words::<1>(f, 4, elements, out),
            2 => words::<2>(f, 8, elements, out),
            3 => words::<3>(f, 12, elements, out),
            _ => words::<4>(f, 16, elements, out),
        };
    }
    // (or 10, 10, 10 and 2 bits, or 11, 11 and 10, in a word)
    let bits = u32::from(f.bits);
    let bytes = if bits % 8 != 0 { 4 } else { bits / 8 * channels as u32 };
    let mut raw = [[0; LANES]; 4];
    if bytes <= 4 { words::<1>(f, bytes, elements, &mut raw) } else { words::<2>(f, bytes, elements, &mut raw) }
    for (c, out) in out.iter_mut().enumerate().take(channels) {
        let at = bits * c as u32;
        channel(f.number, bits.min(32 - at % 32), &raw[at as usize / 32 % 2], at % 32, out);
    }
    if f.bgra {
        out.swap(0, 2);
    }
}

/// The first `N` words of each element, of which `bytes` are the attribute's.
#[inline(always)]
fn words<const N: usize>(f: &Attribute, bytes: u32, elements: &[u32], out: &mut [Row; 4]) {
    let (stride, offset) = (u64::from(f.stride), u64::from(f.offset));
    for (i, &element) in elements.iter().enumerate() {
        let element: [u32; N] = f.from.element(u64::from(element) * stride + offset, bytes);
        for (out, word) in out.iter_mut().zip(element) {
            out[i % LANES] = word;
        }
    }
}

/// The `bits` from bit `at` of each word, as the shader has the number.
#[inline(always)]
fn channel(number: Number, bits: u32, raw: &Row, at: u32, out: &mut Row) {
    // (to the top of the word, and down again with the sign or without)
    let (up, down) = ((32 - bits - at) % 32, (32 - bits) % 32);
    let most = ((1u32 << ((bits - u32::from(number == Number::Snorm)) % 32)) - 1) as f32;
    for (raw, out) in raw.as_chunks::<4>().0.iter().zip(out.as_chunks_mut::<4>().0) {
        *out = match number {
            Number::Uint => raw.map(|v| v << up >> down),
            Number::Sint => raw.map(|v| ((v << up) as i32 >> down) as u32),
            Number::Unorm => raw.map(|v| ((v << up >> down) as f32 / most).to_bits()),
            Number::Snorm => raw.map(|v| {
                let v = ((v << up) as i32 >> down) as f32 / most;
                if v > -1.0 { v } else { -1.0 }.to_bits()
            }),
            // (a small one is a half with no sign and less fraction)
            Number::Float => of_half(raw.map(|v| v << up >> down << if bits < 16 { 15 - bits } else { 0 })).map(f32::to_bits),
        };
    }
}
