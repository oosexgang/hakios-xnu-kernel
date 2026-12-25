//! Floats as the processor's executor rounds them (`core/texel.hpp`), without the standard library.

pub(crate) use crate::ffi::fused;

/// C++'s `std::min`, which says what it answers where one is no number.
pub(crate) fn least(a: f32, b: f32) -> f32 {
    if b < a { b } else { a }
}
/// And `std::max`.
pub(crate) fn most(a: f32, b: f32) -> f32 {
    if a < b { b } else { a }
}

/// An 8-bit channel as the float nearest to a 255th of it: the product alone is a step below for some, and the second is what
/// the reciprocal lost by being a float.
pub(crate) fn of_byte(v: u32) -> f32 {
    const PART: f32 = 1.0 / 255.0;
    const REST: f32 = (1.0 / 255.0 - PART as f64) as f32;
    let v = v as f32;
    fused(v, PART, v * REST)
}

/// `f`, 0 to 1, as an 8-bit channel: the nearest, an even one of two as near, 0 for what is no number. Rounded once: the sum
/// with 2^23 has no room for a fraction.
pub(crate) fn to_byte(f: f32) -> u32 {
    let v = if f > 0.0 { f } else { 0.0 };
    fused(if v < 1.0 { v } else { 1.0 }, 255.0, 8388608.0).to_bits() & 0x7f_ffff
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_byte_comes_back() {
        for v in 0..256 {
            assert_eq!(to_byte(of_byte(v)), v);
            assert_eq!(of_byte(v), (f64::from(v) / 255.0) as f32);
        }
        assert_eq!((to_byte(f32::NAN), to_byte(-1.0), to_byte(2.0), to_byte(0.5)), (0, 0, 255, 128));
    }

    #[test]
    fn fused_is_rounded_once() {
        // (1 + 2^-12)^2 is 1 + 2^-11 + 2^-24: its last bit is lost to a product rounded by itself)
        let a = 1.0 + 1.0 / 4096.0;
        assert_eq!(fused(a, a, -1.0), 1.0 / 2048.0 + 1.0 / 16777216.0);
        assert_ne!(a * a - 1.0, 1.0 / 2048.0 + 1.0 / 16777216.0);
    }
}
