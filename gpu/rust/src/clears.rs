//! What a pass's clear leaves of the numbers a program gives: any four doubles are a clear colour to Metal, for any format, and
//! an Apple GPU makes of them what the format holds. `core/clears.cpp` has the C++.

/// What a format's channels hold (clears.hpp: `Channels`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Channels {
    pub holds: u32,
    pub bits: u32,
}
const PART: u32 = 0;
const FLOAT: u32 = 1;
const SMALL_FLOAT: u32 = 2;
const UINT: u32 = 3;
const SINT: u32 = 4;
/// The largest finite floats of eleven bits, and of ten; and the bits of their mantissas.
const SMALL: [(f64, u32); 4] = [(65024.0, 6), (65024.0, 6), (64512.0, 5), (65024.0, 6)];

/// The nearest float of a half's range with so many bits of `mantissa`, the even one of two; `v` is finite and below 2^17.
fn nearest(v: f64, mantissa: u32) -> f64 {
    // (one and a half of what is 2^52 times the last place kept: a sum with it has no places after that one)
    let exponent = (v.to_bits() >> 52 & 0x7ff).max(1023 - 14) + 52 - u64::from(mantissa);
    let great = f64::from_bits(exponent << 52 | 1 << 51);
    ((v + great) - great).copysign(v)
}

fn half(v: f64) -> f64 {
    if v.is_nan() {
        v
    } else if v.abs() < 65520.0 {
        nearest(v, 10)
    } else {
        f64::INFINITY.copysign(v)
    }
}

/// `colour` as a target of such channels is cleared to it.
#[must_use]
pub fn colour(of: Channels, colour: [f64; 4]) -> [f64; 4] {
    // (a cast of what is no number is 0, and one past what a type holds its end)
    let whole = |v: f64, least: i64, most: i64| (v as i64).clamp(least, most) as f64;
    let bits = of.bits.clamp(1, 32);
    core::array::from_fn(|i| {
        let v = colour[i];
        // (a float of 32 bits first, as Metal's own packing has it)
        let single = f64::from(v as f32);
        match of.holds {
            PART if v.is_nan() => 0.0,
            PART if of.bits == 1 && i == 3 => f64::from(u8::from(v >= 0.5)),
            PART => v.clamp(-1.0, 1.0),
            FLOAT if of.bits == 16 => half(single),
            SMALL_FLOAT if v.is_finite() || v < 0.0 => {
                let (most, mantissa) = SMALL[i];
                nearest(single.clamp(0.0, most), mantissa).min(most)
            }
            FLOAT | SMALL_FLOAT => v,
            UINT => whole(v, 0, (1 << bits) - 1),
            SINT => whole(v, -(1 << (bits - 1)), (1 << (bits - 1)) - 1),
            _ => 0.0,
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    /// What an M1 left in its textures.
    #[test]
    fn a_colour_is_cleared_as_an_apple_gpu_does() {
        let to = |holds, bits, v| colour(Channels { holds, bits }, [v; 4])[3];
        for (v, uint, sint) in [(f64::NAN, 0.0, 0.0), (f64::INFINITY, 255.0, 127.0), (-1e300, 0.0, -128.0), (300.0, 255.0, 127.0), (2.999, 2.0, 2.0), (-1.5, 0.0, -1.0), (-0.5, 0.0, 0.0)] {
            assert_eq!((to(UINT, 8, v), to(SINT, 8, v)), (uint, sint), "{v}");
        }
        assert_eq!((to(UINT, 32, 1e12), to(SINT, 32, -1e12)), (4_294_967_295.0, -2_147_483_648.0));
        assert_eq!((to(PART, 0, f64::NAN), to(PART, 0, -7.0), to(PART, 0, 0.25)), (0.0, -1.0, 0.25));
        assert_eq!((to(SMALL_FLOAT, 11, 1e12), to(SMALL_FLOAT, 11, f64::NEG_INFINITY), to(SMALL_FLOAT, 11, f64::INFINITY)), (65024.0, 0.0, f64::INFINITY));
        assert_eq!((to(SMALL_FLOAT, 11, 2.999), to(FLOAT, 16, 0.9999), to(FLOAT, 16, 65519.0), to(FLOAT, 16, -65520.0)), (3.0, 1.0, 65504.0, f64::NEG_INFINITY));
        assert_eq!((to(PART, 1, 0.5), to(PART, 1, 0.49), to(FLOAT, 32, 65520.0)), (1.0, 0.0, 65520.0));
        assert!(to(FLOAT, 16, f64::NAN).is_nan());
    }
}
