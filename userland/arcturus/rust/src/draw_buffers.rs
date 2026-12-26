//! What a draw takes out of the buffers bound for it, as numbers: the constants of both stages, the fetch of its vertices, the
//! descriptors of its constant and device buffers; and a dispatch the same of its one stage. `adreno/draw_buffers.cpp` has the C++, says where each rule was measured,
//! and has the sentence for each refusal.

use core::sync::atomic::Ordering::Relaxed;

use crate::draw_packets::VertexFetch;
use crate::ffi::{Memory, Span};
use crate::link::{Input, NO_REGISTER};
use crate::packets::{hi, lo, when};
use crate::shader_packets::Range;

/// Metal's buffers of a stage, and the attributes of a vertex.
pub const BUFFERS: usize = 31;
/// The most ranges ir3 makes of a stage's constant buffers.
pub const RANGES: usize = 32;
/// The words both stages' ranges may name (draw_buffers.hpp: `kWords`).
pub const WORDS: usize = 4 * 512;
/// The slot of `[[attribute(0)]]` (Mesa's `VERT_ATTRIB_GENERIC0`).
const FIRST_ATTRIBUTE: u8 = 15;
/// The most vec4 a constant buffer's descriptor counts.
const MOST_VEC4: u64 = 0x7fff;

/// A buffer as it is bound (draw_buffers.hpp: `Bound`): at address 0 where nothing is. `memory` is as this processor has it, no
/// bytes where it has not, `length` what Metal has of it.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Bound<'a> {
    pub at: u64,
    pub offset: u64,
    pub length: u64,
    pub memory: Memory<'a>,
}

/// Where a range of constants is taken from and goes (kernel.hpp: `KernelUboRange`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Pushed {
    pub block: u32,
    pub to: u32,
    pub start: u32,
    pub words: u32,
}

/// A stage's constants (draw_buffers.hpp: `Stage`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Stage<'a> {
    pub bound: Span<'a, Bound<'a>>,
    pub ranges: Span<'a, Pushed>,
    pub words: Span<'a, u32>,
    pub program: u64,
    pub constants: u32,
    pub ubos: u32,
    pub stored: u32,
    pub data_ubo: u32,
    pub data_at: u32,
    pub data_bytes: u32,
    pub bases: Span<'a, u32>,
    pub bases_ubo: u32,
    pub pad: u32,
}

/// An attribute of a vertex (render.hpp: `VertexAttribute`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Attribute {
    pub format: u32,
    pub offset: u32,
    pub buffer: u32,
}
/// How a buffer of them is walked (render.hpp: `VertexLayout`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Layout {
    pub stride: u32,
    pub step: u32,
    pub rate: u32,
}
/// Both (render.hpp: `VertexDescriptor`).
#[derive(Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Descriptor {
    pub attributes: [Attribute; BUFFERS],
    pub layouts: [Layout; BUFFERS],
}

/// The vertices a draw fetches (draw_buffers.hpp: `Vertices`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Vertices<'a> {
    pub bound: Span<'a, Bound<'a>>,
    pub inputs: Span<'a, Input>,
    pub how: &'a Descriptor,
    pub first: u32,
    pub count: u32,
    pub first_instance: u32,
    pub instances: u32,
    pub is: u32,
    pub pad: u32,
}
const INDEXED: u32 = 1;
const INDIRECT: u32 = 2;

/// A draw (draw_buffers.hpp: `Draw`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Draw<'a> {
    pub vs: Stage<'a>,
    pub fs: Stage<'a>,
    pub vertices: Vertices<'a>,
    pub fs_stored_from: u32,
    pub copies_at: u32,
    pub copies_end: u32,
    pub pad: u32,
}

/// What it took (draw_buffers.hpp: `Taken`).
#[derive(Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Taken<'a> {
    pub ranges: [[Range<'a>; RANGES]; 2],
    pub ubos: [[u32; 2 * BUFFERS]; 2],
    pub range_count: [u32; 2],
    pub ubo_words: [u32; 2],
    pub stored: u32,
    pub pad: u32,
    pub descriptors: [[u32; 16]; BUFFERS],
}

/// A device buffer a text kernel declares (kernel.hpp: `KernelBuf`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Declared {
    pub bytes: u32,
    pub address_to: u32,
}

/// A dispatch (draw_buffers.hpp: `Dispatch`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Dispatch<'a> {
    pub kernel: Stage<'a>,
    pub declared: Span<'a, Declared>,
    pub hole: u64,
    pub undeclared: u32,
    pub pad: u32,
}

/// What a dispatch took (draw_buffers.hpp: `DispatchTaken`).
#[derive(Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct DispatchTaken<'a> {
    pub ranges: [Range<'a>; RANGES],
    pub ubos: [u32; 2 * BUFFERS],
    pub range_count: u32,
    pub ubo_words: u32,
    pub stored: u32,
    pub pad: u32,
    pub descriptors: [[u32; 16]; BUFFERS],
}

/// Why a draw may not be (draw_buffers.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum What {
    Nothing,
    DataPastConstants,
    NoConstants,
    NotWhole,
    NotVec4,
    PastConstants,
    Unmapped,
    NoRoomToCopy,
    TooManyWords,
    TooManyBuffers,
    NotAnAttribute,
    NotDescribed,
    Format,
    FarBuffer,
    FarOffset,
    Step,
    NoRate,
    Stride,
    NoVertices,
    PastEnd,
    SharedShort,
    Short,
    NoUbo,
    TwoTables,
    Long,
    NoBases,
    NoStored,
    StoredShort,
}
/// It with its numbers, and 1 for the fragment stage's.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Refusal {
    pub what: What,
    pub stage: u32,
    pub n: [u64; 6],
}
impl Refusal {
    /// None.
    pub const NONE: Self = Refusal { what: What::Nothing, stage: 0, n: [0; 6] };

    #[cold]
    fn new<const N: usize>(what: What, numbers: [u64; N]) -> Self {
        let mut n = [0; 6];
        for (to, from) in n.iter_mut().zip(numbers) {
            *to = from;
        }
        Refusal { what, stage: 0, n }
    }
    fn of(self, stage: usize) -> Self {
        Refusal { stage: stage as u32, ..self }
    }
}

/// A vertex format as the fetch reads it: the GPU's number of it, an element's bytes, whether its values are floats, whether
/// blue comes first.
struct Format(u8, u8, bool, bool);

/// `MTLVertexFormat`'s, from 1 on (0 bytes: not served).
#[rustfmt::skip]
const FORMATS: [Format; 54] = {
    const fn u(gpu: u8, bytes: u8) -> Format { Format(gpu, bytes, false, false) }
    const fn f(gpu: u8, bytes: u8) -> Format { Format(gpu, bytes, true, false) }
    const NONE: Format = u(0, 0);
    [
        u(17, 2), u(35, 3), u(51, 4), u(18, 2), u(36, 3), u(52, 4),        // UChar2 .. Char4
        f(15, 2), f(33, 3), f(48, 4), f(16, 2), f(34, 3), f(50, 4),        // normalized
        u(70, 4), u(91, 6), u(99, 8), u(71, 4), u(92, 6), u(100, 8),       // UShort2 .. Short4
        f(67, 4), f(88, 6), f(96, 8), f(68, 4), f(89, 6), f(97, 8),        // normalized
        f(69, 4), f(90, 6), f(98, 8),                                      // Half2 ..
        f(74, 4), f(103, 8), f(116, 12), f(130, 16),                       // Float ..
        u(76, 4), u(105, 8), u(115, 12), u(132, 16),                       // Int ..
        u(75, 4), u(104, 8), u(114, 12), u(131, 16),                       // UInt ..
        f(57, 4), f(54, 4), Format(48, 4, true, true), NONE, NONE,         // Int1010102, UInt1010102 and UChar4 as BGRA, normalized
        u(5, 1), u(6, 1), f(3, 1), f(4, 1),                                // UChar, Char, normalized
        u(24, 2), u(25, 2), f(21, 2), f(22, 2),                            // UShort, Short, normalized
        f(23, 2), f(66, 4),                                                // Half, FloatRG11B10
    ]
};

fn bound_at<'a>(bound: &'a [Bound<'a>], i: u32) -> Option<&'a Bound<'a>> {
    bound.get(i as usize).filter(|b| b.at != 0)
}

/// The words the ranges may still name, and the table's room for copies.
struct Room<'a> {
    words: &'a mut [u32],
    copies_at: u32,
    copies_end: u32,
}
impl<'a> Room<'a> {
    fn take(&mut self, count: u32) -> Result<&'a mut [u32], Refusal> {
        let all = core::mem::take(&mut self.words);
        if count as usize > all.len() {
            return Err(Refusal::new(What::TooManyWords, []));
        }
        let (taken, left) = all.split_at_mut(count as usize);
        self.words = left;
        Ok(taken)
    }
}

impl<'a> Stage<'a> {
    /// The words of a constant buffer that is no buffer: the program's table, or where a kernel's threadgroup memory lies.
    fn own(&self, block: u32) -> Option<&'a [u32]> {
        if self.data_ubo != 0 && block == self.data_ubo - 1 {
            let table = self.words.get().get((self.data_at / 4) as usize..).unwrap_or(&[]);
            return Some(&table[..table.len().min((self.data_bytes / 4) as usize)]);
        }
        (self.bases_ubo != 0 && block == self.bases_ubo - 1).then(|| self.bases.get())
    }

    fn range(&self, r: &Pushed, room: &mut Room<'a>) -> Result<Range<'a>, Refusal> {
        let whole = if r.words == 0 || r.words % 4 != 0 { Err(Refusal::new(What::NotVec4, [r.words.into()])) } else { Ok(()) };
        let units = r.words / 4;
        let fits = u64::from(r.to) + u64::from(units) <= self.constants.into();
        let named = |words: &'a [u32]| Range { from: 0, words: Span::new(words), to: r.to, units, copy_at: 0, pad: 0 };
        if let Some(own) = self.own(r.block) {
            whole?;
            if !fits {
                return Err(Refusal::new(What::DataPastConstants, [r.to.into()]));
            }
            // (zeros past its end)
            let words = room.take(r.words)?;
            let from = own.get(r.start as usize..).unwrap_or(&[]);
            for (i, to) in words.iter_mut().enumerate() {
                *to = from.get(i).copied().unwrap_or(0);
            }
            return Ok(named(words));
        }
        let b = bound_at(self.bound.get(), r.block).ok_or(Refusal::new(What::NoConstants, [r.block.into()]))?;
        if b.offset % 4 != 0 || b.offset > b.length {
            return Err(Refusal::new(What::NotWhole, [r.block.into(), b.offset]));
        }
        whole?;
        if !fits {
            return Err(Refusal::new(What::PastConstants, [r.block.into(), r.to.into()]));
        }
        let (start, bytes, mapped) = (4 * u64::from(r.start), 4 * u64::from(r.words), b.memory.bytes().saturating_sub(b.offset));
        // (past the object's pages the command processor would read what is not there: this processor reads what is)
        let past = start + bytes > mapped;
        let here = b.memory.words();
        if past && here.is_empty() {
            return Err(Refusal::new(What::Unmapped, [bytes, start, r.block.into(), b.length - b.offset, mapped]));
        }
        let from = b.at + b.offset + start;
        if !past && from % 16 == 0 {
            return Ok(Range { from, ..named(&[]) });
        }
        if !past && u64::from(room.copies_at) + bytes <= room.copies_end.into() {
            let copy_at = room.copies_at;
            room.copies_at += units * 16;
            return Ok(Range { from, copy_at, ..named(&[]) });
        }
        if here.is_empty() {
            return Err(Refusal::new(What::NoRoomToCopy, []));
        }
        let words = room.take(r.words)?;
        for (i, to) in words.iter_mut().enumerate() {
            let at = b.offset + start + 4 * i as u64;
            *to = here.get((at / 4) as usize).filter(|_| at + 4 <= b.length).map_or(0, |w| w.load(Relaxed));
        }
        Ok(named(words))
    }

    fn ranges(&self, room: &mut Room<'a>, out: &mut [Range<'a>; RANGES]) -> Result<u32, Refusal> {
        let ranges = self.ranges.get();
        for (r, to) in ranges.iter().zip(out) {
            *to = self.range(r, room)?;
        }
        Ok(ranges.len() as u32)
    }

    /// The descriptors its `ldc`s read through: a buffer's address and its vec4.
    fn ubos(&self, out: &mut [u32; 2 * BUFFERS]) -> Result<u32, Refusal> {
        let bound = self.bound.get();
        for (u, to) in (0..self.ubos).zip(out.as_chunks_mut::<2>().0) {
            let (at, vec4) = if self.data_ubo != 0 && u == self.data_ubo - 1 {
                (self.program + u64::from(self.data_at), u64::from(self.data_bytes).div_ceil(16))
            } else if self.bases_ubo != 0 && u == self.bases_ubo - 1 {
                (0, 0)
            } else if let Some(b) = bound_at(bound, u) {
                if b.offset % 4 != 0 || b.offset > b.length {
                    return Err(Refusal::new(What::NotWhole, [u.into(), b.offset]));
                }
                (b.at + b.offset, (b.length - b.offset).div_ceil(16).min(MOST_VEC4))
            } else if u + 1 == self.ubos {
                return Err(Refusal::new(What::NoUbo, [u.into()]));
            } else {
                (0, 0)
            };
            *to = [lo(at), hi(at) | (vec4 as u32) << 17];
        }
        Ok(2 * self.ubos)
    }
}

/// `elements` words at `at` as an image of the 3D pipeline's (a6xx.hpp: `bufferIbo`).
fn buffer(at: u64, elements: u32) -> [u32; 16] {
    let base = at & !0x3f;
    let mut d = [0; 16];
    d[0] = 75 << 22; // (32_UINT, in rows)
    d[1] = (elements & 0x7fff) | (elements >> 15) << 15;
    d[2] = 1 << 4 | ((at & 0x3f) as u32 / 4) << 16 | 4 << 29;
    d[4] = lo(base);
    d[5] = hi(base) & 0x1ffff;
    d
}

/// The one table of both stages' device buffers.
fn stored(draw: &Draw, out: &mut [[u32; 16]; BUFFERS]) -> Result<u32, Refusal> {
    let mut chosen: [Option<&Bound>; BUFFERS] = [None; BUFFERS];
    let mut count = 0;
    for (which, (s, from)) in [(&draw.vs, 0), (&draw.fs, draw.fs_stored_from)].into_iter().enumerate() {
        let bound = s.bound.get();
        for i in from..s.stored {
            count = count.max(i + 1);
            let (to, chosen) = (&mut out[i as usize], &mut chosen[i as usize]);
            let Some(b) = bound_at(bound, i - from) else {
                if chosen.is_none() {
                    *to = [0; 16];
                }
                continue;
            };
            if b.offset % 4 != 0 || b.offset >= b.length {
                return Err(Refusal::new(What::NotWhole, [(i - from).into(), b.offset]).of(which));
            }
            if let Some(c) = chosen {
                if (c.at, c.offset, c.length) != (b.at, b.offset, b.length) {
                    return Err(Refusal::new(What::TwoTables, [i.into()]));
                }
                continue;
            }
            *chosen = Some(b);
            let elements = (b.length - b.offset) / 4;
            if elements >= 1 << 30 {
                return Err(Refusal::new(What::Long, [(i - from).into()]).of(which));
            }
            *to = buffer(b.at + b.offset, elements as u32);
        }
    }
    Ok(count)
}

/// What the vertex fetch's registers get, `f` being as the last call left it or fresh.
pub fn fetch(v: &Vertices, f: &mut VertexFetch) -> Result<(), Refusal> {
    let was = (f.count as usize).min(BUFFERS);
    for list in [&mut f.decode, &mut f.step, &mut f.dest] {
        list[..was].fill(0);
    }
    f.count = 0;
    f.used = 0;
    let bound = v.bound.get();
    for input in v.inputs.get().iter().filter(|i| i.system == 0 && u32::from(i.register) != NO_REGISTER) {
        let location = usize::from(input.slot.wrapping_sub(FIRST_ATTRIBUTE));
        if input.slot < FIRST_ATTRIBUTE || location >= BUFFERS {
            return Err(Refusal::new(What::NotAnAttribute, [input.slot.into()]));
        }
        let (a, which) = (&v.how.attributes[location], location as u64);
        if a.format == 0 {
            return Err(Refusal::new(What::NotDescribed, [which]));
        }
        let Some(&Format(gpu, size, float, bgra)) = FORMATS.get(a.format as usize - 1).filter(|f| f.1 != 0) else {
            return Err(Refusal::new(What::Format, [which, a.format.into()]));
        };
        let Some(l) = v.how.layouts.get(a.buffer as usize) else {
            return Err(Refusal::new(What::FarBuffer, [which, a.buffer.into()]));
        };
        if a.offset > 0xfff {
            return Err(Refusal::new(What::FarOffset, [which, a.offset.into()]));
        }
        let at = u64::from(a.buffer);
        let (constant, instanced) = (l.step == 0, l.step == 2);
        if l.step > 2 {
            return Err(Refusal::new(What::Step, [at, l.step.into()]));
        }
        if instanced && l.rate == 0 {
            return Err(Refusal::new(What::NoRate, [at]));
        }
        if !constant && !(1..=0xfff).contains(&l.stride) {
            return Err(Refusal::new(What::Stride, [at, l.stride.into()]));
        }
        let stride = if constant { 0 } else { l.stride };
        let b = bound_at(bound, a.buffer).ok_or(Refusal::new(What::NoVertices, [at, which]))?;
        if b.offset > b.length {
            return Err(Refusal::new(What::PastEnd, [at, b.offset]));
        }
        let bytes = b.length - b.offset;
        // (what is named in an index buffer or counted in an indirect one's words is the GPU's to bound)
        if constant || !(v.is & INDIRECT != 0 || v.is & INDEXED != 0 && !instanced) {
            let last = if instanced {
                u64::from(v.first_instance) + u64::from(v.instances.saturating_sub(1) / l.rate)
            } else {
                u64::from(v.first) + u64::from(v.count.saturating_sub(1))
            };
            let need = last * u64::from(stride) + u64::from(a.offset) + u64::from(size);
            if need > bytes {
                return Err(if constant {
                    Refusal::new(What::SharedShort, [which, need, at, bytes])
                } else {
                    Refusal::new(What::Short, [which, need, at, bytes, last, instanced.into()])
                });
            }
        }
        f.decode[location] =
            a.buffer | a.offset << 5 | when(instanced, 1 << 17) | u32::from(gpu) << 20 | when(bgra, 1 << 28) | 1 << 30 | when(float, 1 << 31);
        f.step[location] = if instanced { l.rate } else { 0 };
        f.dest[location] = u32::from(input.components & 0xf) | u32::from(input.register) << 4;
        f.count = f.count.max(location as u32 + 1);
        f.used |= 1 << a.buffer;
        let to = a.buffer as usize;
        f.base[to] = b.at + b.offset;
        f.size[to] = bytes.min(u32::MAX.into()) as u32;
        f.stride[to] = stride;
    }
    // (those below the last that the stage does not read write no register)
    for (decode, dest) in f.decode.iter().zip(&mut f.dest).take(f.count as usize) {
        if *decode == 0 {
            *dest = NO_REGISTER << 4;
        }
    }
    Ok(())
}

/// All of it: into `out` and `f`, not whole where the draw is refused, the constants this processor reads into `words`.
pub fn take<'a>(draw: &Draw<'a>, out: &mut Taken<'a>, f: &mut VertexFetch, words: &'a mut [u32]) -> Result<(), Refusal> {
    let stages = [&draw.vs, &draw.fs];
    for (i, s) in stages.into_iter().enumerate() {
        if s.ubos as usize > BUFFERS || s.stored as usize > BUFFERS || s.ranges.get().len() > RANGES {
            return Err(Refusal::new(What::TooManyBuffers, [s.ubos.into(), s.stored.into()]).of(i));
        }
    }
    let mut room = Room { words, copies_at: draw.copies_at, copies_end: draw.copies_end };
    for (i, (s, to)) in stages.into_iter().zip(&mut out.ranges).enumerate() {
        out.range_count[i] = s.ranges(&mut room, to).map_err(|r| r.of(i))?;
    }
    fetch(&draw.vertices, f)?;
    for (i, (s, to)) in stages.into_iter().zip(&mut out.ubos).enumerate() {
        out.ubo_words[i] = s.ubos(to).map_err(|r| r.of(i))?;
    }
    out.stored = stored(draw, &mut out.descriptors)?;
    Ok(())
}

/// A dispatch's constants and device buffers, into `out` and `words` as [`take`]'s.
pub fn dispatch<'a>(d: &Dispatch<'a>, out: &mut DispatchTaken<'a>, words: &'a mut [u32]) -> Result<(), Refusal> {
    let s = &d.kernel;
    let ranges = s.ranges.get();
    if s.ubos as usize > BUFFERS || s.stored as usize > BUFFERS || ranges.len() > RANGES {
        return Err(Refusal::new(What::TooManyBuffers, [s.ubos.into(), s.stored.into()]));
    }
    out.range_count = s.ranges(&mut Room { words, copies_at: 0, copies_end: 0 }, &mut out.ranges)?;
    // (read with an ldc instead, a base would come from a descriptor that names nothing)
    if s.bases_ubo != 0 && ranges.iter().all(|r| r.block != s.bases_ubo - 1) {
        return Err(Refusal::new(What::NoBases, []));
    }
    out.ubo_words = s.ubos(&mut out.ubos)?;
    for (i, to) in (0..s.stored).zip(&mut out.descriptors) {
        *to = d.stored(i)?;
    }
    out.stored = s.stored;
    Ok(())
}

impl Dispatch<'_> {
    /// The descriptor of device buffer `i`: as long as the kernel declares it, or as what is bound is.
    fn stored(&self, i: u32) -> Result<[u32; 16], Refusal> {
        let Some(b) = bound_at(self.kernel.bound.get(), i) else {
            let hole = self.undeclared >> i & 1 != 0;
            return if hole { Ok(buffer(self.hole, 1)) } else { Err(Refusal::new(What::NoStored, [i.into()])) };
        };
        if b.offset % 4 != 0 || b.offset > b.length {
            return Err(Refusal::new(What::NotWhole, [i.into(), b.offset]));
        }
        let bound = b.length - b.offset;
        let bytes = self.declared.get().get(i as usize).map_or(bound, |k| k.bytes.into());
        if bytes > bound {
            return Err(Refusal::new(What::StoredShort, [i.into(), bytes, bound]));
        }
        if bytes / 4 >= 1 << 30 {
            return Err(Refusal::new(What::Long, [i.into()]));
        }
        Ok(buffer(b.at + b.offset, (bytes / 4) as u32))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LAYOUT: Layout = Layout { stride: 16, step: 1, rate: 1 };
    const INPUT: Input = Input { slot: FIRST_ATTRIBUTE, register: 4, components: 0xf, location: 0, system: 0, varying: 0, flat: 0, half: 0 };

    fn one(format: u32, layout: Layout, count: u32) -> Result<(u32, u32, u64), Refusal> {
        let mut how = Descriptor { attributes: [Attribute { format: 0, offset: 0, buffer: 0 }; BUFFERS], layouts: [LAYOUT; BUFFERS] };
        how.attributes[0] = Attribute { format, offset: 4, buffer: 2 };
        how.layouts[2] = layout;
        let nothing = Bound { at: 0, offset: 0, length: 0, memory: Memory::NONE };
        let bound = [nothing, nothing, Bound { at: 0x1_0000, offset: 32, length: 32 + 160, memory: Memory::NONE }];
        let v = Vertices { bound: Span::new(&bound), inputs: Span::new(&[INPUT]), how: &how, first: 0, count, first_instance: 0, instances: 1, is: 0, pad: 0 };
        let mut f = VertexFetch::NONE;
        fetch(&v, &mut f).map(|()| (f.decode[0], f.size[2], f.base[2]))
    }

    #[test]
    fn an_attribute_is_bounded_by_its_last_vertex() {
        assert_eq!(one(30, LAYOUT, 10), Ok((2 | 4 << 5 | 116 << 20 | 3 << 30, 160, 0x1_0020)));
        assert_eq!(one(31, LAYOUT, 9), Ok((2 | 4 << 5 | 130 << 20 | 3 << 30, 160, 0x1_0020)));
        assert_eq!(one(31, LAYOUT, 10), Err(Refusal::new(What::Short, [0, 164, 2, 160, 9, 0])));
        assert_eq!(one(31, Layout { step: 0, stride: 0, rate: 1 }, 1000).map(|f| f.1), Ok(160));
    }

    #[test]
    fn what_is_not_served_is_named() {
        assert_eq!(one(43, LAYOUT, 1), Err(Refusal::new(What::Format, [0, 43])));
        assert_eq!(one(55, LAYOUT, 1), Err(Refusal::new(What::Format, [0, 55])));
        assert_eq!(one(0, LAYOUT, 1), Err(Refusal::new(What::NotDescribed, [0])));
        assert_eq!(one(30, Layout { stride: 4096, ..LAYOUT }, 1), Err(Refusal::new(What::Stride, [2, 4096])));
        assert_eq!(one(30, Layout { step: 2, rate: 0, ..LAYOUT }, 1), Err(Refusal::new(What::NoRate, [2])));
    }
}
