//! What a texture and a sampler are to an A6xx, as the words its tables hold. `adreno/descriptors.cpp` has the C++ and where
//! in Mesa each word is from; which numbers a texture has is `core/texture.cpp`'s.

use crate::packets::{hi, lo, when};

/// Bits of [`View::is`] (descriptors.hpp has what each is).
pub mod views {
    #![allow(missing_docs)]
    pub const ALPHA: u32 = 1;
    pub const SRGB: u32 = 2;
    pub const DEPTH: u32 = 4;
    pub const COMPRESSED: u32 = 8;
    pub const TWO_PLANE: u32 = 16;
}

/// Metal's types of texture that are not told by the others' rule.
mod types {
    pub const D1: u32 = 0;
    pub const D1_ARRAY: u32 = 1;
    pub const D2_ARRAY: u32 = 3;
    pub const CUBE: u32 = 5;
    pub const CUBE_ARRAY: u32 = 6;
    pub const D3: u32 = 7;
}

/// A texture as a shader is to see it (descriptors.hpp: `View`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct View {
    /// its first texel's address
    pub address: u64,
    /// the bytes from one layer, face or slice to the next
    pub slice: u64,
    /// the bytes of all the levels, 0 where there is one
    pub bytes: u64,
    /// the address of the flags, or of the second plane
    pub second: u64,
    /// the texels across
    pub width: u32,
    /// and down
    pub height: u32,
    /// the layers, faces or slices
    pub depth: u32,
    /// a row's bytes
    pub pitch: u32,
    /// log2 of what a level's pitch is a multiple of, in 64s
    pub pitch_align: u32,
    /// the GPU's number of the format
    pub format: u32,
    /// the order of its components
    pub swap: u32,
    /// the levels
    pub levels: u32,
    /// the samples of a texel
    pub samples: u32,
    /// Metal's type
    pub kind: u32,
    /// a row's bytes in what is at `second`
    pub second_pitch: u32,
    /// the bytes of the flags' one layer
    pub second_layer: u32,
    /// log2 of a compressed block's width
    pub block_log_w: u32,
    /// and height
    pub block_log_h: u32,
    /// what each component reads: zero, one, red, green, blue, alpha
    pub swizzle: [u8; 4],
    /// of [`views`]
    pub is: u32,
}

/// A sampler by the numbers of Metal's enums (descriptors.hpp: `Sampling`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Sampling {
    /// nearest, linear, bicubic
    pub min: u32,
    /// the same
    pub mag: u32,
    /// none, nearest, linear
    pub mip: u32,
    /// what is past the edges, along each axis
    pub wrap: [u32; 3],
    /// 1 to 16
    pub anisotropy: u32,
    /// a comparison, 0 for none
    pub compare: u32,
    /// the border's colour
    pub border: u32,
    /// not 0: coordinates in pixels
    pub pixels: u32,
    /// the least level of detail
    pub lod_min: f32,
    /// and the greatest
    pub lod_max: f32,
}

// TEX_CONST, by the word each field is in
const TILED: u32 = 3; // 0: TILE6_3
const SRGB: u32 = 1 << 2;
const SWIZZLE: u32 = 4;
const LEVELS: u32 = 16;
const SAMPLES: u32 = 20;
const FORMAT: u32 = 22;
const SWAP: u32 = 30;
const MIN_LAYER: u32 = 23; // 3
const TILE_ALL: u32 = 1 << 27;
const FLAGGED: u32 = 1 << 28;

/// TEX_CONST_2.TYPE
#[derive(Clone, Copy)]
enum Type {
    D1 = 0,
    D2 = 1,
    Cube = 2,
    D3 = 3,
}

/// The two swizzles of a component that are no component's.
const ZERO: u32 = 4;
const ONE: u32 = 5;

/// A layer of one level: its rows to a multiple of 4, whole pages.
fn layer(height: u32, pitch: u32) -> u64 {
    (u64::from(height).next_multiple_of(4) * u64::from(pitch)).next_multiple_of(4096)
}

/// ARRAY_PITCH: whole pages.
const fn pages(bytes: u64) -> u32 {
    lo(bytes) >> 12
}

/// What both kinds of view start from: the format with its components, the size, the address.
fn words(v: &View, kind: Type, height: u32, pitch: u32, depth: u32, layer: u32, swizzle: [u8; 4]) -> [u32; 16] {
    let reads = [0, 1, 2, if v.is & views::ALPHA != 0 { 3 } else { ONE }];
    let component = |s: u8| match s {
        0 => ZERO,
        1 => ONE,
        s => reads[usize::from(s - 2) & 3],
    };
    let components = swizzle.iter().rev().fold(0, |all, &s| all << 3 | component(s));
    let mut d = [0; 16];
    d[0] = when(v.is & views::SRGB != 0, SRGB) | components << SWIZZLE | (v.format & 0xff) << FORMAT | v.swap << SWAP;
    d[1] = v.width & 0x7fff | (height & 0x7fff) << 15;
    d[2] = (pitch & 0x3f_ffff) << 7 | (kind as u32) << 29;
    d[3] = layer;
    d[4] = lo(v.address);
    d[5] = hi(v.address) & 0x1_ffff | (depth & 0x1fff) << 17;
    d
}

/// The words of `v` for a shader that samples it.
pub fn sampled(v: &View) -> [u32; 16] {
    let is = |bit: u32| v.is & bit != 0;
    let slice = pages(v.slice);
    let (kind, depth, layer) = match v.kind {
        types::D1 => (Type::D1, 1, None),
        types::D1_ARRAY => (Type::D1, v.depth, Some(slice)),
        types::D2_ARRAY => (Type::D2, v.depth, Some(slice)),
        types::CUBE | types::CUBE_ARRAY => (Type::Cube, v.depth / 6, Some(slice)),
        types::D3 => (Type::D3, v.depth, Some(slice | (slice & 0xf) << MIN_LAYER)),
        _ => (Type::D2, 1, None),
    };
    let layer = layer.unwrap_or_else(|| pages(if v.bytes != 0 { v.bytes } else { self::layer(v.height, v.pitch) }));
    let mut d = words(v, kind, v.height, v.pitch, depth, layer, v.swizzle);
    let samples = match v.samples {
        0 | 1 => 0,
        4 => 2,
        _ => 1,
    };
    d[0] |= samples << SAMPLES;
    d[2] |= v.pitch_align & 0xf;
    if !is(views::DEPTH) {
        d[0] |= (v.levels.wrapping_sub(1) & 0xf) << LEVELS;
    }
    if is(views::COMPRESSED) {
        // (tiled, the components are in one order whatever the format)
        d[0] = d[0] & !(3 << SWAP) | TILED;
        d[3] |= TILE_ALL | FLAGGED;
        d[9] = v.second_layer >> 6 & 0x1_ffff;
        d[10] = v.second_pitch >> 6 & 0x7f | v.block_log_w << 8 & 0xf00 | v.block_log_h << 12 & 0xf000;
    }
    if is(views::DEPTH) {
        d[0] |= TILED;
        d[3] |= TILE_ALL;
    }
    if is(views::TWO_PLANE) {
        d[6] = v.second_pitch << 8;
    }
    if is(views::COMPRESSED | views::TWO_PLANE) {
        [d[7], d[8]] = [lo(v.second), hi(v.second)];
    }
    d
}

/// The words of `v` for a shader that stores into it: a level alone, by its format's own components.
pub fn stored(v: &View) -> [u32; 16] {
    let slice = pages(v.slice);
    let flat = |height, pitch| pages(layer(height, pitch));
    let (kind, height, pitch, depth, layer) = match v.kind {
        types::D1 => (Type::D1, v.height, v.pitch, 1, flat(v.height, v.pitch)),
        // (stored into by x and the layer: rows a slice apart)
        types::D1_ARRAY => (Type::D2, v.depth, lo(v.slice), 1, flat(v.depth, lo(v.slice))),
        // (a cube as its six faces)
        types::D2_ARRAY | types::CUBE => (Type::D2, v.height, v.pitch, v.depth, slice),
        types::D3 => (Type::D3, v.height, v.pitch, v.depth, slice | (slice & 0xf) << MIN_LAYER),
        _ => (Type::D2, v.height, v.pitch, 1, flat(v.height, v.pitch)),
    };
    words(v, kind, height, pitch, depth, layer, [2, 3, 4, 5])
}

/// A level of detail in 256ths, as many as 12 bits hold; none for what is no number.
fn lod(level: f32) -> u32 {
    ((f64::from(level) * 256.0) as u32).min(0xfff)
}

/// The words of `s`.
pub fn sampler(s: &Sampling) -> [u32; 4] {
    const NEAREST: u32 = 0;
    const LINEAR: u32 = 1;
    const ANISOTROPIC: u32 = 2;
    const CUBIC: u32 = 3;
    const BORDER: u32 = 5;
    // log2 of half the count, plus one
    let anisotropy = 32 - (s.anisotropy >> 1).min(8).leading_zeros();
    let filter = |metal: u32| match metal {
        1 if anisotropy != 0 => ANISOTROPIC,
        1 => LINEAR,
        2 => CUBIC,
        _ => NEAREST,
    };
    // the edge, mirrored once, again and again, mirrored again and again, and the border for the last two
    let wrap = |axis: usize| [1, 4, 0, 2, 3, 3][s.wrap[axis].min(BORDER) as usize];
    let border = if s.wrap.contains(&BORDER) { s.border } else { 0 };
    [
        when(s.mip == 2, 1) | filter(s.mag) << 1 | filter(s.min) << 3 | wrap(0) << 5 | wrap(1) << 8 | wrap(2) << 11 | anisotropy << 14,
        when(s.mip == 0, 1 << 6) | when(s.pixels != 0, 1 << 5) | lod(s.lod_min) << 20 | lod(s.lod_max) << 8 | (s.compare & 7) << 1,
        border << 7 | when(s.min == 1 && s.mag == 1, 1 << 5),
        0,
    ]
}

#[cfg(test)]
mod tests {
    use super::*;

    const PLAIN: View = View {
        address: 0x1000_0000,
        slice: 0,
        bytes: 0,
        second: 0,
        width: 64,
        height: 64,
        depth: 1,
        pitch: 256,
        pitch_align: 2,
        format: 0x30,
        swap: 0,
        levels: 1,
        samples: 1,
        kind: 2,
        second_pitch: 0,
        second_layer: 0,
        block_log_w: 0,
        block_log_h: 0,
        swizzle: [2, 3, 4, 5],
        is: views::ALPHA,
    };

    /// The same texture as tests/a6xx_test.cpp works out by hand from Mesa's headers.
    #[test]
    fn a_plain_texture() {
        let d = sampled(&PLAIN);
        assert_eq!(d[..7], [0x0c00_6880, 0x0020_0040, 0x2000_8002, 4, 0x1000_0000, 1 << 17, 0]);
        let s = stored(&PLAIN);
        assert_eq!(s[..7], [0x0c00_6880, 0x0020_0040, 0x2000_8000, 4, 0x1000_0000, 1 << 17, 0]);
    }

    #[test]
    fn what_a_component_reads() {
        let swizzle = |swizzle, is| sampled(&View { swizzle, is, ..PLAIN })[0] >> SWIZZLE & 0xfff;
        assert_eq!(swizzle([2, 3, 4, 5], 0), 0o5210); // no alpha: 1
        assert_eq!(swizzle([5, 0, 1, 2], 0), 0o0545);
        assert_eq!(swizzle([5, 0, 1, 2], views::ALPHA), 0o0543);
        assert_eq!(stored(&View { swizzle: [0; 4], ..PLAIN })[0], stored(&PLAIN)[0]);
    }

    #[test]
    fn a_level_of_detail_fits_its_field() {
        assert_eq!([0.0, -1.0, f32::NAN, 1.5, 15.999, 16.0, f32::MAX].map(lod), [0, 0, 0, 384, 4095, 4095, 4095]);
    }
}
