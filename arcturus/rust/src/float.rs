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

/// A 255th, and what that lost by being a float.
pub(crate) const PART: f32 = 1.0 / 255.0;
pub(crate) const REST: f32 = (1.0 / 255.0 - PART as f64) as f32;
/// An 8-bit channel as the float nearest to a 255th of it: the product alone is a step below for some, and the second is what
/// the reciprocal lost by being a float.
pub(crate) fn of_byte(v: u32) -> f32 {
    let v = v as f32;
    fused(v, PART, v * REST)
}

/// `f`, 0 to 1, as an 8-bit channel: the nearest, an even one of two as near, 0 for what is no number. Rounded once: the sum
/// with 2^23 has no room for a fraction.
pub(crate) fn to_byte(f: f32) -> u32 {
    let v = if f > 0.0 { f } else { 0.0 };
    fused(if v < 1.0 { v } else { 1.0 }, 255.0, 8388608.0).to_bits() & 0x7f_ffff
}

/// A half's low 16 bits as a float, for a host with no instruction for it.
#[cfg(any(test, not(target_arch = "aarch64")))]
pub(crate) fn of_half(h: u32) -> f32 {
    let (sign, e, m) = ((h & 0x8000) << 16, h >> 10 & 31, h & 0x3ff);
    let bits = match e {
        31 => 0x7f80_0000 | m << 13,
        0 => (m as f32 / 16777216.0).to_bits(),
        e => (e + 112) << 23 | m << 13,
    };
    f32::from_bits(bits | sign)
}
/// And a float as a half's bits, rounded as [`crate::ffi::half_of`] says.
#[cfg(any(test, not(target_arch = "aarch64")))]
pub(crate) fn half_of(f: f32) -> u32 {
    let (sign, a) = (f.to_bits() >> 16 & 0x8000, f.to_bits() & 0x7fff_ffff);
    let half = if a > 0x7f80_0000 {
        0x7e00
    } else if a >= 0x477f_f000 {
        0x7c00
    } else if a < 0x3880_0000 {
        // (a subnormal is in units of 2^-24, and so is the last bit of a float from 0.5 on)
        (f32::from_bits(a) + 0.5).to_bits() - 0.5f32.to_bits()
    } else {
        let a = a - 0x3800_0000;
        (a + 0xfff + (a >> 13 & 1)) >> 13
    };
    sign | half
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
    fn a_half_is_the_processors() {
        for h in 0..0x1_0000 {
            let (ours, its) = (of_half(h), crate::ffi::of_half([h; 4])[0]);
            assert!(ours.to_bits() == its.to_bits() || (ours.is_nan() && its.is_nan()), "{h:#x}");
            // each, a hair to each side of it, and what lies between it and the next
            for near in [-0x1001, -0x1000, -0xfff, -1, 0, 1, 0xfff, 0x1000, 0x1001] {
                let f = f32::from_bits(ours.to_bits().wrapping_add_signed(near));
                let (ours, its) = (half_of(f), crate::ffi::half_of([f; 4])[0]);
                assert!(ours == its || f.is_nan() && its & 0x7fff > 0x7c00, "{f:e}: {ours:#x}, {its:#x}");
            }
        }
    }

    #[test]
    fn fused_is_rounded_once() {
        // (1 + 2^-12)^2 is 1 + 2^-11 + 2^-24: its last bit is lost to a product rounded by itself)
        let a = 1.0 + 1.0 / 4096.0;
        assert_eq!(fused(a, a, -1.0), 1.0 / 2048.0 + 1.0 / 16777216.0);
        assert_ne!(a * a - 1.0, 1.0 / 2048.0 + 1.0 / 16777216.0);
    }
}
