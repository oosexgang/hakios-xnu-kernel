//! What the packets of a draw and of a dispatch have in common: a stage's program and constants as numbers, and their loads
//! (`adreno/shader_packets.hpp`).

use crate::a6xx;
use crate::ffi::Span;
use crate::packets::{hi, lo, when};
use crate::pm4::Sink;

/// Bits of [`Shader::is`].
pub mod shaders {
    #![allow(missing_docs)] // (the header has them)
    pub const MERGED: u32 = 1;
    pub const EARLY_PREAMBLE: u32 = 2;
    pub const DOUBLED: u32 = 4;
    pub const WHOLE_QUADS: u32 = 8;
    pub const LODS: u32 = 16;
}

/// The instructions preloaded at most, in units of 128 bytes (a6xx.hpp: `kInstrCacheSize`).
pub(crate) const CACHED_CODE: u32 = 127;

/// Constants for a stage from vec4 `to` on: `words` where there are any, else what is in memory at `from`, copied to
/// `copy_at` of the caller's table first where that is not 0.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Range<'a> {
    /// where they are in memory
    pub from: u64,
    /// the constants themselves
    pub words: Span<'a, u32>,
    /// the first vec4 written
    pub to: u32,
    /// how many vec4
    pub units: u32,
    /// where in the table they are copied first
    pub copy_at: u32,
    /// (nothing)
    pub pad: u32,
}

/// What of a stage all kinds have.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Shader<'a> {
    /// where its instructions are
    pub code: u64,
    /// its private memory's address, 0 for none
    pub private_at: u64,
    /// the constants its code has in it
    pub immediates: Span<'a, u32>,
    /// the constants pushed out of its buffers
    pub ranges: Span<'a, Range<'a>>,
    /// the descriptors of its constant buffers, two words each
    pub ubos: Span<'a, u32>,
    /// private memory of a fiber, in bytes
    pub private_per_fiber: u32,
    /// ...of a processor
    pub private_per_sp: u32,
    /// not 0: it is laid out by the wave
    pub private_per_wave: u32,
    /// its size in units of 128 bytes
    pub instructions: u32,
    /// the vec4 of constants it has
    pub constants: u32,
    /// ir3's `num_samp`
    pub samplers: u32,
    /// the buffers it stores into
    pub buffers: u32,
    /// its registers
    pub full: u32,
    /// its half registers
    pub half: u32,
    /// how deep its branches go
    pub branches: u32,
    /// of [`shaders`]
    pub is: u32,
    /// the vec4 its immediates start at
    pub immediates_at: u32,
    /// the texture descriptors in the table
    pub textures: u32,
    /// the sampler descriptors
    pub texture_samplers: u32,
}

/// Where a stage's loads go and its registers are.
pub(crate) struct Stage {
    pub(crate) load: u32,
    pub(crate) block: u32,
    pub(crate) control: u32,
    pub(crate) instructions: u32,
    pub(crate) code: u32,
    pub(crate) stack: u32,
}
/// What is loaded: instructions (a sampler, a buffer), constants (a texture), descriptors of constant buffers,
/// and of those stored into.
pub(crate) const SHADER: u32 = 0;
pub(crate) const CONSTANTS: u32 = 1;
const UBO: u32 = 2;
pub(crate) const BUFFER: u32 = 3;

/// `CP_LOAD_STATE6`'s first word, for what is in the packet, and for what is in memory.
const fn load(kind: u32, block: u32, to: u32, units: u32) -> u32 {
    to & 0x3fff | kind << 14 | block << 18 | units << 22
}
const IN_MEMORY: u32 = 2 << 16;

pub(crate) trait Loads: Sink {
    fn load_from(&mut self, opcode: u32, kind: u32, block: u32, to: u32, units: u32, from: u64) {
        self.command(opcode, [load(kind, block, to, units) | IN_MEMORY, lo(from) & !3, hi(from)]);
    }
    /// `units` out of the packet: `data`, and zeros after it.
    fn load_words(&mut self, s: &Stage, kind: u32, to: u32, units: u32, data: &[u32], zeros: usize) {
        self.command_with(s.load, [load(kind, s.block, to, units), 0, 0], data, zeros);
    }
    /// The `units` descriptors at `from`, and the register that says where they are.
    fn descriptors(&mut self, opcode: u32, kind: u32, block: u32, units: u32, from: u64, pointer: u32) {
        self.load_from(opcode, kind, block, 0, units, from);
        self.registers(pointer, [lo(from), hi(from)]);
    }
}

impl<S: Sink> Loads for S {}

/// What all stages' control registers have at the same places.
pub(crate) fn control(s: &Shader) -> u32 {
    (s.half << 1) & 0x7e | (s.full << 7) & 0x1f80 | (s.branches << 14) & 0xf_c000
}

/// The registers of its private memory: a fiber's, the address, and a processor's.
pub(crate) fn private(s: &Shader) -> [u32; 4] {
    let size = s.private_per_sp >> 12 & 0x3_ffff | when(s.private_per_wave != 0, 1 << 31);
    [s.private_per_fiber >> 9 & 0xff, lo(s.private_at), hi(s.private_at), size]
}

/// The first `units` of its instructions into the cache, and the constants the code has in it.
pub(crate) fn load_code(w: &mut impl Sink, at: &Stage, s: &Shader, units: u32) {
    w.load_from(at.load, SHADER, at.block, 0, units, s.code);
    let immediates = s.immediates.get();
    if !immediates.is_empty() {
        let units = immediates.len().div_ceil(4);
        w.load_words(at, CONSTANTS, s.immediates_at, units as u32, immediates, 4 * units - immediates.len());
    }
}

/// The constants its buffers hold, and the descriptors of those it reads as it runs. A copy goes to `table`.
pub(crate) fn constants(w: &mut impl Sink, at: &Stage, s: &Shader, table: u64) {
    for r in s.ranges.get() {
        let mut from = r.from;
        if r.copy_at != 0 {
            // (the copy landed before the load reads it, and the micro engine caught up)
            from = table.wrapping_add(r.copy_at.into());
            w.command(a6xx::CP_MEMCPY, [r.units.wrapping_mul(4), lo(r.from), hi(r.from), lo(from), hi(from)]);
            w.command(a6xx::CP_WAIT_MEM_WRITES, []);
            w.command(a6xx::CP_WAIT_FOR_ME, []);
        }
        match r.words.get() {
            [] => w.load_from(at.load, CONSTANTS, at.block, r.to, r.units, from),
            words => w.load_words(at, CONSTANTS, r.to, r.units, words, 0),
        }
    }
    let ubos = s.ubos.get();
    if !ubos.is_empty() {
        w.load_words(at, UBO, 0, (ubos.len() / 2) as u32, ubos, 0);
    }
}
