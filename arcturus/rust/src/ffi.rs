//! What C++ calls (`core/core_rs.hpp` declares it), and the one place with `unsafe`: pointers and lengths become slices
//! here, and nothing else happens.
//!
//! **No pointer to a function goes over this border, in either direction.** iOS's processes are arm64e, where C and C++
//! sign such a pointer and check it at the call; Rust's compiler does neither for this target, so a callback would be a
//! jump to an address that is not one. Calls by name are safe, which is why a list is read by asking for the next.
//! `no_function_pointer_crosses` holds this file to it.
#![allow(unsafe_code)]

use crate::{blend, cover, depth, descriptors, dispatch_packets, draw_groups, draw_packets, exec, gpu_lists, layout, link, metallib, pass_packets, pixels, pm4, program, pvrtc, registers, rows, setup, spirv, tile_packets, tiles, to_spirv};
use core::ffi::c_char;
use core::marker::PhantomData;
use core::slice;
use core::sync::atomic::{AtomicU16, AtomicU32, AtomicU8};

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
    /// # Safety
    /// The first `count` triangles are there.
    unsafe fn read(&self) -> pixels::Quads<'_> {
        let mut tri = [None; 8];
        for (to, tri) in tri.iter_mut().zip(self.tri).take(self.count as usize) {
            // SAFETY: the caller's word; the pointers past them may be to what is gone, and are not looked at.
            *to = unsafe { tri.as_ref() };
        }
        pixels::Quads { tri, x: &self.x, y: &self.y, whole: self.whole != 0 }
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
/// One array of a triangle's varyings.
type Varyings = [f32; 4 * program::VARYINGS as usize];
/// (cpu.hpp: `VaryingSource`)
#[derive(Clone, Copy)]
#[repr(C)]
struct Corners {
    at: [*const Varyings; 3],
    flat: *const Varyings,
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
    env: *const [[Memory<'a>; program::BUFFERS as usize]; 2],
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
        unsafe { (&*self.env)[0][n as usize] }
    }
    #[inline(always)]
    pub(crate) fn storage(&self, n: u32) -> Memory<'a> {
        unsafe { (&*self.env)[1][n as usize] }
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
    /// The instruction at `pc`, one of a texture or an image, for the lanes of `mask`: C++'s (cpu/exec.cpp: `texture`).
    #[inline(always)]
    pub(crate) fn texture(&mut self, pc: u32, mask: u32) {
        #[cfg(not(test))]
        {
            unsafe extern "C" {
                fn arcturus_cpp_texture(b: *mut Batch, pc: u32, mask: u32);
            }
            unsafe { arcturus_cpp_texture(self, pc, mask) }
        }
        #[cfg(test)]
        let _ = (pc, mask);
    }
    /// Varying `which` at the three corners of the triangle quad `q` is of.
    #[inline(always)]
    pub(crate) fn corners(&self, q: usize, which: u32) -> [f32; 3] {
        self.quads[q].at.map(|v| unsafe { (&*v)[which as usize] })
    }
    /// And at the one that speaks for all of it.
    pub(crate) fn flat(&self, q: usize, which: u32) -> f32 {
        unsafe { (&*self.quads[q].flat)[which as usize] }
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
        assert_eq!((size_of::<super::Batch>(), core::mem::offset_of!(super::Batch, frames)), (1280, 468));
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
    fn no_function_pointer_crosses() {
        for (n, line) in include_str!("ffi.rs").split("#[cfg(test)]\nmod tests").next().unwrap().lines().enumerate() {
            let code = line.split("//").next().unwrap();
            assert!(!code.contains("fn("), "line {}: {line}", n + 1);
        }
    }
}
