//! What C++ calls (`core/core_rs.hpp` declares it), and the one place with `unsafe`: pointers and lengths become slices
//! here, and nothing else happens.
//!
//! **No pointer to a function goes over this border, in either direction.** iOS's processes are arm64e, where C and C++
//! sign such a pointer and check it at the call; Rust's compiler does neither for this target, so a callback would be a
//! jump to an address that is not one. Calls by name are safe, which is why a list is read by asking for the next.
//! `no_function_pointer_crosses` holds this file to it.
#![allow(unsafe_code)]

use crate::{assemble, attributes, blend, blit, clears, copy_state, cover, depth, descriptors, dispatch_packets, dispatch_state, draw_buffers, draw_groups, draw_packets, draw_state, exec, gpu_lists, groups, layout, link, metallib, pass_packets, pass_state, pixels, pm4, program, pvrtc, region, registers, rows, setup, spirv, stage_state, texture_state, tile_choice, tile_packets, tiles, to_spirv, target, tile, vertices};
use core::ffi::c_char;
use core::marker::PhantomData;
use core::mem::MaybeUninit;
use core::ptr;
use core::slice;
use core::sync::atomic::{AtomicU16, AtomicU32, AtomicU64, AtomicU8};

/// The process ended, through C's `abort`.
#[cfg(not(test))]
pub(crate) fn stop() -> ! {
    extern "C" {
        fn abort() -> !;
    }
    // SAFETY: C's abort takes nothing and does not return.
    unsafe { abort() }
}

/// `a * b + c`, rounded once.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
pub(crate) fn fused(a: f32, b: f32, c: f32) -> f32 {
    use core::arch::aarch64::{vdup_n_f32, vfmas_lane_f32};
    // SAFETY: it takes a processor with NEON, which every arm64 this is built for has; no memory is touched.
    unsafe { vfmas_lane_f32::<0>(c, a, vdup_n_f32(b)) }
}
/// The same for a host that has it in its C library alone.
#[cfg(not(target_arch = "aarch64"))]
pub(crate) fn fused(a: f32, b: f32, c: f32) -> f32 {
    unsafe extern "C" {
        safe fn fmaf(a: f32, b: f32, c: f32) -> f32;
    }
    fmaf(a, b, c)
}

/// A float worked out by one instruction, or by the C library of a host that has no such.
macro_rules! rounded {
    ($($(#[$doc:meta])* $name:ident = $neon:ident, $c:ident;)*) => {$(
        $(#[$doc])*
        #[inline(always)]
        pub(crate) fn $name(a: f32) -> f32 {
            #[cfg(target_arch = "aarch64")]
            {
                use core::arch::aarch64::{$neon, vdup_n_f32, vget_lane_f32};
                // SAFETY: as in [`fused`].
                unsafe { vget_lane_f32::<0>($neon(vdup_n_f32(a))) }
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                unsafe extern "C" {
                    safe fn $c(a: f32) -> f32;
                }
                $c(a)
            }
        }
    )*};
}
rounded! {
    /// The square root.
    root = vsqrt_f32, sqrtf;
    /// The whole number below.
    floor = vrndm_f32, floorf;
    /// The one above.
    ceil = vrndp_f32, ceilf;
    /// The one towards 0.
    whole = vrnd_f32, truncf;
    /// The nearest, an even one of two as near.
    nearest = vrndn_f32, rintf;
}
/// The smaller of two, four times: the other one where one is no number (a signalling one makes no number, as `fminf` has it).
#[inline(always)]
pub(crate) fn smaller(a: [f32; 4], b: [f32; 4]) -> [f32; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{vld1q_f32, vminnmq_f32, vst1q_f32};
        let mut to = [0.0; 4];
        // SAFETY: as in [`fused`]; four are read of each and four written.
        unsafe { vst1q_f32(to.as_mut_ptr(), vminnmq_f32(vld1q_f32(a.as_ptr()), vld1q_f32(b.as_ptr()))) };
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    [a[0].min(b[0]), a[1].min(b[1]), a[2].min(b[2]), a[3].min(b[3])]
}
/// And the larger.
#[inline(always)]
pub(crate) fn larger(a: [f32; 4], b: [f32; 4]) -> [f32; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{vld1q_f32, vmaxnmq_f32, vst1q_f32};
        let mut to = [0.0; 4];
        // SAFETY: as above.
        unsafe { vst1q_f32(to.as_mut_ptr(), vmaxnmq_f32(vld1q_f32(a.as_ptr()), vld1q_f32(b.as_ptr()))) };
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    [a[0].max(b[0]), a[1].max(b[1]), a[2].max(b[2]), a[3].max(b[3])]
}

unsafe extern "C" {
    safe fn sinf(a: f32) -> f32;
    safe fn cosf(a: f32) -> f32;
    safe fn log2f(a: f32) -> f32;
}
/// The logarithm of any float.
pub(crate) fn log2(a: f32) -> f32 {
    log2f(a)
}
/// The sine of any float.
pub(crate) fn sine(a: f32) -> f32 {
    sinf(a)
}
/// And its cosine.
pub(crate) fn cosine(a: f32) -> f32 {
    cosf(a)
}

/// Four floats as IEEE halves: the nearest, an even one of two as near, past the largest infinity.
#[inline(always)]
pub(crate) fn half_of(f: [f32; 4]) -> [u32; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{vcvt_f16_f32, vld1q_f32, vmovl_u16, vreinterpret_u16_f16, vst1q_u32};
        let mut to = [0; 4];
        // SAFETY: as in [`fused`]; four are read and four written.
        unsafe { vst1q_u32(to.as_mut_ptr(), vmovl_u16(vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(f.as_ptr()))))) };
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    f.map(crate::float::half_of)
}
/// The low 16 bits of each as a half.
#[inline(always)]
pub(crate) fn of_half(h: [u32; 4]) -> [f32; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{vcvt_f32_f16, vld1q_u32, vmovn_u32, vreinterpret_f16_u16, vst1q_f32};
        let mut to = [0.0; 4];
        // SAFETY: as above.
        unsafe { vst1q_f32(to.as_mut_ptr(), vcvt_f32_f16(vreinterpret_f16_u16(vmovn_u32(vld1q_u32(h.as_ptr()))))) };
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    h.map(crate::float::of_half)
}

/// Four by four words, their rows become columns.
#[inline(always)]
pub(crate) fn turned(v: [[u32; 4]; 4]) -> [[u32; 4]; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{uint32x4x4_t, vld1q_u32, vst4q_u32};
        let mut to = [[0; 4]; 4];
        // SAFETY: as above; sixteen are read and sixteen written.
        unsafe { vst4q_u32(to.as_mut_ptr().cast(), uint32x4x4_t(vld1q_u32(v[0].as_ptr()), vld1q_u32(v[1].as_ptr()), vld1q_u32(v[2].as_ptr()), vld1q_u32(v[3].as_ptr()))) };
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    [0, 1, 2, 3].map(|i| [v[0][i], v[1][i], v[2][i], v[3][i]])
}

/// Four texels of four halves each, channel by channel.
#[inline(always)]
pub(crate) fn of_halves(texels: [u64; 4]) -> [[f32; 4]; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{vcvt_f32_f16, vld4_u16, vreinterpret_f16_u16, vst1q_f32};
        let mut to = [[0.0; 4]; 4];
        // SAFETY: as above, sixteen halves being four texels.
        unsafe {
            let v = vld4_u16(texels.as_ptr().cast());
            vst1q_f32(to[0].as_mut_ptr(), vcvt_f32_f16(vreinterpret_f16_u16(v.0)));
            vst1q_f32(to[1].as_mut_ptr(), vcvt_f32_f16(vreinterpret_f16_u16(v.1)));
            vst1q_f32(to[2].as_mut_ptr(), vcvt_f32_f16(vreinterpret_f16_u16(v.2)));
            vst1q_f32(to[3].as_mut_ptr(), vcvt_f32_f16(vreinterpret_f16_u16(v.3)));
        }
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    [0, 16, 32, 48].map(|by| of_half(texels.map(|t| (t >> by) as u32)))
}
/// Four texels of four bytes each, channel by channel, as [`crate::float::of_byte`] has them.
#[inline(always)]
pub(crate) fn of_bytes(texels: [u32; 4]) -> [[f32; 4]; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use crate::float::{PART, REST};
        use core::arch::aarch64::{uint32x4_t, vandq_u32, vcvtq_f32_u32, vdupq_n_f32, vdupq_n_u32, vfmaq_f32, vld1q_u32, vmulq_f32, vshrq_n_u32, vst1q_f32};
        let mut to = [[0.0; 4]; 4];
        // SAFETY: as in [`of_halves`].
        unsafe {
            let (v, low) = (vld1q_u32(texels.as_ptr()), vdupq_n_u32(0xff));
            let float = |v: uint32x4_t| {
                let v = vcvtq_f32_u32(v);
                vfmaq_f32(vmulq_f32(v, vdupq_n_f32(REST)), v, vdupq_n_f32(PART))
            };
            vst1q_f32(to[0].as_mut_ptr(), float(vandq_u32(v, low)));
            vst1q_f32(to[1].as_mut_ptr(), float(vandq_u32(vshrq_n_u32::<8>(v), low)));
            vst1q_f32(to[2].as_mut_ptr(), float(vandq_u32(vshrq_n_u32::<16>(v), low)));
            vst1q_f32(to[3].as_mut_ptr(), float(vshrq_n_u32::<24>(v)));
        }
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    [0, 8, 16, 24].map(|by| texels.map(|t| crate::float::of_byte(t >> by & 0xff)))
}
/// Four channels as texels of four bytes, as [`crate::float::to_byte`] has them.
#[inline(always)]
pub(crate) fn to_bytes(channels: [[f32; 4]; 4]) -> [u32; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{uint8x16_t, vdupq_n_f32, vfmaq_f32, vld1q_f32, vmaxnmq_f32, vminnmq_f32, vreinterpretq_u8_f32, vst1q_u8, vst4_u8, vuzp1q_u8, uint8x8x4_t, vget_low_u8};
        let mut to = [0; 4];
        // SAFETY: as in [`of_bytes`].
        unsafe {
            // (the low byte of what is rounded, brought together: a 1 is 255 there)
            let byte = |v: &[f32; 4]| {
                let v = vminnmq_f32(vmaxnmq_f32(vld1q_f32(v.as_ptr()), vdupq_n_f32(0.0)), vdupq_n_f32(1.0));
                vreinterpretq_u8_f32(vfmaq_f32(vdupq_n_f32(8388608.0), v, vdupq_n_f32(255.0)))
            };
            let four = |v: uint8x16_t| {
                let v = vuzp1q_u8(v, v);
                vget_low_u8(vuzp1q_u8(v, v))
            };
            let mut eight = [0u8; 32];
            vst4_u8(eight.as_mut_ptr(), uint8x8x4_t(four(byte(&channels[0])), four(byte(&channels[1])), four(byte(&channels[2])), four(byte(&channels[3]))));
            vst1q_u8(to.as_mut_ptr().cast(), core::arch::aarch64::vld1q_u8(eight.as_ptr()));
        }
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut to = [0; 4];
        for (c, channel) in channels.iter().enumerate() {
            to.iter_mut().zip(channel).for_each(|(to, v)| *to |= crate::float::to_byte(*v) << (8 * c));
        }
        to
    }
}
/// [`to_bytes`] for 32 texels, the first and third channel changed about with `bgra`.
pub(crate) fn all_to_bytes(channels: &[[f32; 32]; 4], bgra: bool, texels: &mut Row) {
    let [r, g, b, a] = channels;
    let [first, third] = if bgra { [b, r] } else { [r, b] };
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{uint8x16_t, uint8x16x4_t, vdupq_n_f32, vfmaq_f32, vld1q_f32, vmaxnmq_f32, vminnmq_f32, vreinterpretq_u8_f32, vst4q_u8, vuzp1q_u8};
        // SAFETY: as in [`of_bytes`]; what is read and written is 16 lanes of rows of 32, from 0 and from 16 on.
        unsafe {
            let sixteen = |v: &[f32; 32], from: usize| -> uint8x16_t {
                let byte = |k: usize| {
                    let v = vminnmq_f32(vmaxnmq_f32(vld1q_f32(v.as_ptr().add(from + 4 * k)), vdupq_n_f32(0.0)), vdupq_n_f32(1.0));
                    vreinterpretq_u8_f32(vfmaq_f32(vdupq_n_f32(8388608.0), v, vdupq_n_f32(255.0)))
                };
                vuzp1q_u8(vuzp1q_u8(byte(0), byte(1)), vuzp1q_u8(byte(2), byte(3)))
            };
            for from in [0, 16] {
                vst4q_u8(texels.as_mut_ptr().add(from).cast(), uint8x16x4_t(sixteen(first, from), sixteen(g, from), sixteen(third, from), sixteen(a, from)));
            }
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    for ((((to, r), g), b), a) in texels.iter_mut().zip(first).zip(g).zip(third).zip(a) {
        *to = [r, g, b, a].iter().rev().fold(0, |to, v| to << 8 | crate::float::to_byte(**v));
    }
}
/// The lanes that are true, a bit each.
#[inline(always)]
pub(crate) fn bits_of(lanes: &[bool; 32]) -> u32 {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: as in [`of_bytes`]; a bool is a byte of 0 or 1, and there are 32.
    unsafe {
        use core::arch::aarch64::{vgetq_lane_u32, vld1q_s8, vld1q_u8, vpaddq_u8, vreinterpretq_u32_u8, vshlq_u8};
        let by = vld1q_s8([0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7].as_ptr());
        let at = |from: usize| vshlq_u8(vld1q_u8(lanes.as_ptr().add(from).cast()), by);
        let eights = vpaddq_u8(at(0), at(16));
        let eights = vpaddq_u8(eights, eights);
        vgetq_lane_u32::<0>(vreinterpretq_u32_u8(vpaddq_u8(eights, eights)))
    }
    #[cfg(not(target_arch = "aarch64"))]
    lanes.iter().rev().fold(0, |bits, lane| bits << 1 | u32::from(*lane))
}
/// Four channels as texels of four halves, cut off towards 0 as a target is given them (core/texel.hpp: `halfToward0`).
#[inline(always)]
pub(crate) fn to_halves(channels: [[f32; 4]; 4]) -> [u64; 4] {
    let mut to = [0; 4];
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{uint16x4x4_t, vaddq_u32, vbslq_u32, vcagtq_f32, vceqq_f32, vcvt_f16_f32, vcvt_f32_f16, vdupq_n_u32, vld1q_f32, vmovl_u16, vmovn_u32, vreinterpret_u16_f16, vst4_u16};
        // SAFETY: as in [`of_halves`].
        unsafe {
            // (the nearest, and where that is further from 0 the one before it)
            let cut = |f: &[f32; 4]| {
                let f = vld1q_f32(f.as_ptr());
                let near = vcvt_f16_f32(f);
                let cut = vaddq_u32(vmovl_u16(vreinterpret_u16_f16(near)), vcagtq_f32(vcvt_f32_f16(near), f));
                vmovn_u32(vbslq_u32(vceqq_f32(f, f), cut, vdupq_n_u32(0x7e00)))
            };
            vst4_u16(to.as_mut_ptr().cast(), uint16x4x4_t(cut(&channels[0]), cut(&channels[1]), cut(&channels[2]), cut(&channels[3])));
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    for (c, f) in channels.into_iter().enumerate() {
        let near = half_of(f);
        let back = of_half(near);
        for i in 0..4 {
            let cut = near[i].wrapping_sub(u32::from(back[i].abs() > f[i].abs()));
            to[i] |= u64::from(if f[i].is_nan() { 0x7e00 } else { cut } & 0xffff) << (16 * c);
        }
    }
    to
}
/// The words at four places, and the ones after them.
///
/// # Safety
/// Two words are there at each, wherever a word begins.
#[inline(always)]
unsafe fn apart(at: [*const u32; 4]) -> ([u32; 4], [u32; 4]) {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{vcombine_u32, vld1_u32, vst1q_u32, vuzp1q_u32, vuzp2q_u32};
        let mut to = ([0; 4], [0; 4]);
        // SAFETY: the caller's word, and four are written of each.
        unsafe {
            let (a, b) = (vcombine_u32(vld1_u32(at[0]), vld1_u32(at[1])), vcombine_u32(vld1_u32(at[2]), vld1_u32(at[3])));
            vst1q_u32(to.0.as_mut_ptr(), vuzp1q_u32(a, b));
            vst1q_u32(to.1.as_mut_ptr(), vuzp2q_u32(a, b));
        }
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        // SAFETY: the caller's word.
        let [a, b, c, d] = at.map(|at| unsafe { at.cast::<[u32; 2]>().read_unaligned() });
        ([a[0], b[0], c[0], d[0]], [a[1], b[1], c[1], d[1]])
    }
}
/// Each held to 0 and `last`, which is not below 0; the one after each held so too; and something below 0 if any had to be.
#[inline(always)]
fn within(v: [i32; 4], last: i32) -> ([u32; 4], [u32; 4], i32) {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{int32x4_t, vaddq_s32, vdupq_n_s32, vld1q_s32, vmaxq_s32, vminq_s32, vminvq_s32, vorrq_s32, vreinterpretq_u32_s32, vst1q_u32, vsubq_s32};
        let mut to = ([0; 4], [0; 4]);
        // SAFETY: as above.
        let past = unsafe {
            let (v, most) = (vld1q_s32(v.as_ptr()), vdupq_n_s32(last));
            let next = vaddq_s32(v, vdupq_n_s32(1));
            let held = |v: int32x4_t| vreinterpretq_u32_s32(vminq_s32(vmaxq_s32(v, vdupq_n_s32(0)), most));
            vst1q_u32(to.0.as_mut_ptr(), held(v));
            vst1q_u32(to.1.as_mut_ptr(), held(next));
            vminvq_s32(vorrq_s32(v, vsubq_s32(most, next)))
        };
        (to.0, to.1, past)
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let next = v.map(|v| v.wrapping_add(1));
        let held = |v: i32| v.max(0).min(last) as u32;
        (v.map(held), next.map(held), (0..4).fold(0, |past, i| past | v[i] | last.wrapping_sub(next[i])))
    }
}
/// `first` and so many of each stride, four times.
#[inline(always)]
fn strides(first: u64, [a, by_a]: [[u32; 4]; 2], [b, by_b]: [[u32; 4]; 2]) -> [u64; 4] {
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{vdupq_n_u64, vget_low_u32, vld1q_u32, vmlal_high_u32, vmlal_u32, vst1q_u64};
        let mut to = [0; 4];
        // SAFETY: as above.
        unsafe {
            let (a, by_a, b, by_b) = (vld1q_u32(a.as_ptr()), vld1q_u32(by_a.as_ptr()), vld1q_u32(b.as_ptr()), vld1q_u32(by_b.as_ptr()));
            let low = vmlal_u32(vdupq_n_u64(first), vget_low_u32(a), vget_low_u32(by_a));
            let high = vmlal_high_u32(vdupq_n_u64(first), a, by_a);
            vst1q_u64(to.as_mut_ptr(), vmlal_u32(low, vget_low_u32(b), vget_low_u32(by_b)));
            vst1q_u64(to.as_mut_ptr().add(2), vmlal_high_u32(high, b, by_b));
        }
        to
    }
    #[cfg(not(target_arch = "aarch64"))]
    [0, 1, 2, 3].map(|i| first.wrapping_add(u64::from(a[i]) * u64::from(by_a[i])).wrapping_add(u64::from(b[i]) * u64::from(by_b[i])))
}

/// `n` things at `p`; none where `p` is null.
///
/// # Safety
/// `p` is null, or `n` of them are there and stay as they are while the slice is used.
unsafe fn given<'a, T>(p: *const T, n: usize) -> &'a [T] {
    if p.is_null() {
        return &[];
    }
    // SAFETY: the caller's word.
    unsafe { slice::from_raw_parts(p, n) }
}

/// The same, to be written.
///
/// # Safety
/// As [`given`], and nothing else reads or writes them meanwhile.
unsafe fn given_mut<'a, T>(p: *mut T, n: usize) -> &'a mut [T] {
    if p.is_null() {
        return &mut [];
    }
    // SAFETY: the caller's word.
    unsafe { slice::from_raw_parts_mut(p, n) }
}

/// `count` of them at `at`, as C++ hands a list over inside a struct (draw_packets.hpp: `Span`). Only C++ and
/// [`Span::new`] make one, and both name what is there.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Span<'a, T> {
    at: *const T,
    count: usize,
    of: PhantomData<&'a [T]>,
}

impl<'a, T> Span<'a, T> {
    /// All of `list`.
    pub fn new(list: &'a [T]) -> Self {
        Span { at: list.as_ptr(), count: list.len(), of: PhantomData }
    }
    /// The list.
    pub fn get(&self) -> &'a [T] {
        // SAFETY: what it was made of, which outlives it.
        unsafe { given(self.at, self.count) }
    }
}

/// A function of a library, as C++ takes it. The name is a place in the file, not a string that ends in a zero.
#[repr(C)]
pub struct RsFunction {
    name: *const u8,
    name_size: usize,
    module_offset: u64,
    module_size: u64,
    air: [u16; 4],
    kind: u8,
}

/// Opens the library at `data`: 0, or the number of a [`metallib::Refusal`]. `slice` and `slice_size` say which of the
/// file's bytes are the thin library, which every later call is given; `library` is what [`arcturus_rs_metallib_next`]
/// goes on from.
///
/// # Safety
/// `data` has `size` bytes; the others are there to be written.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_metallib_open(
    data: *const u8,
    size: usize,
    slice: *mut usize,
    slice_size: *mut usize,
    library: *mut metallib::Library,
) -> i32 {
    // SAFETY: the caller's word.
    let data = unsafe { given(data, size) };
    let opened = metallib::thin(data).and_then(|(at, thin)| Ok((at, thin.len(), metallib::Library::open(thin)?)));
    match opened {
        Ok((at, n, l)) => {
            // SAFETY: the caller's word.
            unsafe {
                slice.write(at);
                slice_size.write(n);
                library.write(l);
            }
            0
        }
        Err(refusal) => refusal as i32,
    }
}

/// The library's next function into `out`: 0; -1 after the last; or the number of a [`metallib::Refusal`].
///
/// # Safety
/// `data` and `size` are the thin library [`arcturus_rs_metallib_open`] found, `library` is what it wrote, and `out` is
/// there to be written.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_metallib_next(data: *const u8, size: usize, library: *mut metallib::Library, out: *mut RsFunction) -> i32 {
    // SAFETY: the caller's word.
    let (data, library) = unsafe { (given(data, size), &mut *library) };
    match library.next(data) {
        Ok(Some(f)) => {
            let f = RsFunction {
                name: f.name.as_ptr(),
                name_size: f.name.len(),
                module_offset: f.module_offset,
                module_size: f.module_size,
                air: f.air,
                kind: f.kind,
            };
            // SAFETY: the caller's word.
            unsafe { out.write(f) };
            0
        }
        Ok(None) => -1,
        Err(refusal) => refusal as i32,
    }
}

/// The reason of a refusal, a string that stays; null for a number that is none's.
#[no_mangle]
pub extern "C" fn arcturus_rs_metallib_why(refusal: i32) -> *const c_char {
    metallib::Refusal::ALL.iter().find(|r| **r as i32 == refusal).map_or(core::ptr::null(), |r| r.why().as_ptr())
}

/// The bitcode of a module, without its wrapper: where it is in `data` and its bytes. False where it is not inside.
///
/// # Safety
/// As [`arcturus_rs_metallib_next`].
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_metallib_bitcode(data: *const u8, size: usize, module: u64, module_size: u64, at: *mut u64, length: *mut u64) -> bool {
    // SAFETY: the caller's word.
    match metallib::bitcode(unsafe { given(data, size) }, module, module_size) {
        Some((a, n)) => {
            // SAFETY: the caller's word.
            unsafe {
                at.write(a);
                length.write(n);
            }
            true
        }
        None => false,
    }
}

/// [`pm4::run_end`].
///
/// # Safety
/// `words` has `count` words.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pm4_run_end(words: *const u32, count: usize, start: usize, max: usize) -> usize {
    // SAFETY: the caller's word.
    pm4::run_end(unsafe { given(words, count) }, start, max)
}

/// [`gpu_lists::pick`]; `count` where none of them will do.
///
/// # Safety
/// `pool` has `count` buffers.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pool_pick(pool: *const gpu_lists::Pooled, count: usize, want: u64, flags: u32) -> usize {
    // SAFETY: the caller's word.
    gpu_lists::pick(unsafe { given(pool, count) }, want, flags).unwrap_or(count)
}

/// [`gpu_lists::surplus`].
///
/// # Safety
/// `pool` has `count` buffers.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pool_surplus(pool: *const gpu_lists::Pooled, count: usize, bytes: u64, most_bytes: u64, most: usize) -> usize {
    // SAFETY: the caller's word.
    gpu_lists::surplus(unsafe { given(pool, count) }, bytes, most_bytes, most)
}

/// [`gpu_lists::merge`].
///
/// # Safety
/// `bos` has `count` buffers and `table` has `slots` words; they are two pieces of memory, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_submit_merge(bos: *mut gpu_lists::SubmitBo, count: usize, table: *mut u32, slots: usize) -> usize {
    // SAFETY: the caller's word.
    unsafe { gpu_lists::merge(given_mut(bos, count), given_mut(table, slots)) }
}

/// [`pvrtc::blocks_reached`].
#[no_mangle]
pub extern "C" fn arcturus_rs_pvrtc_blocks_reached(w: u32, h: u32, bpp: u32) -> usize {
    pvrtc::blocks_reached(w, h, bpp)
}

/// [`pvrtc::decode`].
///
/// # Safety
/// `blocks` has `count` of eight bytes each, and `rgba` room for `texels` of four; nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pvrtc_decode(blocks: *const [u8; 8], count: usize, w: u32, h: u32, bpp: u32, rgba: *mut [u8; 4], texels: usize) -> bool {
    // SAFETY: the caller's word.
    unsafe { pvrtc::decode(given(blocks, count), w, h, bpp, given_mut(rgba, texels)) }
}

/// [`tiles::Plan::tile`].
///
/// # Safety
/// `plan` is one, and nobody else's meanwhile; `area` has four numbers.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_gmem_tile(plan: *mut tiles::Plan, area: *const [u32; 4]) -> bool {
    // SAFETY: the caller's word.
    unsafe { (*plan).tile(*area) }
}

/// [`tiles::Plan::first_shares`].
///
/// # Safety
/// `plan` is one, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_gmem_first_shares(plan: *mut tiles::Plan, top: u32) {
    // SAFETY: the caller's word.
    unsafe { (*plan).first_shares(top) }
}

/// [`tiles::Seen::area`]: whether there is any, and then in `area`.
///
/// # Safety
/// `seen` is one; `area` has room for four numbers.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_draw_area(seen: *const tiles::Seen, area: *mut [u32; 4]) -> bool {
    // SAFETY: the caller's word.
    match unsafe { (*seen).area() } {
        // SAFETY: the same.
        Some(found) => unsafe { area.write(found) },
        None => return false,
    }
    true
}

/// [`tiles::Plan::share`].
///
/// # Safety
/// `plan` is one, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_gmem_share(plan: *mut tiles::Plan, touched: u32, top: u32) -> bool {
    // SAFETY: the caller's word.
    unsafe { (*plan).share(touched, top) }
}

/// [`layout::Format::pitch`].
#[no_mangle]
pub extern "C" fn arcturus_rs_layout_pitch(format: layout::Format, width: u32) -> u64 {
    format.pitch(width)
}

/// [`layout::Format::level`].
#[no_mangle]
pub extern "C" fn arcturus_rs_layout_level(format: layout::Format, width: u32, height: u32, levels: u32, level: u32) -> layout::Level {
    format.level(width, height, levels, level)
}

/// [`layout::Format::depth_level`].
#[no_mangle]
pub extern "C" fn arcturus_rs_layout_depth_level(format: layout::Format, width: u32, height: u32, level: u32) -> layout::Level {
    format.depth_level(width, height, level)
}

/// [`layout::Format::texture`].
#[no_mangle]
pub extern "C" fn arcturus_rs_layout_bytes(format: layout::Format, width: u32, height: u32, levels: u32) -> u64 {
    format.texture(width, height, levels)
}

/// [`layout::depth_plane`].
#[no_mangle]
pub extern "C" fn arcturus_rs_layout_depth_plane(bytes: u32, width: u32, height: u32, samples: u32) -> layout::Plane {
    layout::depth_plane(bytes, width, height, samples)
}

/// [`layout::stencil_plane`].
#[no_mangle]
pub extern "C" fn arcturus_rs_layout_stencil_plane(width: u32, height: u32, samples: u32) -> layout::Plane {
    layout::stencil_plane(width, height, samples)
}

/// [`layout::reach`]: false for its `None`, and 0 in `out`.
///
/// # Safety
/// `out` is one number, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_layout_reach(rows: u64, row: u64, bytes_per_row: u64, images: u64, bytes_per_image: u64, out: *mut u64) -> bool {
    let reach = layout::reach(rows, row, bytes_per_row, images, bytes_per_image);
    // SAFETY: the caller's word.
    unsafe { *out = reach.unwrap_or(0) };
    reach.is_some()
}

/// The two stages of a link, as C++ hands them over.
#[repr(C)]
pub struct RsStages {
    outputs: *const link::Output,
    inputs: *const link::Input,
    colors: *const u32,
    output_count: u32,
    input_count: u32,
    color_count: u32,
    total_in: u32,
    position: u32,
    point_size: u32,
}

/// [`link::Stages::link`]: the link in `out`, or the refusal's three numbers in `refused` (0 first: none) and `out` as it was.
///
/// # Safety
/// `stages` is one, its lists as long as it says; `out` and `refused` are theirs, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_link(stages: *const RsStages, out: *mut link::Linkage, refused: *mut [u32; 3]) {
    // SAFETY: the caller's word, here and below.
    let s = unsafe { &*stages };
    let stages = unsafe {
        link::Stages {
            outputs: given(s.outputs, s.output_count as usize),
            position: s.position,
            point_size: s.point_size,
            inputs: given(s.inputs, s.input_count as usize),
            total_in: s.total_in,
            colors: given(s.colors, s.color_count as usize),
        }
    };
    let numbers = match stages.link() {
        Ok(l) => {
            unsafe { out.write(l) };
            [0; 3]
        }
        Err(refusal) => refusal.numbers(),
    };
    unsafe { refused.write(numbers) };
}

/// [`rows::Rows::cut`] in `out`, of `height` rows of `width` texels of `bytes` each.
///
/// # Safety
/// `out` is a cut's place, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_rows_cut(from: u64, to: u64, from_pitch: u64, to_pitch: u64, width: u64, height: u32, bytes: u32, out: *mut rows::Cut) {
    let cut = rows::Rows { from, to, from_pitch, to_pitch, width, height, bytes }.cut();
    // SAFETY: the caller's word.
    unsafe { out.write(cut) }
}

/// The next rectangle of `cut` in `out`; false, and `out` as it was, where nothing is left.
///
/// # Safety
/// `cut` is one [`arcturus_rs_rows_cut`] gave, `out` a rectangle, and neither anybody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_rows_next(cut: *mut rows::Cut, out: *mut rows::Piece) -> bool {
    // SAFETY: the caller's word, here and below.
    let Some(piece) = (unsafe { (*cut).next() }) else { return false };
    unsafe { out.write(piece) };
    true
}

/// The packets `write` makes in the `room` words at `to`: how many words they are, more than `room` where they did not fit.
///
/// # Safety
/// `to` has `room` words, and nobody else's meanwhile.
unsafe fn packets(to: *mut u32, room: usize, write: impl FnOnce(&mut pm4::Words)) -> usize {
    // SAFETY: the caller's word.
    let mut words = pm4::Words::new(unsafe { given_mut(to, room) });
    write(&mut words);
    words.len()
}

/// [`pass_packets::start`].
///
/// # Safety
/// As [`packets`].
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pass_start(to: *mut u32, room: usize, width: u32, height: u32, border: u64, what: u32) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| pass_packets::start(w, width, height, border, what)) }
}

/// [`pass_packets::tail`].
///
/// # Safety
/// As [`packets`].
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pass_tail(to: *mut u32, room: usize, table: u64, what: u32) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| pass_packets::tail(w, table, what)) }
}

/// [`pass_packets::flush`].
///
/// # Safety
/// As [`packets`].
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pass_flush(to: *mut u32, room: usize, table: u64, cache: bool) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| pass_packets::flush(w, table, cache)) }
}

/// [`pass_packets::settle`].
///
/// # Safety
/// As [`packets`]; `after` is one.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_settle(to: *mut u32, room: usize, after: *const pass_packets::Settle) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| pass_packets::settle(w, &*after)) }
}

/// [`pass_packets::fill`].
///
/// # Safety
/// As [`packets`]; `fill` and `after` are one each.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_fill(to: *mut u32, room: usize, fill: *const pass_packets::Fill, after: *const pass_packets::Settle) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| pass_packets::fill(w, &*fill, &*after)) }
}

/// [`pass_packets::copy`].
///
/// # Safety
/// As [`packets`]; `copy` and `after` are one each.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_copy(to: *mut u32, room: usize, copy: *const pass_packets::Copy, after: *const pass_packets::Settle) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| pass_packets::copy(w, &*copy, &*after)) }
}

/// [`draw_packets::write`]: how many words the draw's own packets are, and at `apart_size` how many those apart. Where
/// either is more than its room, none of both are whole, and it is asked again with more.
///
/// # Safety
/// As [`packets`], of both; `draw` and all it names are there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_draw(
    to: *mut u32,
    room: usize,
    apart: *mut u32,
    apart_room: usize,
    apart_size: *mut usize,
    draw: *const draw_packets::Draw,
) -> usize {
    // SAFETY: the caller's word.
    unsafe {
        packets(to, room, |own| {
            apart_size.write(packets(apart, apart_room, |apart| draw_packets::write(own, apart, &*draw)));
        })
    }
}

/// [`descriptors::sampled`], or [`descriptors::stored`], into `to`.
///
/// # Safety
/// `view` is there, and `to` has the 16 words and is nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_texture_words(view: *const descriptors::View, stored: bool, to: *mut [u32; 16]) {
    // SAFETY: the caller's word, here and below.
    let view = unsafe { &*view };
    unsafe { to.write(if stored { descriptors::stored(view) } else { descriptors::sampled(view) }) }
}

/// [`descriptors::sampler`] into `to`.
///
/// # Safety
/// `sampling` is there, and `to` has the 4 words and is nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_sampler_words(sampling: *const descriptors::Sampling, to: *mut [u32; 4]) {
    // SAFETY: the caller's word.
    unsafe { to.write(descriptors::sampler(&*sampling)) }
}

/// [`dispatch_packets::write`]: how many words it is.
///
/// # Safety
/// As [`packets`]; `dispatch` and all it names are there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_dispatch(to: *mut u32, room: usize, dispatch: *const dispatch_packets::Dispatch) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| dispatch_packets::write(w, &*dispatch)) }
}

/// [`stage_state::check`]: what refused it, [`stage_state::Refusal::NONE`] where nothing did.
///
/// # Safety
/// `s` is there, and `refused` is its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_stage_check(s: *const stage_state::State, refused: *mut stage_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(stage_state::check(&*s).err().unwrap_or(stage_state::Refusal::NONE)) }
}

/// [`stage_state::check_private`], the same way.
///
/// # Safety
/// `p` is there, and `refused` is its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_private_check(p: *const stage_state::Private, refused: *mut stage_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(stage_state::check_private(&*p).err().unwrap_or(stage_state::Refusal::NONE)) }
}

/// [`clears::colour`].
///
/// # Safety
/// `from` is four doubles, and `to` four that are its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_clear_colour(of: clears::Channels, from: *const [f64; 4], to: *mut [f64; 4]) {
    // SAFETY: the caller's word.
    unsafe { to.write(clears::colour(of, from.read())) }
}

/// [`pass_state::check`]: what refused it, [`pass_state::Refusal::NONE`] where nothing did, and `window` written only then.
///
/// # Safety
/// `s` and the attachments it names are there, and `window` and `refused` are its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pass_check(s: *const pass_state::State, window: *mut pass_state::Window, refused: *mut pass_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe {
        match pass_state::check(&*s) {
            Ok(it) => {
                window.write(it);
                refused.write(pass_state::Refusal::NONE);
            }
            Err(why) => refused.write(why),
        }
    }
}

/// [`copy_state::check`]: the number of what refused it.
///
/// # Safety
/// `s` is there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_copy_check(s: *const copy_state::State) -> u32 {
    // SAFETY: the caller's word.
    unsafe { copy_state::check(&*s) as u32 }
}

/// [`region::State::check`]: the number of what refused it.
///
/// # Safety
/// `s` is there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_region_check(s: *const region::State) -> u32 {
    // SAFETY: the caller's word.
    unsafe { (*s).check() as u32 }
}

/// [`texture_state::check`]: what refused it, [`texture_state::Refusal::NONE`] where nothing did.
///
/// # Safety
/// `asked` and `bound` are there, and `refused` is its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_texture_check(asked: *const texture_state::Asked, at: u32, bound: *const texture_state::Bound, refused: *mut texture_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(texture_state::check(&*asked, at, &*bound).err().unwrap_or(texture_state::Refusal::NONE)) }
}

/// [`texture_state::check_target`], the same way.
///
/// # Safety
/// `asked` is there, and `refused` is its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_texture_check_target(asked: *const texture_state::Asked, samples: u32, refused: *mut texture_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(texture_state::check_target(&*asked, samples).err().unwrap_or(texture_state::Refusal::NONE)) }
}

/// [`dispatch_state::check`]: what refused it, [`dispatch_state::Refusal::NONE`] where nothing did.
///
/// # Safety
/// `s` is there, and `refused` is its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_dispatch_check(s: *const dispatch_state::State, refused: *mut dispatch_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(dispatch_state::check(&*s).err().unwrap_or(dispatch_state::Refusal::NONE)) }
}

/// [`tile_choice::weight`].
#[no_mangle]
pub extern "C" fn arcturus_rs_tile_weight(draws: u32, reading: u32, bar: u32) -> u32 {
    tile_choice::weight(draws, reading, bar)
}

/// [`tile_choice::Pass::own_bar`].
///
/// # Safety
/// `p` is there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_bar(p: *const tile_choice::Pass) -> u32 {
    // SAFETY: the caller's word.
    unsafe { (*p).own_bar() }
}

/// [`tile_choice::Pass::may_promote`].
///
/// # Safety
/// `p` is there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_may_promote(p: *const tile_choice::Pass) -> bool {
    // SAFETY: the caller's word.
    unsafe { (*p).may_promote() }
}

/// [`tile_choice::Pass::way`].
///
/// # Safety
/// `p` is there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_way(p: *const tile_choice::Pass) -> u32 {
    // SAFETY: the caller's word.
    unsafe { (*p).way() as u32 }
}

/// [`tile_choice::Pass::tiles`].
///
/// # Safety
/// `p` is there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_tiles(p: *const tile_choice::Pass, weight: u32) -> bool {
    // SAFETY: the caller's word.
    unsafe { (*p).tiles(weight) }
}

/// [`tile_choice::like_key`].
#[no_mangle]
pub extern "C" fn arcturus_rs_tile_like_key(kind: u64, ordinal: u32, weight: u32) -> u64 {
    tile_choice::like_key(kind, ordinal, weight)
}

/// [`tile_choice::Times::verdict`].
///
/// # Safety
/// `t` is the caller's alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_verdict(t: *mut tile_choice::Times) -> bool {
    // SAFETY: the caller's word.
    unsafe { (*t).verdict() }
}

/// [`tile_choice::Times::prefers_tiles`].
///
/// # Safety
/// `t` is the caller's alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_prefers(t: *mut tile_choice::Times) -> bool {
    // SAFETY: the caller's word.
    unsafe { (*t).prefers_tiles() }
}

/// [`tile_choice::Times::timed`].
///
/// # Safety
/// `t` is the caller's alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_timed(t: *mut tile_choice::Times, tiles: bool, us: f64) {
    // SAFETY: the caller's word.
    unsafe { (*t).timed(tiles, us) }
}

/// [`tile_choice::Peak::weighed`].
///
/// # Safety
/// `p` is the caller's alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_weighed(p: *mut tile_choice::Peak, weight: u32) {
    // SAFETY: the caller's word.
    unsafe { (*p).weighed(weight) }
}

/// [`tile_choice::Touched::touched`].
///
/// # Safety
/// `t` is the caller's alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_touched(t: *mut tile_choice::Touched, colors: u32) {
    // SAFETY: the caller's word.
    unsafe { (*t).touched(colors) }
}

/// [`tile_choice::Touched::likely`].
///
/// # Safety
/// `t` is there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_likely(t: *const tile_choice::Touched) -> u32 {
    // SAFETY: the caller's word.
    unsafe { (*t).likely() }
}

/// [`tile_choice::Touched::share`].
///
/// # Safety
/// `t` and `c` are there, and `share` is the caller's alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile_share(t: *const tile_choice::Touched, c: *const tile_choice::Colors, keep_dead: bool, share: *mut tile_choice::Share) {
    // SAFETY: the caller's word.
    unsafe { share.write((*t).share(&*c, keep_dead)) }
}

/// [`draw_state::check`]: what refused it, [`draw_state::Refusal::NONE`] where nothing did.
///
/// # Safety
/// `s` is there, and `window` and `refused` are theirs alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_draw_check(s: *const draw_state::State, window: *mut draw_state::Window, refused: *mut draw_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(draw_state::check(&*s, &mut *window).err().unwrap_or(draw_state::Refusal::NONE)) }
}

/// [`draw_state::blend`], the same way.
///
/// # Safety
/// `b` is there, and `refused` is its alone.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_blend_check(b: *const draw_state::Blend, floats: bool, given: bool, second: bool, refused: *mut draw_state::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(draw_state::blend(&*b, floats, given, second).err().unwrap_or(draw_state::Refusal::NONE)) }
}

/// [`draw_buffers::fetch`]: what refused it in `refused`, [`draw_buffers::Refusal::NONE`] where nothing did.
///
/// # Safety
/// `v` and all it names are there; `fetch` and `refused` are theirs, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_draw_fetch(v: *const draw_buffers::Vertices, fetch: *mut draw_packets::VertexFetch, refused: *mut draw_buffers::Refusal) {
    // SAFETY: the caller's word.
    unsafe { refused.write(draw_buffers::fetch(&*v, &mut *fetch).err().unwrap_or(draw_buffers::Refusal::NONE)) }
}

/// [`draw_buffers::dispatch`], the same way.
///
/// # Safety
/// `d` and all it names are there; `out` and `refused` are theirs, and `words` has [`draw_buffers::WORDS`] and outlives what is
/// made of `out`.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_dispatch_take<'a>(
    d: *const draw_buffers::Dispatch<'a>,
    out: *mut draw_buffers::DispatchTaken<'a>,
    words: *mut u32,
    refused: *mut draw_buffers::Refusal,
) {
    // SAFETY: the caller's word.
    unsafe {
        let words = slice::from_raw_parts_mut(words, draw_buffers::WORDS);
        refused.write(draw_buffers::dispatch(&*d, &mut *out, words).err().unwrap_or(draw_buffers::Refusal::NONE));
    }
}

/// [`draw_buffers::take`], the same way.
///
/// # Safety
/// As [`arcturus_rs_draw_fetch`]; `out` too, and `words` has [`draw_buffers::WORDS`] and outlives what is made of `out`.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_draw_take<'a>(
    draw: *const draw_buffers::Draw<'a>,
    out: *mut draw_buffers::Taken<'a>,
    fetch: *mut draw_packets::VertexFetch,
    words: *mut u32,
    refused: *mut draw_buffers::Refusal,
) {
    // SAFETY: the caller's word.
    unsafe {
        let words = slice::from_raw_parts_mut(words, draw_buffers::WORDS);
        refused.write(draw_buffers::take(&*draw, &mut *out, &mut *fetch, words).err().unwrap_or(draw_buffers::Refusal::NONE));
    }
}

/// [`cover::blocks`]: how many.
///
/// # Safety
/// `t` and `r` are there, and `out` has the blocks of a tile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_cover_blocks(
    t: *const setup::Tri,
    r: *const cover::Rect,
    samples: u32,
    out: *mut [cover::Block; cover::MOST_BLOCKS],
) -> u32 {
    // SAFETY: the caller's word.
    unsafe { cover::blocks(&*t, &*r, samples, &mut *out) as u32 }
}

/// [`cover::runs`]: whether it is all covered.
///
/// # Safety
/// `t` and `r` are there, and `out` has a run for each of `r`'s rows.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_cover_runs(t: *const setup::Tri, r: *const cover::Rect, out: *mut cover::Run) -> bool {
    // SAFETY: the caller's word.
    unsafe {
        let r = &*r;
        cover::runs(&*t, r, given_mut(out, r.y1.saturating_sub(r.y0).max(0) as usize))
    }
}

/// [`blend::colours`].
///
/// # Safety
/// `h` is there, `second` is or is null, and nobody else reads or writes `out`; each is four channels.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_blend_colours(
    h: *const blend::How,
    color: *const [blend::Lanes; 4],
    second: *const [blend::Lanes; 4],
    dst: *const [blend::Lanes; 4],
    out: *mut [blend::Lanes; 4],
) {
    // SAFETY: the caller's word.
    unsafe { blend::colours(&*h, &*color, second.as_ref(), &*dst, &mut *out) }
}

/// [`blend::words`].
///
/// # Safety
/// As [`arcturus_rs_blend_colours`]; `raw` is 32 words.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_blend_words(
    h: *const blend::How,
    bgra: bool,
    color: *const [blend::Lanes; 4],
    second: *const [blend::Lanes; 4],
    raw: *mut [u32; 32],
) {
    // SAFETY: the caller's word.
    unsafe { blend::words(&*h, bgra, &*color, second.as_ref(), &mut *raw) }
}

/// What waits for a fragment stage (pixels.hpp: `Quads`).
#[repr(C)]
pub struct RsQuads {
    tri: [*const setup::Tri; 8],
    x: [i32; 8],
    y: [i32; 8],
    count: u32,
    whole: u32,
}
impl RsQuads {
    fn spots(&self, samples: u32, sample: u32) -> target::Spots<'_> {
        target::Spots { x: &self.x, y: &self.y, whole: self.whole != 0, samples, sample }
    }
    /// # Safety
    /// The first `count` triangles are there.
    unsafe fn read(&self) -> pixels::Quads<'_> {
        let mut tri = [None; 8];
        for (to, tri) in tri.iter_mut().zip(self.tri).take(self.count as usize) {
            // SAFETY: the caller's word; the pointers past them may be to what is gone, and are not looked at.
            *to = unsafe { tri.as_ref() };
        }
        pixels::Quads { tri, x: self.x, y: self.y, count: self.count as usize, whole: self.whole != 0 }
    }
}

/// Memory a program reads and writes (cpu.hpp: `BufferView`). Other threads are at it at the same time, and so is whoever made
/// the program: every touch of it is one that may race. Outside it nothing is read or written, and what is read is 0.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Memory<'a> {
    data: *mut u8,
    bytes: u64,
    of: PhantomData<&'a [AtomicU8]>,
}
impl<'a> Memory<'a> {
    /// Of no bytes.
    pub const NONE: Self = Memory { data: core::ptr::null_mut(), bytes: 0, of: PhantomData };
    /// How long it is.
    pub fn bytes(self) -> u64 {
        self.bytes
    }
    /// It as things of `T`'s size, as many as are whole; none where none of them begins.
    #[inline(always)]
    fn things<T>(self) -> &'a [T] {
        let p = self.data.cast::<T>();
        if p.is_null() || !p.is_aligned() {
            return &[];
        }
        // SAFETY: inside what is there. (Of the three below alone: numbers of any bits, which other threads may change.)
        unsafe { slice::from_raw_parts(p, self.bytes as usize / size_of::<T>()) }
    }
    /// Its words, which other threads may change.
    #[inline(always)]
    pub fn words(self) -> &'a [AtomicU32] {
        self.things()
    }
    /// Its 16-bit numbers.
    #[inline(always)]
    pub fn pairs(self) -> &'a [AtomicU16] {
        self.things()
    }
    /// And its bytes.
    #[inline(always)]
    pub fn singles(self) -> &'a [AtomicU8] {
        self.things()
    }
    /// The `WORDS` words from byte `at` on, wherever a word begins, of which `bytes` are asked for: all 0 where one of those is
    /// not inside, and any that was not asked for may be.
    #[inline(always)]
    pub(crate) fn element<const WORDS: usize>(self, at: u64, bytes: u32) -> [u32; WORDS] {
        if at.checked_add(4 * WORDS as u64).is_some_and(|end| end <= self.bytes) {
            // SAFETY: inside what is there. (Of whoever writes it at the same time it holds what either made of it.)
            return unsafe { self.data.add(at as usize).cast::<[u32; WORDS]>().read_unaligned() };
        }
        let mut to = [0; WORDS];
        let end = at.saturating_add(u64::from(bytes));
        if let Some(from) = self.singles().get(at as usize..end as usize) {
            for (k, v) in from.iter().enumerate().take(4 * WORDS) {
                to[k / 4] |= u32::from(v.load(core::sync::atomic::Ordering::Relaxed)) << (8 * (k % 4));
            }
        }
        to
    }
}

/// How a rectangle is written from another (blit.hpp: `Way`).
#[allow(missing_docs)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Way { Copy, Turn, Nearest, Linear, First, Mean }
/// A rectangle of pixels and the one it is written from (blit.hpp: `Blit`). The two may be of one memory and overlap, so neither
/// is ever a slice.
#[derive(Debug)]
#[repr(C)]
pub struct Blit {
    from: *const u8,
    to: *mut u8,
    from_pitch: u64,
    to_pitch: u64,
    pub(crate) from_width: u32,
    pub(crate) from_height: u32,
    pub(crate) width: u32,
    pub(crate) height: u32,
    pub(crate) bpp: u32,
    pub(crate) samples: u32,
    pub(crate) turn: u32,
    format: u32,
    pub(crate) way: Way,
    /// 1: four bytes from 0 to 1, in any order; 2: four halves; 0: any other
    pub(crate) plain: u32,
}
impl Blit {
    /// Where `n` samples from `x` on of row `y` are, if they are all there.
    #[inline(always)]
    fn source(&self, x: u32, y: u32, n: u32) -> Option<*const u8> {
        let inside = u64::from(x) + u64::from(n) <= u64::from(self.from_width) * u64::from(self.samples) && y < self.from_height;
        inside.then(|| self.from.wrapping_add((u64::from(y).wrapping_mul(self.from_pitch) + u64::from(x) * u64::from(self.bpp)) as usize))
    }
    #[inline(always)]
    fn target(&self, x: u32, y: u32, n: u32) -> Option<*mut u8> {
        let inside = u64::from(x) + u64::from(n) <= u64::from(self.width) && y < self.height;
        inside.then(|| self.to.wrapping_add((u64::from(y).wrapping_mul(self.to_pitch) + u64::from(x) * u64::from(self.bpp)) as usize))
    }
    /// The `N` samples from `x` on of row `y` of what is read; `T` is of a sample's size.
    #[inline(always)]
    pub(crate) fn read<T: Copy + Default, const N: usize>(&self, x: u32, y: u32) -> [T; N] {
        match self.source(x, y, N as u32) {
            // SAFETY: inside the rectangle, as whoever made this promised it.
            Some(p) if size_of::<T>() == self.bpp as usize => unsafe { p.cast::<[T; N]>().read_unaligned() },
            _ => [T::default(); N],
        }
    }
    /// And into what is written.
    #[inline(always)]
    pub(crate) fn write<T: Copy, const N: usize>(&self, x: u32, y: u32, v: [T; N]) {
        if let Some(p) = self.target(x, y, N as u32).filter(|_| size_of::<T>() == self.bpp as usize) {
            // SAFETY: as above.
            unsafe { p.cast::<[T; N]>().write_unaligned(v) }
        }
    }
    /// `n` pixels as they are, to `x`, `y` from `u`, `v`.
    #[inline(always)]
    pub(crate) fn carry(&self, [x, y]: [u32; 2], [u, v]: [u32; 2], n: u32) {
        if let (Some(to), Some(from)) = (self.target(x, y, n), self.source(u, v, n)) {
            // SAFETY: as above, and the two may overlap.
            unsafe { core::ptr::copy(from, to, n as usize * self.bpp as usize) }
        }
    }
    /// The channels of the samples `x` of row `y`, by the format, `n` of them.
    pub(crate) fn texels(&self, x: &Row, y: u32, n: u32, out: &mut [Row; 4]) {
        let last = u64::from(self.from_width) * u64::from(self.samples);
        let (Some(row), true) = (self.source(0, y, 1), x.iter().all(|x| u64::from(*x) < last)) else { return };
        let (at, mask) = (x.map(|x| u64::from(x) * u64::from(self.bpp)), first_of(n));
        #[cfg(not(test))]
        {
            // SAFETY: samples that are there, and four rows.
            unsafe { arcturus_cpp_texels(self.format, row, at.as_ptr(), mask, out.as_mut_ptr()) }
        }
        #[cfg(test)]
        let _ = (row, at, mask, out, self.format);
    }
    /// Those of the `n` pixels from `x`, `y` on, 32 at most, written by the format.
    pub(crate) fn put_texels(&self, x: u32, y: u32, n: u32, texels: &[Row; 4]) {
        let n = n.min(32);
        let Some(first) = self.target(x, y, n) else { return };
        let mut at = [0; exec::LANES];
        at.iter_mut().zip(0..n).for_each(|(at, i)| *at = u64::from(i) * u64::from(self.bpp));
        #[cfg(not(test))]
        {
            // SAFETY: as above.
            unsafe { arcturus_cpp_put_texels(self.format, first, at.as_ptr(), first_of(n), 15, texels.as_ptr()) }
        }
        #[cfg(test)]
        let _ = (first, texels, first_of(n));
    }
}
// (cpu/texture.cpp: `decodeTexels`, `encodeTexels`)
#[cfg(not(test))]
unsafe extern "C" {
    fn arcturus_cpp_texels(format: u32, base: *const u8, at: *const u64, mask: u32, out: *mut Row);
    fn arcturus_cpp_put_texels(format: u32, base: *mut u8, at: *const u64, mask: u32, channels: u32, texels: *const Row);
}

/// What is drawn into: a level and slice of a texture, or a plane of one (target.hpp: `Target`). Whoever has it alone reads and
/// writes the pixels it is asked for.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Surface<'a> {
    data: *mut u8,
    pitch: u64,
    pub(crate) format: u32,
    pub(crate) bpp: u32,
    width: u32,
    height: u32,
    /// 1 for RGBA8Unorm, 2 for BGRA8Unorm, 5 and 6 for theirs of sRGB, 0 for others
    pub(crate) bytes: u32,
    range: u8,
    of: PhantomData<&'a mut [u8]>,
}
impl Surface<'_> {
    /// There is one.
    pub(crate) fn there(&self) -> bool {
        !self.data.is_null()
    }
    /// How far sample `s` of pixel `x`, `y` is, if it and the `n` - 1 samples after it are there.
    #[inline(always)]
    fn place(&self, [x, y]: [i32; 2], samples: u32, s: u32, n: u32) -> Option<u64> {
        // (what is below 0 is far past the end as well)
        let (x, y) = (u64::from(x as u32) * u64::from(samples) + u64::from(s), y as u32);
        let inside = x + u64::from(n) <= u64::from(self.width) * u64::from(samples) && y < self.height && !self.data.is_null();
        inside.then(|| u64::from(y).wrapping_mul(self.pitch).wrapping_add(x * u64::from(self.bpp)))
    }
    /// A sample, 0 where there is none; `T` is of its size.
    #[inline(always)]
    pub(crate) fn get<T: Copy + Default>(&self, at: [i32; 2], samples: u32, s: u32) -> T {
        match self.place(at, samples, s, 1) {
            // SAFETY: inside what C++ said is there.
            Some(at) if size_of::<T>() == self.bpp as usize => unsafe { self.data.add(at as usize).cast::<T>().read_unaligned() },
            _ => T::default(),
        }
    }
    #[inline(always)]
    pub(crate) fn put<T: Copy>(&mut self, at: [i32; 2], samples: u32, s: u32, v: T) {
        if let Some(at) = self.place(at, samples, s, 1).filter(|_| size_of::<T>() == self.bpp as usize) {
            // SAFETY: as above.
            unsafe { self.data.add(at as usize).cast::<T>().write_unaligned(v) }
        }
    }
    /// Eight pixels of a sample each in a row, and those of the three rows below, if they are all there.
    #[inline(always)]
    pub(crate) fn block<T: Copy>(&self, x: i32, y: i32) -> Option<[[T; 8]; 4]> {
        let first = self.place([x, y], 1, 0, 8).filter(|_| size_of::<T>() == self.bpp as usize && y as u32 + 3 < self.height)?;
        let mut at = first;
        Some([(); 4].map(|()| {
            // SAFETY: as above.
            let row = unsafe { self.data.add(at as usize).cast::<[T; 8]>().read_unaligned() };
            at = at.wrapping_add(self.pitch);
            row
        }))
    }
    #[inline(always)]
    pub(crate) fn put_block<T: Copy>(&mut self, x: i32, y: i32, rows: &[[T; 8]; 4]) {
        let Some(mut at) = self.place([x, y], 1, 0, 8).filter(|_| size_of::<T>() == self.bpp as usize && y as u32 + 3 < self.height) else { return };
        for row in rows {
            // SAFETY: as above.
            unsafe { self.data.add(at as usize).cast::<[T; 8]>().write_unaligned(*row) }
            at = at.wrapping_add(self.pitch);
        }
    }
    /// The bytes of the pixels from `from` up to `to` of row `y`; none if one is not there.
    pub(crate) fn row(&mut self, from: i32, to: i32, y: i32) -> &mut [u8] {
        let n = to.saturating_sub(from).max(0) as u32;
        match self.place([from, y], 1, 0, n) {
            // SAFETY: as above; the borrow is of the whole of this.
            Some(at) if from >= 0 => unsafe { slice::from_raw_parts_mut(self.data.add(at as usize), n as usize * self.bpp as usize) },
            _ => &mut [],
        }
    }
    /// The places of the lanes of `mask`, those that there are.
    #[inline(always)]
    pub(crate) fn places(&self, q: &target::Spots, mask: u32) -> Lanes {
        let mut to = Lanes { at: [0; exec::LANES], mask: 0 };
        let step = u64::from(q.samples) * u64::from(self.bpp);
        for (k, four) in to.at.as_chunks_mut::<4>().0.iter_mut().enumerate() {
            let (x, y) = (q.x[k % 8], q.y[k % 8]);
            // (nearly every quad is there whole: asked of its last pixel, and its first is no further)
            if x >= 0 && y >= 0 && self.place([x.wrapping_add(1), y.wrapping_add(1)], q.samples, q.sample, 1).is_some() {
                if let Some(at) = self.place([x, y], q.samples, q.sample, 1) {
                    let below = at.wrapping_add(self.pitch);
                    *four = [at, at.wrapping_add(step), below, below.wrapping_add(step)];
                    to.mask |= mask & (15 << (4 * k));
                }
                continue;
            }
            for (i, to_at) in four.iter_mut().enumerate().filter(|(i, _)| mask >> (4 * k + i) & 1 != 0) {
                if let Some(at) = self.place(q.lane(4 * k + i), q.samples, q.sample, 1) {
                    (*to_at, to.mask) = (at, to.mask | 1 << (4 * k + i));
                }
            }
        }
        to
    }
    /// The channels, by the format, of what is at `lanes`.
    #[allow(unused_variables)]
    pub(crate) fn texels(&self, lanes: &Lanes, out: &mut [[f32; 32]; 4]) {
        #[cfg(not(test))]
        if !self.data.is_null() {
            // SAFETY: samples that are there, and four rows. (`lanes` is this surface's: target.rs asks for no other)
            unsafe { arcturus_cpp_texels(self.format, self.data, lanes.at.as_ptr(), lanes.mask, out.as_mut_ptr().cast()) }
        }
    }
    /// And into them those of `channels`.
    #[allow(unused_variables)]
    pub(crate) fn put_texels(&mut self, lanes: &Lanes, channels: u32, texels: &[[f32; 32]; 4]) {
        #[cfg(not(test))]
        if !self.data.is_null() {
            // SAFETY: as above.
            unsafe { arcturus_cpp_put_texels(self.format, self.data, lanes.at.as_ptr(), lanes.mask, channels, texels.as_ptr().cast()) }
        }
    }
}
/// Where the lanes of a batch are in a [`Surface`], and which of them there are.
pub(crate) struct Lanes {
    at: [u64; exec::LANES],
    mask: u32,
}
/// The bytes of a pixel of `format`, which has no more than 16: the first lane of `texels`.
pub(crate) fn encode_one(format: u32, texels: &[[f32; 32]; 4]) -> [u8; 16] {
    #[allow(unused_mut)]
    let mut to = [0; 16];
    #[cfg(not(test))]
    // SAFETY: 16 bytes, of which one pixel is written.
    unsafe {
        arcturus_cpp_put_texels(format, to.as_mut_ptr(), [0; exec::LANES].as_ptr(), 1, 15, texels.as_ptr().cast());
    }
    #[cfg(test)]
    let _ = (format, texels);
    to
}
#[cfg(not(test))]
const WORDS: [u64; exec::LANES] = {
    let (mut at, mut i) = ([0; exec::LANES], 0);
    while i < exec::LANES {
        at[i] = 4 * i as u64;
        i += 1;
    }
    at
};
/// 32 texels of a `format` of four bytes as channels.
pub(crate) fn decode_words(format: u32, words: &[u32; 32], out: &mut [[f32; 32]; 4]) {
    #[cfg(not(test))]
    // SAFETY: 32 words, and four rows.
    unsafe {
        arcturus_cpp_texels(format, words.as_ptr().cast(), WORDS.as_ptr(), u32::MAX, out.as_mut_ptr().cast());
    }
    #[cfg(test)]
    let _ = (format, words, out);
}
/// And back, the ones of `channels`.
pub(crate) fn encode_words(format: u32, channels: u32, texels: &[[f32; 32]; 4], words: &mut [u32; 32]) {
    #[cfg(not(test))]
    // SAFETY: as above.
    unsafe {
        arcturus_cpp_put_texels(format, words.as_mut_ptr().cast(), WORDS.as_ptr(), u32::MAX, channels, texels.as_ptr().cast());
    }
    #[cfg(test)]
    let _ = (format, channels, texels, words);
}
/// Each byte of pixels of four through the table of its place in the pixel.
pub(crate) fn through(to: &[[u8; 256]; 4], pixels: &mut [u8]) {
    #[allow(unused_mut)]
    let mut rest = pixels;
    #[cfg(target_arch = "aarch64")]
    {
        use core::arch::aarch64::{uint8x16_t, uint8x16x4_t, vdupq_n_u8, vld1q_u8_x4, vld4q_u8, vqtbl4q_u8, vqtbx4q_u8, vst4q_u8, vsubq_u8};
        let (sixteens, last) = rest.as_chunks_mut::<64>();
        // SAFETY: as in [`fused`]; 256 bytes are read of each table, 64 read and written of each of the pixels'.
        unsafe {
            let tables = [0, 1, 2, 3].map(|c| [0, 64, 128, 192].map(|at| vld1q_u8_x4(to[c].as_ptr().add(at))));
            let next = vdupq_n_u8(64);
            // (an index past a table's 64 leaves what the last one gave)
            let look = |t: &[uint8x16x4_t; 4], x: uint8x16_t| {
                let (b, c, d) = (vsubq_u8(x, next), vsubq_u8(x, vdupq_n_u8(128)), vsubq_u8(x, vdupq_n_u8(192)));
                vqtbx4q_u8(vqtbx4q_u8(vqtbx4q_u8(vqtbl4q_u8(t[0], x), t[1], b), t[2], c), t[3], d)
            };
            for sixteen in sixteens {
                let p = vld4q_u8(sixteen.as_ptr());
                let p = uint8x16x4_t(look(&tables[0], p.0), look(&tables[1], p.1), look(&tables[2], p.2), look(&tables[3], p.3));
                vst4q_u8(sixteen.as_mut_ptr(), p);
            }
        }
        rest = last;
    }
    for pixel in rest.as_chunks_mut::<4>().0 {
        pixel.iter_mut().zip(to).for_each(|(byte, to)| *byte = to[usize::from(*byte)]);
    }
}

/// The lowest `n` bits.
fn first_of(n: u32) -> u32 {
    u32::MAX.checked_shl(n).map_or(u32::MAX, |above| !above)
}

/// How a format is read by a short way of its own, or that it is in two planes (cpu.hpp: `Plain`).
#[allow(missing_docs)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum Plain { None, Rgba, Bgra, Red, Alpha, Halves, Planes }
/// A level of a texture (core/texture.hpp: `TextureLevel`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Level {
    offset: u64,
    pitch: u64,
    /// in texels
    pub width: u32,
    /// and down
    pub height: u32,
}
/// A texture as the processor reads it (cpu.hpp: `TextureView`). Only C++ makes one, and it promises that every texel of every
/// level and slice is there, or that there is no texture.
#[derive(Clone, Copy)]
#[repr(C)]
pub struct Texture<'a> {
    data: *mut u8,
    format: u32,
    pub(crate) kind: u32,
    texel_bytes: u32,
    pub(crate) width: u32,
    pub(crate) height: u32,
    pub(crate) depth: u32,
    pub(crate) levels: u32,
    pub(crate) samples: u32,
    block: [u32; 2],
    slice_bytes: u64,
    pub(crate) swizzle: [u8; 4],
    level: [Level; 16],
    chroma: *const u8,
    chroma_pitch: u32,
    pub(crate) plain: Plain,
    pub(crate) integer: bool,
    pub(crate) alpha: bool,
    of: PhantomData<&'a [AtomicU8]>,
}
/// Where the texels of a batch are, for the lanes that have one. [`Texture::put`] alone writes it.
pub struct Places {
    /// (written in the lanes of `lanes`, which alone are read)
    at: [MaybeUninit<u64>; exec::LANES],
    lanes: u32,
}
impl Default for Places {
    #[inline(always)]
    fn default() -> Self {
        Places { at: [MaybeUninit::uninit(); exec::LANES], lanes: 0 }
    }
}
impl Places {
    /// Those that have one.
    pub(crate) fn lanes(&self) -> u32 {
        self.lanes
    }
}
/// Four texels a lane, of level 0 of a texture. [`Four::at`] alone says which, and every one of them is there.
pub(crate) struct Four<'t, 'a> {
    of: &'t Texture<'a>,
    /// whether what follows has been written (zeroing it first took as long as the reading)
    there: bool,
    /// where the upper row and the lower begin
    row: [[MaybeUninit<[u64; 4]>; exec::LANES / 4]; 2],
    /// the left texel and the right
    x: [[MaybeUninit<[u32; 4]>; exec::LANES / 4]; 2],
    /// every lane's right texel is the one after its left
    pub(crate) beside: bool,
}
impl<'t, 'a> Four<'t, 'a> {
    /// Of `t`, and none yet.
    #[inline(always)]
    pub(crate) fn of(t: &'t Texture<'a>) -> Self {
        Four { of: t, there: false, row: [[MaybeUninit::uninit(); exec::LANES / 4]; 2], x: [[MaybeUninit::uninit(); exec::LANES / 4]; 2], beside: false }
    }
    /// Those from `x`, `y` of `slice`, right and down, all held to what is there. False where nothing is, or where a row or a
    /// slice is of more bytes than a word says.
    #[inline(always)]
    pub(crate) fn at(&mut self, slice: &Row, x: &[i32; exec::LANES], y: &[i32; exec::LANES]) -> bool {
        let t = self.of;
        let l = &t.level[0];
        let last = |n: u32| n.wrapping_sub(1).min(i32::MAX as u32) as i32;
        let (right, bottom, deepest) = (last(l.width), last(l.height), last(t.depth));
        let (pitch, deep) = (l.pitch as u32, t.slice_bytes as u32);
        let all = l.width != 0 && l.height != 0 && t.depth != 0 && u64::from(pitch) == l.pitch && u64::from(deep) == t.slice_bytes;
        let mut past = 0;
        for four in 0..exec::LANES / 4 {
            let at = 4 * four;
            let (x0, x1, edge) = within([x[at], x[at + 1], x[at + 2], x[at + 3]], right);
            let (y0, y1, _) = within([y[at], y[at + 1], y[at + 2], y[at + 3]], bottom);
            let (slice, ..) = within([slice[at] as i32, slice[at + 1] as i32, slice[at + 2] as i32, slice[at + 3] as i32], deepest);
            past |= edge;
            self.x[0][four].write(x0);
            self.x[1][four].write(x1);
            self.row[0][four].write(strides(l.offset, [slice, [deep; 4]], [y0, [pitch; 4]]));
            self.row[1][four].write(strides(l.offset, [slice, [deep; 4]], [y1, [pitch; 4]]));
        }
        self.beside = past >= 0;
        self.there = all && t.is_there();
        self.there
    }
    /// Where texel `n` is in lanes 4 * `four` on: the upper left, the upper right, and those below. None where a texel is not of
    /// `bytes`.
    #[inline(always)]
    fn places(&self, n: usize, four: usize, bytes: usize) -> Option<[*const u8; 4]> {
        if !self.there || self.of.texel_bytes as usize != bytes {
            return None;
        }
        // SAFETY: `at` wrote all of both before it said they are there.
        let (row, x) = unsafe { (self.row[n / 2 % 2][four].assume_init(), self.x[n % 2][four].assume_init()) };
        let place = |i: usize| self.of.data.wrapping_add(row[i] as usize).wrapping_add(bytes * x[i] as usize).cast_const();
        Some([place(0), place(1), place(2), place(3)])
    }
    /// Texel `n` in those lanes.
    #[inline(always)]
    pub(crate) fn read<T: Copy + Default>(&self, n: usize, four: usize) -> [T; 4] {
        match self.places(n, four, size_of::<T>()) {
            // SAFETY: texels that are there. (One that is drawn into while it is read holds what either made of it, which Metal
            // leaves to whoever does that.)
            Some([a, b, c, d]) => unsafe { [a.cast::<T>().read_unaligned(), b.cast::<T>().read_unaligned(), c.cast::<T>().read_unaligned(), d.cast::<T>().read_unaligned()] },
            None => [T::default(); 4],
        }
    }
    /// All four, of four bytes and each two side by side, read two at once.
    #[inline(always)]
    pub(crate) fn pairs(&self, four: usize) -> [[u32; 4]; 4] {
        match (self.places(0, four, 4), self.places(2, four, 4)) {
            (Some(up), Some(low)) if self.beside => {
                // SAFETY: as above, and the ones after them.
                let ((a, b), (c, d)) = unsafe { (apart(up.map(|p| p.cast())), apart(low.map(|p| p.cast()))) };
                [a, b, c, d]
            }
            _ => [[0; 4]; 4],
        }
    }
}
impl<'a> Texture<'a> {
    /// Whether anything is bound.
    #[inline(always)]
    pub(crate) fn is_there(&self) -> bool {
        !self.data.is_null()
    }
    #[inline(always)]
    pub(crate) fn level(&self, n: u32) -> &Level {
        &self.level[n as usize % 16]
    }
    /// Eight texels of four bytes in a row, and those of the three rows below: a block of pixels' own. None where one is not there.
    #[inline(always)]
    pub(crate) fn block(&self, slice: u32, x: u32, y: u32) -> Option<[[u32; 8]; 4]> {
        let l = &self.level[0];
        let inside = |at: u32, size: u32, all: u32| all >= size && at <= all - size;
        if self.data.is_null() || self.texel_bytes != 4 || slice >= self.depth || !inside(x, 8, l.width) || !inside(y, 4, l.height) {
            return None;
        }
        let of = |n: u32, each: u64| u64::from(n).wrapping_mul(each);
        let first = l.offset.wrapping_add(of(slice, self.slice_bytes)).wrapping_add(of(x, 4));
        let mut rows = [[0; 8]; 4];
        for (y, row) in (y..).zip(&mut rows) {
            // SAFETY: as above.
            *row = unsafe { self.data.add(first.wrapping_add(of(y, l.pitch)) as usize).cast::<[u32; 8]>().read_unaligned() };
        }
        Some(rows)
    }
    /// Lane `i` at texel `x`, `y` of `slice` in a level, and one of its samples; at none where there is no such.
    #[inline(always)]
    pub(crate) fn put(&self, to: &mut Places, i: usize, level: u32, [x, y, slice, sample]: [u32; 4]) {
        let l = self.level(level);
        if level < self.levels && x < l.width && y < l.height && slice < self.depth && sample < self.samples {
            let of = |n: u32, each: u64| u64::from(n).wrapping_mul(each);
            let across = of(x, u64::from(self.samples)).wrapping_add(u64::from(sample)).wrapping_mul(u64::from(self.texel_bytes));
            to.at[i % exec::LANES].write(l.offset.wrapping_add(of(slice, self.slice_bytes)).wrapping_add(of(y, l.pitch)).wrapping_add(across));
            to.lanes |= 1 << (i % exec::LANES);
        }
    }
    /// The texels at those places, which [`Texture::put`] of this texture found. (cpu/texture.cpp: `decodeTexels`)
    pub(crate) fn decode(&self, at: &Places, out: &mut [Row; 4]) {
        #[cfg(not(test))]
        {
            unsafe extern "C" {
                fn arcturus_cpp_decode(t: *const Texture, at: *const u64, mask: u32, out: *mut Row);
            }
            // SAFETY: C++ reads the places of those lanes and the texture there, and writes four rows.
            unsafe { arcturus_cpp_decode(self, at.at.as_ptr().cast(), at.lanes, out.as_mut_ptr()) }
        }
        #[cfg(test)]
        let _ = (at, out, self.format);
    }
    /// And into them. (`encodeTexels`)
    pub(crate) fn encode(&self, at: &Places, texels: &[Row; 4]) {
        #[cfg(not(test))]
        if self.is_there() {
            unsafe extern "C" {
                fn arcturus_cpp_encode(t: *const Texture, at: *const u64, mask: u32, texels: *const Row);
            }
            // SAFETY: C++ writes the texture there and reads four rows.
            unsafe { arcturus_cpp_encode(self, at.at.as_ptr().cast(), at.lanes, texels.as_ptr()) }
        }
        #[cfg(test)]
        let _ = (at, texels);
    }
    /// The two of a texture in planes, each a texture: its brightness, and its colour at half the size. (cpu/sample.cpp: `planesOf`)
    pub(crate) fn planes(&self) -> [Texture<'a>; 2] {
        #[allow(unused_mut)]
        let mut two = [*self; 2];
        #[cfg(not(test))]
        {
            unsafe extern "C" {
                fn arcturus_cpp_planes(t: *const Texture, two: *mut Texture);
            }
            // SAFETY: C++ writes both.
            unsafe { arcturus_cpp_planes(self, two.as_mut_ptr()) }
        }
        #[cfg(test)]
        let _ = (self.chroma, self.chroma_pitch, self.block);
        two
    }
}
/// How a texture is read, as it was asked for (core/texture.hpp: `SamplerDesc`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Sampler {
    pub(crate) min: u32,
    pub(crate) mag: u32,
    pub(crate) mip: u32,
    pub(crate) address: [u32; 3],
    pub(crate) normalized: bool,
    pub(crate) lod_min: f32,
    pub(crate) lod_max: f32,
    anisotropy: u32,
    pub(crate) compare: u32,
    pub(crate) border: u32,
}
/// What a stage's program is given (cpu.hpp: `Environment`), as far as it is looked at here.
#[repr(C)]
struct Environment<'a> {
    uniforms: [Memory<'a>; program::BUFFERS as usize],
    storages: [Memory<'a>; program::BUFFERS as usize],
    textures: [Texture<'a>; program::TEXTURES as usize],
    samplers: [Sampler; program::TEXTURES as usize],
}

/// A branch or a loop a batch is in (cpu.hpp: `Batch::Frame`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Frame {
    /// the lanes that take the other side, or go on with the loop's next turn
    pub other: u32,
    /// those that meet after it
    pub joined: u32,
    /// not 0: it is a loop
    pub turns: u32,
}
/// A triangle's varyings: as many of each as the draw's stage reads (cpu.hpp: `VaryingSource`).
#[derive(Clone, Copy)]
#[repr(C)]
struct Corners {
    at: [*const f32; 3],
    flat: *const f32,
}
type Row = [u32; exec::LANES];
type Shares = [f32; exec::LANES];
/// 32 lanes of a program on their way (cpu.hpp: `Batch`). Only C++ makes one, and it promises: the program was verified and is one
/// that may run as what this is a batch of; its slots, its scratch and whatever such a program may ask for are there; and
/// nobody else is at them meanwhile, but at the memory.
#[repr(C, align(64))]
pub struct Batch<'a> {
    words: *const u32,
    slots: *const exec::Lanes,
    env: *const Environment<'a>,
    shared: *mut u8,
    shared_bytes: u32,
    scratch: *mut u8,
    pub(crate) active: u32,
    pub(crate) covered: u32,
    pub(crate) killed: u32,
    system: *const Row,
    attributes: *const Row,
    outputs: *const exec::Lanes,
    quads: [Corners; 8],
    shares: [*const Shares; 4],
    right: [*const Shares; 4],
    down: [*const Shares; 4],
    targets: *const Row,
    pub(crate) one: bool,
    pub(crate) pc: u32,
    pub(crate) mask: u32,
    pub(crate) depth: u32,
    pub(crate) turns: u32,
    pub(crate) frames: [Frame; program::DEPTH],
}
impl Batch<'_> {
    const NONE: Self = Batch {
        words: ptr::null(),
        slots: ptr::null(),
        env: ptr::null(),
        shared: ptr::null_mut(),
        shared_bytes: 0,
        scratch: ptr::null_mut(),
        active: 0,
        covered: !0,
        killed: 0,
        system: ptr::null(),
        attributes: ptr::null(),
        outputs: ptr::null(),
        quads: [Corners { at: [ptr::null(); 3], flat: ptr::null() }; 8],
        shares: [ptr::null(); 4],
        right: [ptr::null(); 4],
        down: [ptr::null(); 4],
        targets: ptr::null(),
        one: false,
        pc: 0,
        mask: 0,
        depth: 0,
        turns: 0,
        frames: [Frame { other: 0, joined: 0, turns: 0 }; program::DEPTH],
    };
    /// From the beginning of what is the same for all of its work.
    fn preamble(&mut self) {
        (self.pc, self.active, self.mask, self.depth, self.turns) = (program::HEADER as u32, !0, !0, 0, 0);
        exec::run(self);
    }
    /// From the beginning of what is run for each, the first `count` lanes.
    fn start(&mut self, count: usize) {
        let active = if count >= exec::LANES { !0 } else { (1 << count) - 1 };
        self.pc = self.header()[4];
        (self.active, self.covered, self.mask, self.depth, self.turns, self.killed) = (active, active, active, 0, 0, 0);
    }
}
// SAFETY, for all of them: what C++ promised of a batch; and a number is held to how many there are, here or by the program's check.
impl<'a> Batch<'a> {
    fn header(&self) -> &'a [u32; program::HEADER] {
        unsafe { &*self.words.cast() }
    }
    /// The program, header and all.
    pub(crate) fn code(&self) -> &'a [u32] {
        unsafe { given(self.words, self.header()[2] as usize) }
    }
    pub(crate) fn slots(&self) -> &'a [exec::Lanes] {
        unsafe { given(self.slots, self.header()[3] as usize) }
    }
    /// Its constant data, and how many bytes of it there are.
    pub(crate) fn constants(&self) -> (&'a [u32], u32) {
        let h = self.header();
        (&self.code()[h[5] as usize..], h[6])
    }
    #[inline(always)]
    pub(crate) fn uniform(&self, n: u32) -> Memory<'a> {
        unsafe { (&*self.env).uniforms[n as usize] }
    }
    #[inline(always)]
    pub(crate) fn storage(&self, n: u32) -> Memory<'a> {
        unsafe { (&*self.env).storages[n as usize] }
    }
    pub(crate) fn shared(&self) -> Memory<'a> {
        Memory { data: self.shared, bytes: u64::from(self.shared_bytes), of: PhantomData }
    }
    /// The lanes' own memory, one after another, and how much each has.
    pub(crate) fn scratch(&self) -> (Memory<'a>, u32) {
        let each = self.header()[7];
        (Memory { data: self.scratch, bytes: exec::LANES as u64 * u64::from(each), of: PhantomData }, each)
    }
    pub(crate) fn system(&self, n: u32) -> &'a Row {
        unsafe { &*self.system.add(n as usize) }
    }
    pub(crate) fn attribute(&self, n: u32) -> &'a Row {
        unsafe { &*self.attributes.add(n as usize) }
    }
    pub(crate) fn target(&self, n: u32) -> &'a Row {
        unsafe { &*self.targets.add(n as usize) }
    }
    pub(crate) fn output(&self, n: u32) -> &'a exec::Lanes {
        unsafe { &*self.outputs.add(n as usize) }
    }
    pub(crate) fn view(&self, n: u32) -> &'a Texture<'a> {
        unsafe { &(&*self.env).textures[n as usize] }
    }
    pub(crate) fn sampler(&self, n: u32) -> &'a Sampler {
        unsafe { &(&*self.env).samplers[n as usize] }
    }
    /// The quad that speaks for `q`: the first, where all are of one triangle.
    #[inline(always)]
    fn quad(&self, q: usize) -> usize {
        if self.one { 0 } else { q }
    }
    /// Varying `which` at the three corners of the triangle quad `q` is of.
    #[inline(always)]
    pub(crate) fn corners(&self, q: usize, which: u32) -> [f32; 3] {
        self.quads[self.quad(q)].at.map(|v| unsafe { *v.add(which as usize) })
    }
    /// And at the one that speaks for all of it.
    pub(crate) fn flat(&self, q: usize, which: u32) -> f32 {
        unsafe { *self.quads[self.quad(q)].flat.add(which as usize) }
    }
    /// The second corner's share at each lane and the third's, with the perspective (0, 1) and linear in the window (2, 3).
    #[inline(always)]
    pub(crate) fn share(&self, n: usize) -> &'a Shares {
        unsafe { &*self.shares[n] }
    }
    /// What each gains a pixel to the right.
    pub(crate) fn right(&self, n: usize) -> &'a Shares {
        unsafe { &*self.right[n] }
    }
    /// And a pixel down.
    pub(crate) fn down(&self, n: usize) -> &'a Shares {
        unsafe { &*self.down[n] }
    }
}

/// [`exec::run`].
///
/// # Safety
/// `b` is a batch of which all is so that [`Batch`] says, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_run(b: *mut Batch) -> u32 {
    // SAFETY: the caller's word.
    unsafe { exec::run(&mut *b) as u32 }
}

/// A pass, as its tiles see it (tile.hpp: `Pass`).
#[repr(C)]
pub struct Pass<'a> {
    pub(crate) color: [Surface<'a>; 8],
    pub(crate) depth: Surface<'a>,
    pub(crate) stencil: Surface<'a>,
    pub(crate) width: u32,
    pub(crate) height: u32,
    pub(crate) samples: u32,
    pub(crate) short_ways: bool,
    pub(crate) watched: bool,
}
/// A draw, as they do (tile.hpp: `Draw`).
#[repr(C)]
pub struct Draw<'a> {
    words: *const u32,
    env: *const Environment<'a>,
    pub(crate) varyings: Span<'a, u32>,
    pub(crate) systems: u64,
    pub(crate) counter: Option<&'a AtomicU64>,
    pub(crate) name: Option<&'a u8>,
    pub(crate) blend: [blend::How; 8],
    pub(crate) tests: depth::Tests,
    pub(crate) low: f32,
    pub(crate) high: f32,
    pub(crate) is: u32,
    pub(crate) lands: u32,
    pub(crate) to_one: u32,
    pub(crate) hides: u32,
}
/// A triangle of it that reaches the tile (tile.hpp: `Item`).
#[repr(C)]
pub struct Item<'a> {
    pub(crate) draw: &'a Draw<'a>,
    pub(crate) tri: &'a setup::Tri,
}
/// What a fragment stage leaves (cpu.hpp: `kOutColors` and on).
#[repr(C)]
pub(crate) struct Outputs {
    pub(crate) colours: [target::Colour; 8],
    pub(crate) second: target::Colour,
    pub(crate) depth: Shares,
    stencil: Row,
    pub(crate) mask: Row,
    spare: Row,
}
const _: () = assert!(size_of::<Outputs>() == 40 * size_of::<Row>());

/// A fragment stage and what it works with: a batch that is always of its own rows. Its draws are ones C++ has verified the
/// programs of, and its slots and scratch as large as any of those asks for.
#[repr(C)]
pub(crate) struct Stage<'a> {
    batch: Batch<'a>,
    pub(crate) values: pixels::Values,
    /// the shares are the same with the perspective as without: [`pixels::Values::correct`] is not what is read
    pub(crate) level: bool,
    systems: [Row; program::SYSTEMS as usize],
    pub(crate) targets: [target::Colour; 8],
    pub(crate) outputs: Outputs,
}
impl<'a> Vertices<'a> {
    /// Which vertices they are, less the base; none: they follow `first_vertex`.
    pub(crate) fn named(&self) -> &'a [u32] {
        // SAFETY: C++ names as many as an instance has, or none.
        unsafe { given(self.named, self.per_instance as usize) }
    }
}
/// Where the vertices of one run are left: the position, the size, the clip distances and the varyings.
pub(crate) struct Kept {
    to: [*mut u32; 4],
    first: u64,
    last: u64,
}
impl Kept {
    /// Room for `channels` words of each of `count` vertices from `first` on; `None` where the stage leaves none.
    pub(crate) fn room(&mut self, which: usize, channels: usize, first: u64, count: usize) -> Option<&mut [u32]> {
        let to = self.to[which];
        if to.is_null() || first < self.first || first + count as u64 > self.last {
            return None;
        }
        // SAFETY: C++ gave room for all of them, and no other run has these.
        Some(unsafe { slice::from_raw_parts_mut(to.add(first as usize * channels), count * channels) })
    }
}
impl<'a> Stage<'a> {
    /// # Safety
    /// `slots` and `scratch` are as this says, and nobody else's.
    #[inline(always)]
    unsafe fn new(slots: *const exec::Lanes, scratch: *mut u8) -> Self {
        let mut stage = Stage {
            batch: Batch { slots, scratch, ..Batch::NONE },
            values: pixels::Values { line: [[0.0; 32]; 2], correct: [[0.0; 32]; 2], w: [0.0; 32], right: [[0.0; 32]; 4], down: [[0.0; 32]; 4] },
            level: false,
            systems: [[0; 32]; program::SYSTEMS as usize],
            targets: [[[0.0; 32]; 4]; 8],
            outputs: Outputs { colours: [[[0.0; 32]; 4]; 8], second: [[0.0; 32]; 4], depth: [0.0; 32], stencil: [0; 32], mask: [0; 32], spare: [0; 32] },
        };
        number(&mut stage.systems);
        stage
    }
    /// The vertices' shares, 1 / w, and the numbers of the pipeline, to be written.
    pub(crate) fn parts(&mut self) -> (&[Shares; 2], &Shares, &mut [Row; program::SYSTEMS as usize]) {
        let v = &self.values;
        (if self.level { &v.line } else { &v.correct }, &v.w, &mut self.systems)
    }
    /// From here on it is `d`'s, and what is the same for all of `d` is worked out.
    pub(crate) fn take(&mut self, d: &Draw<'a>) {
        (self.batch.words, self.batch.env) = (d.words, d.env);
        self.go(program::HEADER as u32, !0);
    }
    /// The triangles its quads are of; the first alone where `q` is a block of one, which [`Stage::run`] is to be told.
    #[inline(always)]
    pub(crate) fn of(&mut self, q: &pixels::Quads) {
        let n = if q.whole { 1 } else { q.count };
        for (to, t) in self.batch.quads.iter_mut().zip(q.tri.iter().take(n).flatten()) {
            *to = Corners { at: t.at, flat: t.flat };
        }
    }
    /// Its program over the lanes of `active`, of which those of `covered` may write memory; `one`: all are of one triangle.
    /// The lanes it discarded.
    pub(crate) fn run(&mut self, active: u32, covered: u32, one: bool) -> u32 {
        (self.batch.covered, self.batch.one, self.batch.killed) = (covered, one, 0);
        self.go(self.batch.header()[4], active);
        self.batch.killed
    }
    #[inline(always)]
    fn go(&mut self, pc: u32, active: u32) {
        let (b, v) = (&mut self.batch, &self.values);
        (b.pc, b.active, b.mask, b.depth, b.turns) = (pc, active, active, 0, 0);
        // (where its rows are now: it may have moved since it last ran)
        let shares = if self.level { &v.line } else { &v.correct };
        b.shares = [&raw const shares[0], &raw const shares[1], &raw const v.line[0], &raw const v.line[1]];
        b.right = [&raw const v.right[0], &raw const v.right[1], &raw const v.right[2], &raw const v.right[3]];
        b.down = [&raw const v.down[0], &raw const v.down[1], &raw const v.down[2], &raw const v.down[3]];
        b.system = self.systems.as_ptr();
        b.targets = self.targets.as_ptr().cast();
        b.outputs = (&raw mut self.outputs).cast_const().cast();
        while exec::run(b) as u32 != 0 {}
    }
}
type Systems = [Row; program::SYSTEMS as usize];
/// Which lane each is, and of how many.
fn number(systems: &mut Systems) {
    systems[program::system::LANE].iter_mut().zip(0..).for_each(|(lane, i)| *lane = i);
    systems[program::system::LANES] = [exec::LANES as u32; exec::LANES];
}

/// A draw's vertices (vertices.hpp: `Draw`).
#[repr(C)]
pub struct Vertices<'a> {
    words: *const u32,
    env: *const Environment<'a>,
    pub(crate) fetches: Span<'a, attributes::Attribute<'a>>,
    named: *const u32,
    left: [*mut u32; 4],
    total: u64,
    pub(crate) per_instance: u32,
    pub(crate) stride: u32,
    pub(crate) first_vertex: u32,
    pub(crate) base_vertex: u32,
    pub(crate) base_instance: u32,
    pad: u32,
}
/// What a worker has for them (vertices.hpp: `Rows`).
#[repr(C)]
pub struct VertexRows {
    pub(crate) systems: Systems,
    pub(crate) given: [Row; 4 * program::ATTRIBUTES as usize],
    pub(crate) outputs: [Row; program::out::ALL as usize],
}
/// A vertex stage and what it works with: its program is one C++ has verified, and its slots and scratch as large as that asks
/// for.
pub(crate) struct VertexStage<'a, 'r> {
    batch: Batch<'a>,
    rows: &'r mut VertexRows,
}
impl VertexStage<'_, '_> {
    /// Its rows cleared, and the numbers of the pipeline to be written before [`VertexStage::preamble`].
    pub(crate) fn begin(&mut self) -> &mut Systems {
        self.rows.systems = [[0; exec::LANES]; program::SYSTEMS as usize];
        self.rows.outputs = [[0; exec::LANES]; program::out::ALL as usize];
        number(&mut self.rows.systems);
        &mut self.rows.systems
    }
    pub(crate) fn rows(&mut self) -> &mut VertexRows {
        self.rows
    }
    fn point(&mut self) -> &mut Batch<'_> {
        let (b, r) = (&mut self.batch, &mut *self.rows);
        (b.system, b.attributes) = (r.systems.as_ptr(), r.given.as_ptr());
        b.outputs = r.outputs.as_mut_ptr().cast_const().cast();
        // SAFETY: the same batch, for as long as it is lent.
        unsafe { &mut *(&raw mut self.batch).cast() }
    }
    /// What is the same for all of the draw.
    pub(crate) fn preamble(&mut self) {
        self.point().preamble();
    }
    /// The stage over the first `count` lanes.
    pub(crate) fn run(&mut self, count: usize) {
        let b = self.point();
        b.start(count);
        while exec::run(b) as u32 != 0 {}
    }
}
/// [`vertices::shade`].
///
/// # Safety
/// `d` is there with all it names, `total` vertices to be written among it, of which nobody else touches those from `first` up to
/// `last` meanwhile; the rest is as large as the program asks for, and nobody else's.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_vertices(
    d: *const Vertices,
    first: u64,
    last: u64,
    slots: *const exec::Lanes,
    scratch: *mut u8,
    rows: *mut VertexRows,
    fresh: bool,
) {
    // SAFETY: the caller's word.
    unsafe {
        let d = &*d;
        let mut stage = VertexStage { batch: Batch { words: d.words, env: d.env, slots, scratch, ..Batch::NONE }, rows: &mut *rows };
        let mut kept = Kept { to: d.left, first, last: last.min(d.total) };
        vertices::shade(d, first, last, &mut stage, &mut kept, fresh);
    }
}

/// A dispatch (groups.hpp: `Dispatch`).
#[repr(C)]
pub struct Dispatch<'a> {
    words: *const u32,
    env: *const Environment<'a>,
    shape: groups::Shape,
}
/// The batches of a group that run together, each with slots, numbers of the pipeline and scratch of its own, and the group's
/// memory.
pub(crate) struct Team<'a, 'r> {
    of: &'r Dispatch<'a>,
    slots: *const exec::Lanes,
    scratch: *mut u8,
    shared: *mut u8,
    batches: &'r mut [MaybeUninit<Batch<'a>>],
    systems: &'r mut [Systems],
}
impl Team<'_, '_> {
    /// Batch `b` made, `still` having written the numbers of the pipeline that stay, and what is the same for all of the
    /// dispatch worked out.
    pub(crate) fn begin(&mut self, b: usize, still: impl FnOnce(&mut [Row])) {
        let systems = &mut self.systems[b];
        *systems = [[0; exec::LANES]; program::SYSTEMS as usize];
        number(systems);
        still(systems);
        let (words, env, shared_bytes) = (self.of.words, self.of.env, self.of.shape.shared_bytes);
        // SAFETY: a verified program has a header; and C++ gave slots and scratch for each batch that it gave room for.
        let (slots, scratch) = unsafe {
            let h = &*words.cast::<[u32; program::HEADER]>();
            (self.slots.add(b * h[3] as usize), self.scratch.add(b * exec::LANES * h[7] as usize))
        };
        let batch = self.batches[b].write(Batch { words, env, slots, scratch, shared: self.shared, shared_bytes, system: systems.as_ptr(), ..Batch::NONE });
        batch.preamble();
    }
    pub(crate) fn systems(&mut self, b: usize) -> &mut [Row] {
        &mut self.systems[b]
    }
    #[inline(always)]
    fn batch(&mut self, b: usize) -> &mut Batch<'_> {
        let system = self.systems[b].as_ptr();
        // SAFETY: [`Team::begin`] has made it, on this run or on the one before that C++ says there was; lent as what it is.
        let batch = unsafe { &mut *self.batches[b].as_mut_ptr().cast::<Batch>() };
        batch.system = system;
        batch
    }
    pub(crate) fn start(&mut self, b: usize, count: usize) {
        self.batch(b).start(count);
    }
    /// On from where batch `b` is: whether it is at its end, and not at a barrier.
    pub(crate) fn run(&mut self, b: usize) -> bool {
        exec::run(self.batch(b)) as u32 == 0
    }
    pub(crate) fn clear_shared(&mut self) {
        if self.of.shape.shared_bytes != 0 {
            // SAFETY: as many bytes as C++ gave, and no batch runs.
            unsafe { self.shared.write_bytes(0, self.of.shape.shared_bytes as usize) }
        }
    }
}
/// What a worker has for it (groups.hpp: `Room`).
#[repr(C)]
pub struct TeamRoom<'a> {
    slots: *const exec::Lanes,
    systems: *mut Systems,
    scratch: *mut u8,
    shared: *mut u8,
    batches: *mut MaybeUninit<Batch<'a>>,
    fresh: bool,
}
/// [`groups::run`].
///
/// # Safety
/// `d` and `plan` are there with all they name, `room` has what groups.hpp says for as many batches as are together, and nobody
/// else has it; without `fresh`, the last to have it was a run of this dispatch.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_groups(d: *const Dispatch, plan: *const groups::Plan, first: u64, last: u64, room: *const TeamRoom) {
    // SAFETY: the caller's word.
    unsafe {
        let (of, plan, room) = (&*d, &*plan, &*room);
        let together = plan.together as usize;
        let (batches, systems) = (given_mut(room.batches.cast(), together), given_mut(room.systems, together));
        let mut team = Team { of, slots: room.slots, scratch: room.scratch, shared: room.shared, batches, systems };
        groups::run(&of.shape, plan, first, last, &mut team, room.fresh);
    }
}
/// Whether the words `which` of a vertex are the same at every corner of `t`, and come out of the plane's equation as they went
/// in: what is no number, an infinity and -0 do not.
pub(crate) fn one_colour(t: &setup::Tri, which: &[u32]) -> bool {
    which.iter().all(|which| {
        // SAFETY: a triangle has as many as the stage it is drawn with reads, and C++ makes the list of those.
        let [a, b, c, flat] = [t.at[0], t.at[1], t.at[2], t.flat].map(|at| unsafe { at.cast::<u32>().add(*which as usize).read() });
        a == b && a == c && a == flat && a & 0x7f80_0000 != 0x7f80_0000 && a != 0x8000_0000
    })
}
/// A wash for each colour of a pass, those that were made. (They are large, and most draws have none: nobody clears them)
pub(crate) struct Washes {
    made: u32,
    of: [MaybeUninit<target::Wash>; 8],
}
impl Washes {
    #[inline(always)]
    pub(crate) fn none() -> Self {
        Washes { made: 0, of: [const { MaybeUninit::uninit() }; 8] }
    }
    pub(crate) fn forget(&mut self) {
        self.made = 0;
    }
    #[inline(always)]
    pub(crate) fn get(&self, k: usize) -> Option<&target::Wash> {
        // SAFETY: made means written.
        (self.made >> k & 1 != 0).then(|| unsafe { self.of[k].assume_init_ref() })
    }
    /// One to be made anew.
    pub(crate) fn fresh(&mut self, k: usize) -> &mut target::Wash {
        let to = self.of[k].write(target::Wash::NONE);
        self.made |= 1 << k;
        to
    }
}
/// This thread's time since it was last asked, and pixels shaded, put down to the program `name` (cpu/tile.cpp: `spent`).
#[allow(unused_variables)]
pub(crate) fn spent(name: Option<&u8>, shaded: u64) {
    #[cfg(not(test))]
    {
        unsafe extern "C" {
            safe fn arcturus_cpp_spent(name: Option<&u8>, shaded: u64);
        }
        arcturus_cpp_spent(name, shaded);
    }
}
/// [`tile::paint`].
///
/// # Safety
/// `pass` is there with its attachments, of whose tile `x`, `y` nobody else touches a pixel meanwhile; `list` is `count` long, and
/// its draws and triangles are there with all they name; `slots` and `scratch` are as large as the most any of their stages asks
/// for, and nobody else's.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tile(pass: *const Pass, x: u32, y: u32, list: *const Item, count: usize, slots: *const exec::Lanes, scratch: *mut u8) {
    // SAFETY: the caller's word.
    unsafe { tile::paint(&*pass, x, y, given(list, count), &mut Stage::new(slots, scratch)) }
}

/// The indices of a draw (assemble.hpp: `Indices`).
#[repr(C)]
pub struct Indices {
    data: *const u8,
    bytes: u64,
    from: u64,
    wide: u32,
    count: u32,
}
impl Indices {
    /// Those drawn that are there.
    ///
    /// # Safety
    /// `bytes` bytes are at `data`, or it is null.
    unsafe fn there<const N: usize>(&self) -> &[[u8; N]] {
        // SAFETY: the caller's word.
        let all = unsafe { given(self.data, self.bytes as usize) }.as_chunks::<N>().0;
        let first = self.from.min(all.len() as u64) as usize;
        &all[first..first + (all.len() - first).min(self.count as usize)]
    }
}
/// [`assemble::read`]: whether there is one that is not the restart.
///
/// # Safety
/// `of` is there with the bytes it names, `out` has room for its count, `range` is two words; nobody else has these two.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_read_indices(of: *const Indices, out: *mut u32, range: *mut [u32; 2]) -> bool {
    // SAFETY: the caller's word, for all of these.
    let (of, range) = unsafe { (&*of, &mut *range) };
    // SAFETY: the same.
    let out = unsafe { given_mut(out, of.count as usize) };
    *range = if of.wide != 0 {
        // SAFETY: the same.
        assemble::read(unsafe { of.there::<4>() }, u32::MAX, u32::from_le_bytes, out)
    } else {
        // SAFETY: the same.
        assemble::read(unsafe { of.there::<2>() }, 0xffff, |two| u32::from(u16::from_le_bytes(two)), out)
    };
    range[0] <= range[1]
}
/// [`assemble::once`].
///
/// # Safety
/// `index` and `vertices` are `count` words, `places` is `room`, `range` two; nobody else has any of them.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_once(index: *mut u32, count: u32, restart: u32, range: *const [u32; 2], places: *mut u32, room: usize, vertices: *mut u32) -> u32 {
    // SAFETY: the caller's word.
    unsafe { assemble::once(given_mut(index, count as usize), restart, *range, given_mut(places, room), given_mut(vertices, count as usize)) as u32 }
}
/// [`assemble::primitives`].
///
/// # Safety
/// `index` is `count` words and `out` is `room`, which nobody else has.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_primitives(kind: u32, index: *const u32, count: u32, restart: u32, out: *mut u32, room: usize) -> usize {
    // SAFETY: the caller's word.
    unsafe { assemble::primitives(kind, given(index, count as usize), restart, given_mut(out, room)) }
}
/// [`assemble::keep`].
///
/// # Safety
/// `from` is `channels` rows, and `to` as many times `count` words, which nobody else has.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_keep(from: *const [u32; 32], channels: u32, count: u32, to: *mut u32) {
    // SAFETY: the caller's word.
    unsafe { assemble::keep(given(from, channels as usize), given_mut(to, channels as usize * count as usize)) }
}

/// [`target::lay`].
///
/// # Safety
/// `t` is there with the memory it names, which nobody else touches meanwhile, and so are `h`, the quads of `q` and four rows of
/// `color`; `second` has as many, or is null.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_lay(
    t: *const Surface,
    h: *const blend::How,
    q: *const RsQuads,
    samples: u32,
    sample: u32,
    mask: u32,
    color: *const target::Colour,
    second: *const target::Colour,
) {
    // SAFETY: the caller's word.
    unsafe { target::lay(&mut { *t }, &*h, &(*q).spots(samples, sample), mask, &*color, second.as_ref()) }
}
/// [`target::held`].
///
/// # Safety
/// As [`arcturus_rs_lay`]; nobody else reads or writes `out`.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_held(t: *const Surface, q: *const RsQuads, samples: u32, sample: u32, mask: u32, out: *mut target::Colour) {
    // SAFETY: the caller's word.
    unsafe { target::held(&*t, &(*q).spots(samples, sample), mask, &mut *out) }
}
/// [`target::test`].
///
/// # Safety
/// As [`arcturus_rs_lay`], of both that are tested; `z` is 32.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_test(
    depth: *const Surface,
    stencil: *const Surface,
    asked: *const depth::Tests,
    writes: bool,
    q: *const RsQuads,
    samples: u32,
    sample: u32,
    mask: u32,
    z: *const [f32; 32],
) -> u32 {
    // SAFETY: the caller's word.
    unsafe {
        let q = &*q;
        let mut front = 0;
        if (*asked).is & depth::done::STENCIL != 0 {
            let tris = q.tri.iter().enumerate().take(q.count as usize);
            front = tris.fold(0, |front, (k, tri)| if (**tri).front != 0 { front | 15 << (4 * k) } else { front });
        }
        target::test(&mut [*depth, *stencil], &*asked, writes, &q.spots(samples, sample), mask, front, &*z)
    }
}
/// [`target::mix`].
///
/// # Safety
/// As [`arcturus_rs_lay`]; nobody else reads or writes `w`.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_mix(t: *const Surface, h: *const blend::How, color: *const target::Colour, w: *mut target::Wash) {
    // SAFETY: the caller's word.
    unsafe { target::mix(&*t, &*h, &*color, &mut *w) }
}
/// [`target::wash`].
///
/// # Safety
/// As [`arcturus_rs_lay`].
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_wash(t: *const Surface, w: *const target::Wash, r: *const cover::Rect) {
    // SAFETY: the caller's word.
    unsafe { target::wash(&mut { *t }, &*w, &*r) }
}

/// [`blit::rows`].
///
/// # Safety
/// `b` is there, and so are both its rectangles: rows of so many pixels of so many bytes, a pitch apart.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_blit(b: *const Blit, first: u32, last: u32) {
    // SAFETY: the caller's word.
    blit::rows(unsafe { &*b }, first, last);
}

/// [`attributes::fetch`].
///
/// # Safety
/// `f` is there with the memory it names, `element` is 32, and nobody else reads or writes the four rows of `out`.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_attribute(f: *const attributes::Attribute, element: *const [u32; 32], count: u32, out: *mut [[u32; 32]; 4]) {
    // SAFETY: the caller's word.
    unsafe { attributes::fetch(&*f, &*element, count, &mut *out) }
}

/// [`pixels::lines`].
///
/// # Safety
/// `q` and its triangles are there, and nobody else reads or writes `v`.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pixels_lines(q: *const RsQuads, sx: f32, sy: f32, v: *mut pixels::Values) {
    // SAFETY: the caller's word.
    unsafe { pixels::lines(&(*q).read(), sx, sy, &mut *v) }
}

/// [`pixels::depths`].
///
/// # Safety
/// As [`arcturus_rs_pixels_lines`]; `z` is 32.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pixels_depths(q: *const RsQuads, v: *const pixels::Values, low: f32, high: f32, z: *mut [f32; 32]) {
    // SAFETY: the caller's word.
    unsafe { pixels::depths(&(*q).read(), &*v, low, high, &mut *z) }
}

/// [`pixels::correct`].
///
/// # Safety
/// As [`arcturus_rs_pixels_lines`].
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_pixels_correct(q: *const RsQuads, moves: bool, v: *mut pixels::Values) {
    // SAFETY: the caller's word.
    unsafe { pixels::correct(&(*q).read(), moves, &mut *v) }
}

/// [`depth::run`]: the lanes that pass.
///
/// # Safety
/// `t` is there, and each of the rest has 32.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_depth(
    t: *const depth::Tests,
    mask: u32,
    front: u32,
    z: *const [f32; 32],
    was: *const [f32; 32],
    stencil: *mut [u8; 32],
) -> u32 {
    // SAFETY: the caller's word.
    unsafe { depth::run(&*t, mask, front, &*z, &*was, &mut *stencil) }
}

/// Where a draw's triangles go (setup.hpp: `Room`).
#[repr(C)]
pub struct RsRoom {
    tris: *mut setup::Tri,
    made: *mut f32,
    tris_room: u32,
    made_room: u32,
    tris_count: u32,
    made_count: u32,
}

/// [`setup::run`]: the first primitive not done.
///
/// # Safety
/// `draw`'s arrays are as long as setup.hpp says, `room` has the memory it says it has, and nobody else writes either
/// meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_setup(draw: *const setup::Draw, from: u32, to: u32, room: *mut RsRoom) -> u32 {
    // SAFETY: the caller's word, for all of these.
    let (d, room) = unsafe { (&*draw, &mut *room) };
    let (n, list) = (d.vertices as usize, d.sides as usize * d.each as usize);
    // SAFETY: the same.
    let vertices = unsafe {
        setup::Vertices {
            position: given(d.position.cast(), n),
            varyings: given(d.varyings, d.stride as usize * n),
            distances: given(d.distances.cast(), n),
            sizes: given(d.sizes, n),
            primitives: given(d.primitives, list),
        }
    };
    // SAFETY: the same.
    let (tris, made) = unsafe { (given_mut(room.tris, room.tris_room as usize), given_mut(room.made, room.made_room as usize)) };
    let mut out = setup::Room { tris, count: room.tris_count as usize, made, made_count: room.made_count as usize };
    let next = setup::run(d, vertices, from, to, &mut out);
    (room.tris_count, room.made_count) = (out.count as u32, out.made_count as u32);
    next
}

/// [`tile_packets::write`]: how many words it is.
///
/// # Safety
/// As [`packets`]; `tiles` and all it names are there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_tiles(to: *mut u32, room: usize, tiles: *const tile_packets::Tiles) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| tile_packets::write(w, &*tiles)) }
}

/// [`registers::changed`] of the `count` words at `from`: the words written; `forgot` is what it returns.
///
/// # Safety
/// As [`packets`], with room for [`registers::most`] of `count`; `from` has `count` words, and nobody else has `held`
/// meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_changed(to: *mut u32, room: usize, from: *const u32, count: usize, held: *mut registers::Held, forgot: *mut bool) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| forgot.write(registers::changed(w, given(from, count), &mut *held))) }
}

/// [`registers::changed_draw`]: the words written; `forgot` is what it returns.
///
/// # Safety
/// As [`packets`]; `draw` and all it names are there, and nobody else has `held` meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_changed_draw(
    to: *mut u32,
    room: usize,
    draw: *const draw_packets::Draw,
    held: *mut registers::Held,
    forgot: *mut bool,
) -> usize {
    // SAFETY: the caller's word.
    unsafe { packets(to, room, |w| forgot.write(registers::changed_draw(w, &*draw, &mut *held))) }
}

/// [`draw_groups::append_draw`]: as [`arcturus_rs_draw_groups`], for a `draw`.
///
/// # Safety
/// As there; `draw` and all it names are there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_draw_groups_draw(
    to: *mut u32,
    room: usize,
    draw: *const draw_packets::Draw,
    groups: *mut draw_groups::Groups,
    slots: *mut u32,
    slot: usize,
    place: *mut u32,
    place_room: usize,
    gpu: u64,
    how: *const draw_groups::How,
    done: *mut draw_groups::Done,
) -> usize {
    // SAFETY: the caller's word.
    unsafe {
        let place = draw_groups::Place { words: given_mut(place, place_room), gpu };
        let slots = given_mut(slots, 3 * draw_groups::GROUPS * slot);
        packets(to, room, |w| done.write(draw_groups::append_draw(w, &*draw, &mut *groups, slots, place, &*how)))
    }
}

/// [`draw_groups::append`]: the words written to `to`. `slots` are the groups' places, `slot` words each.
///
/// # Safety
/// As [`packets`]; `from` has `count` words, `slots` 21 times `slot`, `place` its `place_room` words, and nobody else has any
/// of them or `groups` meanwhile; `how` and `done` are there.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_draw_groups(
    to: *mut u32,
    room: usize,
    from: *const u32,
    count: usize,
    groups: *mut draw_groups::Groups,
    slots: *mut u32,
    slot: usize,
    place: *mut u32,
    place_room: usize,
    gpu: u64,
    how: *const draw_groups::How,
    done: *mut draw_groups::Done,
) -> usize {
    // SAFETY: the caller's word.
    unsafe {
        let place = draw_groups::Place { words: given_mut(place, place_room), gpu };
        let slots = given_mut(slots, 3 * draw_groups::GROUPS * slot);
        packets(to, room, |w| done.write(draw_groups::append(w, given(from, count), &mut *groups, slots, place, &*how)))
    }
}

/// [`pass_packets::rows`]: the words written; `more` false where these are the last.
///
/// # Safety
/// As [`packets`]; `copies` has `count` of them, and `at` is zeros at first and then what the call before left.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_rows(to: *mut u32, room: usize, copies: *const rows::Rows, count: usize, at: *mut pass_packets::RowsAt, more: *mut bool) -> usize {
    // SAFETY: the caller's word.
    unsafe {
        let (copies, at) = (given(copies, count), &mut *at);
        packets(to, room, |w| more.write(pass_packets::rows(w, copies, at)))
    }
}

/// [`program::Program::open`]: 0, or the number of a [`program::Fault`], and the word it is at.
///
/// # Safety
/// `words` has `count` words; `at` is one, and nobody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_program_fault(words: *const u32, count: usize, at: *mut u32) -> u32 {
    // SAFETY: the caller's word, here and below.
    match program::Program::open(unsafe { given(words, count) }) {
        Ok(_) => 0,
        Err(refusal) => {
            unsafe { at.write(refusal.at) };
            refusal.fault as u32
        }
    }
}

/// [`to_spirv::room`]: the slots and the constants [`arcturus_rs_spirv`] is given places for; false for no program.
///
/// # Safety
/// As [`arcturus_rs_program_fault`]; `slots` and `constants` are one number each.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_spirv_room(words: *const u32, count: usize, slots: *mut usize, constants: *mut usize) -> bool {
    // SAFETY: the caller's word, here and below.
    let Ok(p) = program::Program::open(unsafe { given(words, count) }) else { return false };
    let (s, c) = to_spirv::room(&p);
    unsafe {
        slots.write(s);
        constants.write(c);
    }
    true
}

/// The memory a program is written down in.
#[repr(C)]
pub struct RsSpirvRoom {
    slots: *mut to_spirv::Slot,
    constants: *mut spirv::Constant,
    out: *mut u32,
    slot_count: usize,
    constant_count: usize,
    out_count: usize,
}

/// [`to_spirv::translate`]: 0, the module's length in `length` and what it uses in `uses`; or the number of a
/// [`to_spirv::Refusal`] and the word of the program it is about. A `length` past `out_count` says that nothing is written.
///
/// # Safety
/// `words` has `count` words, `room` is one with its three pieces as long as it says, zeros at first; `options`, `length`,
/// `uses` and `at` are one each. None of what is written is anybody else's meanwhile.
#[no_mangle]
pub unsafe extern "C" fn arcturus_rs_spirv(
    words: *const u32,
    count: usize,
    options: *const to_spirv::Options,
    room: *const RsSpirvRoom,
    length: *mut usize,
    uses: *mut to_spirv::Interface,
    at: *mut u32,
) -> u32 {
    // SAFETY: the caller's word, here and below.
    let (words, options, room) = unsafe { (given(words, count), &*options, &*room) };
    let (slots, constants, out) = unsafe {
        (
            given_mut(room.slots, room.slot_count),
            given_mut(room.constants, room.constant_count),
            given_mut(room.out, room.out_count),
        )
    };
    let made = program::Program::open(words)
        .map_err(to_spirv::Refusal::Program)
        .and_then(|p| to_spirv::translate(&p, options, slots, constants, out));
    match made {
        Ok((n, used)) => {
            unsafe {
                length.write(n);
                uses.write(used);
            }
            0
        }
        Err(refusal) => {
            let (number, place) = refusal.numbers();
            unsafe { at.write(place) };
            number
        }
    }
}

#[cfg(test)]
mod tests {
    /// (core/core_rs.hpp has the same sizes as static_asserts)
    #[test]
    fn the_layouts_are_what_the_header_says() {
        assert_eq!(size_of::<crate::metallib::Library>(), 40);
        assert_eq!(size_of::<super::RsFunction>(), 48);
        assert_eq!(size_of::<crate::gpu_lists::Pooled>(), 32);
        assert_eq!(size_of::<crate::gpu_lists::SubmitBo>(), 16);
        assert_eq!(size_of::<crate::tiles::Plan>(), 152);
        assert_eq!((size_of::<crate::link::Input>(), size_of::<crate::link::Output>(), size_of::<crate::link::Linkage>()), (8, 4, 228));
        assert_eq!(size_of::<super::RsStages>(), 48);
        assert_eq!((size_of::<crate::rows::Cut>(), size_of::<crate::rows::Piece>()), (64, 48));
        assert_eq!((size_of::<crate::rows::Rows>(), size_of::<crate::pass_packets::RowsAt>()), (48, 80));
        assert_eq!((size_of::<crate::pass_packets::Surface>(), size_of::<crate::pass_packets::Settle>()), (40, 24));
        assert_eq!((size_of::<crate::pass_packets::Fill>(), size_of::<crate::pass_packets::Copy>()), (72, 144));
        assert_eq!((size_of::<crate::shader_packets::Range>(), size_of::<crate::shader_packets::Shader>()), (40, 120));
        assert_eq!(size_of::<crate::dispatch_packets::Dispatch>(), 192);
        assert_eq!((size_of::<crate::stage_state::State>(), size_of::<crate::stage_state::Private>(), size_of::<crate::stage_state::Refusal>()), (116, 24, 56));
        assert_eq!(crate::stage_state::What::Prefetch as u32, 21);
        assert_eq!((size_of::<crate::pass_state::Attachment>(), size_of::<crate::pass_state::State>(), size_of::<crate::pass_state::Window>()), (52, 40, 12));
        assert_eq!((size_of::<crate::pass_state::Refusal>(), crate::pass_state::What::StencilStore as u32), (8, 14));
        assert_eq!((size_of::<crate::copy_state::Side>(), size_of::<crate::copy_state::State>(), crate::copy_state::Refusal::Unmapped as u32), (60, 128, 15));
        assert_eq!((size_of::<crate::region::State>(), crate::region::Refusal::Image as u32), (80, 7));
        assert_eq!((size_of::<crate::texture_state::Asked>(), size_of::<crate::texture_state::Bound>(), size_of::<crate::texture_state::Refusal>()), (11, 16, 56));
        assert_eq!(crate::texture_state::What::Unmapped as u32, 6);
        assert_eq!((size_of::<crate::dispatch_state::State>(), size_of::<crate::dispatch_state::Refusal>(), crate::dispatch_state::What::Shared as u32), (44, 56, 6));
        assert_eq!((size_of::<crate::tile_choice::Pass>(), size_of::<crate::tile_choice::Times>(), size_of::<crate::tile_choice::Peak>()), (32, 32, 8));
        assert_eq!(crate::tile_choice::Way::Both as u32, 3);
        assert_eq!((size_of::<crate::tile_choice::Touched>(), size_of::<crate::tile_choice::Colors>(), size_of::<crate::tile_choice::Share>()), (40, 20, 8));
        assert_eq!((size_of::<crate::draw_state::State>(), size_of::<crate::draw_state::Window>(), size_of::<crate::draw_state::Refusal>()), (200, 40, 56));
        assert_eq!((size_of::<crate::draw_state::Blend>(), crate::draw_state::What::Other as u32), (32, 26));
        assert_eq!((size_of::<crate::draw_buffers::Bound>(), size_of::<crate::draw_buffers::Stage>(), size_of::<crate::draw_buffers::Vertices>()), (40, 104, 64));
        assert_eq!((size_of::<crate::draw_buffers::Draw>(), size_of::<crate::draw_buffers::Taken>(), size_of::<crate::draw_buffers::Refusal>()), (288, 5064, 56));
        assert_eq!((size_of::<crate::draw_buffers::Descriptor>(), crate::draw_buffers::What::StoredShort as u32), (744, 27));
        assert_eq!((size_of::<crate::draw_buffers::Dispatch>(), size_of::<crate::draw_buffers::DispatchTaken>()), (136, 3528));
        assert_eq!((size_of::<crate::descriptors::View>(), size_of::<crate::descriptors::Sampling>()), (96, 48));
        assert_eq!(core::mem::offset_of!(crate::descriptors::View, swizzle), 88);
        assert_eq!((size_of::<crate::draw_packets::Fragment>(), size_of::<crate::draw_packets::VertexFetch>()), (132, 880));
        assert_eq!((size_of::<crate::draw_packets::Colour>(), size_of::<crate::draw_packets::Depth>()), (40, 40));
        assert_eq!(size_of::<crate::draw_packets::Draw>(), 592);
        assert_eq!(core::mem::offset_of!(crate::draw_packets::Draw, fragment), 256);
        assert_eq!(core::mem::offset_of!(crate::draw_packets::Draw, viewport), 344);
        assert_eq!(core::mem::offset_of!(crate::draw_packets::Draw, is), 444);
        assert_eq!(core::mem::offset_of!(crate::draw_packets::Draw, front), 536);
        assert_eq!((size_of::<crate::tile_packets::Blit>(), size_of::<crate::tile_packets::Clear>()), (36, 24));
        assert_eq!((size_of::<crate::tile_packets::Body>(), size_of::<crate::tile_packets::Tiles>()), (16, 136));
        assert_eq!(core::mem::offset_of!(crate::tile_packets::Tiles, table), 64);
        assert_eq!(core::mem::offset_of!(crate::tile_packets::Tiles, is), 80);
        assert_eq!(size_of::<crate::registers::Held>(), 27400);
        assert_eq!((size_of::<crate::setup::Tri>(), size_of::<crate::setup::Draw>(), size_of::<super::RsRoom>()), (160, 144, 32));
        assert_eq!(core::mem::offset_of!(crate::setup::Tri, at), 112);
        assert_eq!(size_of::<crate::blend::How>(), 52);
        assert_eq!((size_of::<super::Texture>(), core::mem::offset_of!(super::Texture, plain), size_of::<super::Sampler>()), (464, 460, 48));
        assert_eq!((size_of::<super::Batch>(), core::mem::offset_of!(super::Batch, frames)), (1280, 468));
        assert_eq!((size_of::<super::Vertices>(), size_of::<super::VertexRows>(), size_of::<super::Dispatch>(), size_of::<crate::groups::Plan>()), (104, 39168, 56, 24));
        assert_eq!((size_of::<super::Pass>(), core::mem::offset_of!(super::Pass, watched), size_of::<super::Item>()), (416, 413, 16));
        assert_eq!((size_of::<super::Draw>(), core::mem::offset_of!(super::Draw, blend), core::mem::offset_of!(super::Draw, hides)), (560, 56, 556));
        assert_eq!((size_of::<super::Indices>(), core::mem::offset_of!(super::Indices, wide)), (32, 24));
        assert_eq!((size_of::<super::Surface>(), core::mem::offset_of!(super::Surface, bytes), size_of::<crate::target::Wash>()), (40, 32, 1060));
        assert_eq!((size_of::<super::Blit>(), core::mem::offset_of!(super::Blit, from_width), core::mem::offset_of!(super::Blit, way)), (72, 32, 64));
        assert_eq!((size_of::<crate::attributes::Attribute>(), core::mem::offset_of!(crate::attributes::Attribute, number)), (40, 32));
        assert_eq!((size_of::<super::RsQuads>(), size_of::<crate::pixels::Values>()), (136, 1664));
        assert_eq!((size_of::<crate::depth::Face>(), size_of::<crate::depth::Tests>()), (28, 64));
        assert_eq!((size_of::<crate::cover::Rect>(), size_of::<crate::cover::Block>(), size_of::<crate::cover::Run>()), (16, 24, 8));
        assert_eq!(core::mem::offset_of!(crate::setup::Draw, seen), 108);
        assert_eq!((size_of::<crate::layout::Format>(), size_of::<crate::layout::Level>(), size_of::<crate::layout::Plane>()), (20, 24, 16));
        assert_eq!((size_of::<crate::to_spirv::Slot>(), size_of::<crate::spirv::Constant>()), (76, 12));
        assert_eq!((size_of::<crate::to_spirv::Options>(), size_of::<crate::to_spirv::Interface>()), (196, 56));
        assert_eq!(core::mem::offset_of!(super::RsFunction, air), 32);
        assert_eq!(core::mem::offset_of!(super::RsFunction, kind), 40);
        assert_eq!(core::mem::offset_of!(crate::metallib::Library, version), 36);
    }

    #[test]
    fn four_at_a_time_are_as_one_by_one() {
        for v in [[-3, 0, 6, 7], [7, 8, i32::MAX, i32::MIN], [0, 1, 5, 6]] {
            let (held, next, past) = super::within(v, 7);
            assert_eq!(held, v.map(|v| v.clamp(0, 7) as u32));
            assert_eq!(next, v.map(|v| v.wrapping_add(1).clamp(0, 7) as u32));
            assert_eq!(past < 0, v.iter().any(|v| !(0..7).contains(v)));
        }
        let (a, b) = ([0, 1, 5, u32::MAX], [3, 0, 2, u32::MAX]);
        let far = |i: usize| 9u64.wrapping_add(u64::from(a[i]) * 1000).wrapping_add(u64::from(b[i]) * u64::from(u32::MAX));
        assert_eq!(super::strides(9, [a, [1000; 4]], [b, [u32::MAX; 4]]), [0, 1, 2, 3].map(far));
        for v in 0..=255u32 {
            let all = super::of_bytes([v * 0x0101_0101, v, v << 8, v << 24]);
            assert_eq!(all.map(|c| c[0]), [crate::float::of_byte(v); 4]);
            assert_eq!((all[0][1], all[1][2], all[2][3], all[3][3]), (all[0][0], all[0][0], 0.0, all[0][0]));
        }
        for v in [-1.0, -0.0, 0.0, 0.1, 0.5, 0.501, 0.9999, 1.0, 7.0, f32::NAN] {
            let byte = crate::float::to_byte(v);
            assert_eq!(super::to_bytes([[v; 4], [0.0, v, 0.0, 0.0], [0.0, 0.0, v, 0.0], [0.0, 0.0, 0.0, v]]), [byte, byte * 0x101, byte * 0x1_0001, byte * 0x100_0001]);
        }
        let v: [f32; 32] = core::array::from_fn(|i| [-1.0, 0.1, 0.5, 0.501, 0.9999, 1.0, 7.0, f32::NAN, f32::INFINITY][i % 9]);
        let channels = [v, v.map(|v| v / 2.0), v.map(|v| 1.0 - v), v.map(|v| v * v)];
        for bgra in [false, true] {
            let mut texels = [0; 32];
            super::all_to_bytes(&channels, bgra, &mut texels);
            for (i, texel) in texels.into_iter().enumerate() {
                let [r, g, b, a] = [0, 1, 2, 3].map(|c| crate::float::to_byte(channels[c][i]));
                assert_eq!(texel, if bgra { b | g << 8 | r << 16 | a << 24 } else { r | g << 8 | b << 16 | a << 24 });
            }
        }
        for bits in [0, !0, 1, 1 << 31, 0x1234_5678, 0xfedc_ba98_u32] {
            assert_eq!(super::bits_of(&core::array::from_fn(|i| bits >> i & 1 != 0)), bits);
        }
        let halves = super::to_halves([[1.0, -1.0, 65535.0, f32::INFINITY], [f32::NAN; 4], [1.0003; 4], [1e-9; 4]]);
        assert_eq!(halves, [0x0000_3c00_7e00_3c00, 0x0000_3c00_7e00_bc00, 0x0000_3c00_7e00_7bff, 0x0000_3c00_7e00_7c00]);
        let all = super::of_halves([0x3c00_0000_4000_bc00, 0, 0x7c00, 1]);
        assert_eq!(all.map(|c| c[0]), [-1.0, 2.0, 0.0, 1.0]);
        assert_eq!((all[0][2], all[0][3]), (f32::INFINITY, 1.0 / 16777216.0));
    }

    #[test]
    fn no_function_pointer_crosses() {
        for (n, line) in include_str!("ffi.rs").split("#[cfg(test)]\nmod tests").next().unwrap().lines().enumerate() {
            let code = line.split("//").next().unwrap();
            assert!(!code.contains("fn("), "line {}: {line}", n + 1);
        }
    }
}
