//! A draw's packets from numbers alone: the state its program and pass decide, the state of its own, the draw.
//! `adreno/draw_packets.cpp` has the C++ and says where each register's value was read; `adreno/render.cpp` decides
//! whether the draw may be, and where the numbers come from.

use crate::a6xx::{self, Event};
use crate::ffi::Span;
use crate::link::{Linkage, NO_REGISTER};
use crate::packets::{hi, lo, when, Common};
use crate::pm4::{Sink, Words};

/// The parts of a draw (draw_packets.hpp: `Block`), in the order they are written.
pub mod blocks {
    #![allow(missing_docs)] // (the header has them)
    pub const DEPTH: u32 = 1;
    pub const COLOURS: u32 = 2;
    pub const SAMPLES: u32 = 4;
    pub const RENDER_CONTROL: u32 = 8;
    pub const LRZ: u32 = 16;
    pub const CONFIG: u32 = 32;
    pub const VS_CODE: u32 = 64;
    pub const VARYINGS: u32 = 128;
    pub const FS_INPUTS: u32 = 256;
    pub const FS_OUTPUTS: u32 = 512;
    pub const FS_CODE: u32 = 1 << 10;
    pub const VS_CONSTANTS: u32 = 1 << 11;
    pub const FS_CONSTANTS: u32 = 1 << 12;
    pub const BUFFERS: u32 = 1 << 13;
    pub const FS_TEXTURES: u32 = 1 << 14;
    pub const VS_TEXTURES: u32 = 1 << 15;
    pub const FETCH: u32 = 1 << 16;
    pub const RASTER: u32 = 1 << 17;
    pub const VIEWPORT: u32 = 1 << 18;
    pub const BLENDING: u32 = 1 << 19;
}

/// Bits of [`Shader::is`].
pub mod shaders {
    #![allow(missing_docs)] // (the header has them)
    pub const MERGED: u32 = 1;
    pub const EARLY_PREAMBLE: u32 = 2;
    pub const DOUBLED: u32 = 4;
    pub const WHOLE_QUADS: u32 = 8;
    pub const LODS: u32 = 16;
}

/// Bits of [`Fragment::is`].
pub mod fragments {
    #![allow(missing_docs)] // (the header has them)
    pub const PER_SAMPLE: u32 = 1;
    pub const TESTED_EARLY: u32 = 2;
    pub const DISCARDS: u32 = 4;
    pub const QUADS_END: u32 = 8;
}

/// Bits of [`Draw::is`].
pub mod draws {
    #![allow(missing_docs)] // (the header has them)
    pub const HAS_DEPTH: u32 = 1;
    pub const DEPTH_TEST: u32 = 2;
    pub const DEPTH_WRITE: u32 = 4;
    pub const DEPTH_CLAMP: u32 = 8;
    pub const STENCIL: u32 = 16;
    pub const BIAS: u32 = 32;
    pub const OUTLINED: u32 = 64;
    pub const DISCARDED: u32 = 128;
    pub const DUAL: u32 = 256;
    pub const TO_COVERAGE: u32 = 512;
    pub const TO_ONE: u32 = 1024;
    pub const BY_VISIBILITY: u32 = 2048;
    pub const NO_CACHE_LINES: u32 = 4096;
    pub const COUNT_FROM_ZERO: u32 = 8192;
}

/// [`Draw::barrier`]: none, in a tile, in a tile with a wait before it, in memory.
const TILE: u32 = 1;
const TILE_HEAVY: u32 = 2;
const MEMORY: u32 = 3;
/// [`Draw::order`]: none, in a tile, in memory.
const ORDER_IN_TILE: u32 = 1;
const ORDER_IN_MEMORY: u32 = 2;

/// Where the parts of the draw's table are (render.hpp: `kTableFbReadFlushAt`, `kTableVisibilityAt`; draw_packets.hpp).
const TARGET_FLUSH: (u64, u32) = (56, 8);
const SNAPSHOTS: u64 = 96;
const SNAPSHOT_END: u64 = 16;
const IBOS: u64 = 1024;
const FS_TEXTURES: u64 = 4096;
const FS_SAMPLERS: u64 = FS_TEXTURES + 16 * 64;
const VS_TEXTURES: u64 = FS_SAMPLERS + 16 * 16;
const VS_SAMPLERS: u64 = VS_TEXTURES + 16 * 64;

/// No location of the varyings' memory (a6xx.hpp: `kLocNone`).
const NO_LOCATION: u32 = 0xff;
/// The instructions preloaded at most, in units of 128 bytes (a6xx.hpp: `kInstrCacheSize`).
const CACHED_CODE: u32 = 127;
/// The colour targets of a stage (render.hpp: `kMaxColorOutputs`).
const COLOURS: usize = 8;
/// The attributes and the buffers of a vertex descriptor (render.hpp: `kMaxVertexAttributes`, `kMaxVertexBuffers`).
const ATTRIBUTES: usize = 31;
/// The places of the barycentrics in [`Fragment::ij`] (Mesa's `ir3_bary`).
mod ij {
    pub(super) const PERSP_PIXEL: usize = 0;
    pub(super) const PERSP_SAMPLE: usize = 1;
    pub(super) const PERSP_CENTROID: usize = 2;
    pub(super) const PERSP_CENTER_RHW: usize = 3;
    pub(super) const LINEAR_PIXEL: usize = 4;
    pub(super) const LINEAR_CENTROID: usize = 5;
    pub(super) const LINEAR_SAMPLE: usize = 6;
}

/// Constants for a stage from vec4 `to` on: `words` where there are any, else what is in memory at `from`, copied to
/// `copy_at` of the draw's table first where that is not 0.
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

/// What of a stage both kinds have.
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

/// A texture read before the stage starts (render.hpp: `SamplerPrefetch`).
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
#[allow(missing_docs)] // (the register's fields)
pub struct Prefetch {
    pub src: u8,
    pub sampler: u8,
    pub texture: u8,
    pub dst: u8,
    pub mask: u8,
    pub half: u8,
    pub command: u8,
    pub bindless: u8,
}

/// What a fragment stage reads and writes: registers, [`NO_REGISTER`] for none.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Fragment {
    /// the barycentrics
    pub ij: [u32; 7],
    /// which side it is seen from
    pub face: u32,
    /// the sample's number
    pub sample: u32,
    /// the samples covered
    pub sample_mask: u32,
    /// the pixel's place
    pub coordinate: u32,
    /// (which of its components)
    pub coordinate_mask: u32,
    /// the locations of varyings it reads
    pub varyings: u32,
    /// the depth it writes
    pub depth: u32,
    /// the colours it writes
    pub colours: [u32; COLOURS],
    /// a bit for each of them in a half register
    pub half: u32,
    /// of [`fragments`]
    pub is: u32,
    /// how many textures are read before it starts
    pub prefetches: u32,
    /// those
    pub prefetch: [Prefetch; 4],
}

/// The vertex fetch: an entry for each attribute, and one for each buffer in `used`.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct VertexFetch {
    /// the attributes
    pub count: u32,
    /// `VFD_DECODE_INSTR` of each
    pub decode: [u32; ATTRIBUTES],
    /// `VFD_DECODE_STEP_RATE`
    pub step: [u32; ATTRIBUTES],
    /// `VFD_DEST_CNTL_INSTR`
    pub dest: [u32; ATTRIBUTES],
    /// a bit for each buffer read
    pub used: u32,
    /// (nothing)
    pub pad: u32,
    /// where each starts
    pub base: [u64; ATTRIBUTES],
    /// its bytes
    pub size: [u32; ATTRIBUTES],
    /// from one element to the next
    pub stride: [u32; ATTRIBUTES],
}

/// A colour attachment's registers.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
#[allow(missing_docs)] // (draw_packets.hpp: `Colour`)
pub struct Colour {
    /// `RB_MRT[i]`: BUF_INFO, PITCH, ARRAY_PITCH, BASE, BASE_GMEM
    pub target: [u32; 6],
    /// `SP_FS_MRT_REG[i]`
    pub shader: u32,
    /// `RB_MRT_FLAG_BUFFER[i]`: ADDR, PITCH
    pub flags: [u32; 3],
}

/// The depth attachment, in bytes, and its S8 plane apart.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Depth {
    /// its address
    pub at: u64,
    /// the stencil's, 0 for none
    pub stencil_at: u64,
    /// from row to row
    pub pitch: u32,
    /// from layer to layer
    pub layer: u32,
    /// where in a tile's memory it is
    pub bin: u32,
    /// the same of the stencil
    pub stencil_pitch: u32,
    /// ...
    pub stencil_layer: u32,
    /// ...
    pub stencil_bin: u32,
}

/// How a target is blended.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Blend {
    /// `RB_MRT_CONTROL`
    pub control: u32,
    /// `RB_MRT_BLEND_CONTROL`
    pub factors: u32,
}

/// A face's stencil test, in Metal's numbers, which are the hardware's (render.hpp: `StencilFace`).
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
#[allow(missing_docs)] // (MTLStencilDescriptor's)
pub struct Face {
    pub compare: u32,
    pub fail: u32,
    pub depth_fail: u32,
    pub pass: u32,
    pub read: u32,
    pub write: u32,
}

/// A rectangle of the target and a range of depths (render.hpp: `Viewport`).
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
#[allow(missing_docs)] // (MTLViewport's)
pub struct Viewport {
    pub x: f64,
    pub y: f64,
    pub width: f64,
    pub height: f64,
    pub near: f64,
    pub far: f64,
}

/// A draw (draw_packets.hpp: `Draw`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Draw<'a> {
    /// of [`blocks`]: what is written
    pub blocks: u32,
    /// and what of that apart: of what many draws can share, up to [`blocks::FS_CODE`]
    pub apart: u32,
    /// the draw's table
    pub table: u64,
    /// the vertex stage
    pub vs: Shader<'a>,
    /// the fragment stage
    pub fs: Shader<'a>,
    /// what the fragment stage reads and writes
    pub fragment: &'a Fragment,
    /// the vertex fetch
    pub fetch: &'a VertexFetch,
    /// the two stages' link
    pub link: &'a Linkage,
    /// the depth attachment
    pub depth: Option<&'a Depth>,
    /// the colour attachments
    pub colours: Span<'a, Colour>,
    /// how each is blended
    pub blends: Span<'a, Blend>,
    /// the first index's address
    pub indices: u64,
    /// the words of an indirect draw, 0 for none
    pub arguments: u64,
    /// where the samples are counted, 0 for nowhere
    pub counted: u64,
    /// the viewport
    pub viewport: Viewport,
    /// x, y, width, height
    pub scissor: [u32; 4],
    /// the target's
    pub width: u32,
    /// ...
    pub height: u32,
    /// the constant colour of blending
    pub blend_colour: [f32; 4],
    /// the depth bias: by the slope, a constant, the most
    pub bias: [f32; 3],
    /// of [`draws`]
    pub is: u32,
    /// what a draw that reads its target waits for
    pub barrier: u32,
    /// the order of primitives over each other
    pub order: u32,
    /// samples a pixel
    pub samples: u32,
    /// the colour targets
    pub targets: u32,
    /// the colours the stage writes
    pub outputs: u32,
    /// a bit for each target in sRGB
    pub srgb: u32,
    /// a bit for each colour that is handed on
    pub written: u32,
    /// a bit for each target blended
    pub blended: u32,
    /// the buffers in the table
    pub ibos: u32,
    /// `MTLCullMode`
    pub cull: u32,
    /// `MTLWinding`
    pub winding: u32,
    /// the vertex stage's register of the vertex's number
    pub vertex_id: u32,
    /// and of the instance's
    pub instance_id: u32,
    /// the vec4 it reads its base vertex and instance from, negative for none
    pub params: i32,
    /// `pc_di_primtype`
    pub primitive: u32,
    /// vertices, or indices
    pub count: u32,
    /// instances
    pub instances: u32,
    /// the first vertex, or what is added to each index
    pub start: u32,
    /// the first instance
    pub base_instance: u32,
    /// an index's bytes, 0 for none
    pub index_size: u32,
    /// the indices there are
    pub max_indices: u32,
    /// the depth test's `MTLCompareFunction`
    pub compare: u32,
    /// the stencil test of front faces
    pub front: Face,
    /// and of back ones
    pub back: Face,
    /// the front's reference
    pub front_reference: u32,
    /// the back's
    pub back_reference: u32,
}

/// Four fields of a byte: registers, or locations.
const fn bytes(a: u32, b: u32, c: u32, d: u32) -> u32 {
    a & 0xff | (b & 0xff) << 8 | (c & 0xff) << 16 | d << 24
}
const fn read(register: u32) -> bool {
    register != NO_REGISTER
}
/// A float's bits, and one NaN for all of them.
const fn bits(f: f32) -> u32 {
    if f.is_nan() {
        0x7fc0_0000
    } else {
        f.to_bits()
    }
}
/// A corner of the scissors.
const fn corner(x: u32, y: u32) -> u32 {
    x & 0xffff | y << 16
}

/// Where a stage's loads go and its registers are.
struct Stage {
    load: u32,
    block: u32,
    control: u32,
    instructions: u32,
    code: u32,
    stack: u32,
}
const VERTEX: Stage = Stage {
    load: a6xx::CP_LOAD_STATE6_GEOM,
    block: 8, // (SB6_VS_SHADER)
    control: a6xx::SP_VS_CTRL_REG0,
    instructions: a6xx::SP_VS_INSTRLEN,
    code: a6xx::SP_VS_OBJ_FIRST_EXEC_OFFSET,
    stack: a6xx::SP_VS_PVT_MEM_HW_STACK_OFFSET,
};
const PIXEL: Stage = Stage {
    load: a6xx::CP_LOAD_STATE6_FRAG,
    block: 12, // (SB6_FS_SHADER)
    control: a6xx::SP_FS_CTRL_REG0,
    instructions: a6xx::SP_FS_INSTRLEN,
    code: a6xx::SP_FS_OBJ_FIRST_EXEC_OFFSET,
    stack: a6xx::SP_FS_PVT_MEM_HW_STACK_OFFSET,
};
/// The blocks of state that are not a stage's own: textures and samplers of each, and the buffers.
const VS_TEX: u32 = 0;
const FS_TEX: u32 = 4;
const IBO: u32 = 14;
/// What is loaded: instructions (a sampler, a buffer), constants (a texture), descriptors of constant buffers.
const SHADER: u32 = 0;
const CONSTANTS: u32 = 1;
const UBO: u32 = 2;

/// `CP_LOAD_STATE6`'s first word, for what is in the packet, and for what is in memory.
const fn load(kind: u32, block: u32, to: u32, units: u32) -> u32 {
    to & 0x3fff | kind << 14 | block << 18 | units << 22
}
const IN_MEMORY: u32 = 2 << 16;

trait Loads: Sink {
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

/// The packets of `d` into `own`, those of the blocks in [`Draw::apart`] into `apart`.
pub fn write(own: &mut Words, apart: &mut Words, d: &Draw) {
    write_own(own, d);
    parts(apart, d, d.blocks & d.apart & !EVERY);
}

/// The packets of `d` that are its own.
pub fn write_own(w: &mut impl Sink, d: &Draw) {
    parts(w, d, d.blocks & !d.apart | EVERY);
}

/// The packets of its program that are its own: the blocks that load code, and say how much of it there is.
pub fn write_program(w: &mut impl Sink, d: &Draw) {
    parts(w, d, d.blocks & !d.apart & (blocks::CONFIG | blocks::VS_CODE | blocks::FS_CODE));
}

/// Beside the blocks: the parts every draw writes, its own.
const EVERY: u32 = 1 << 31;

/// The parts of `d` named in `blocks`, in the order the GPU is to have them.
fn parts(w: &mut impl Sink, d: &Draw, blocks: u32) {
    let is = |part: u32| blocks & part != 0;
    if is(EVERY) {
        barrier(w, d);
    }
    if is(blocks::DEPTH) {
        depth_target(w, d);
    }
    if is(blocks::COLOURS) {
        colour_targets(w, d);
    }
    if is(blocks::SAMPLES) {
        samples(w, d);
    }
    if is(blocks::RENDER_CONTROL) {
        render_control(w, d);
    }
    if is(blocks::LRZ) {
        low_resolution_depth(w);
    }
    if is(blocks::CONFIG) {
        config(w, d);
    }
    if is(blocks::BUFFERS) {
        buffers(w, d);
    }
    if is(blocks::VS_CODE) {
        code(w, &VERTEX, &d.vs, vertex_control(&d.vs));
    }
    if is(blocks::VS_CONSTANTS) {
        constants(w, &VERTEX, &d.vs, d.table);
    }
    if is(EVERY) {
        parameters(w, d);
    }
    if is(blocks::FS_CODE) {
        code(w, &PIXEL, &d.fs, pixel_control(d));
    }
    if is(blocks::FS_CONSTANTS) {
        constants(w, &PIXEL, &d.fs, d.table);
    }
    if is(blocks::FS_TEXTURES) {
        if d.fs.textures != 0 {
            w.descriptors(PIXEL.load, SHADER, FS_TEX, d.fs.texture_samplers, d.table.wrapping_add(FS_SAMPLERS), a6xx::SP_FS_TEX_SAMP);
            w.descriptors(PIXEL.load, CONSTANTS, FS_TEX, d.fs.textures, d.table.wrapping_add(FS_TEXTURES), a6xx::SP_FS_TEX_CONST);
        }
        w.reg(a6xx::SP_FS_TEX_COUNT, d.fs.textures);
    }
    if is(blocks::VS_TEXTURES) {
        if d.vs.textures != 0 {
            w.descriptors(VERTEX.load, SHADER, VS_TEX, d.vs.texture_samplers, d.table.wrapping_add(VS_SAMPLERS), a6xx::SP_VS_TEX_SAMP);
            w.descriptors(VERTEX.load, CONSTANTS, VS_TEX, d.vs.textures, d.table.wrapping_add(VS_TEXTURES), a6xx::SP_VS_TEX_CONST);
        }
        w.reg(a6xx::SP_VS_TEX_COUNT, d.vs.textures);
    }
    if is(blocks::FETCH) {
        fetch(w, d);
    }
    if is(blocks::VARYINGS) {
        varyings(w, d);
    }
    if is(blocks::FS_INPUTS) {
        inputs(w, d);
    }
    if is(blocks::FS_OUTPUTS) {
        outputs(w, d);
    }
    if is(blocks::RASTER) {
        raster(w, d);
    }
    if is(blocks::VIEWPORT) {
        viewport(w, d);
    }
    if is(blocks::BLENDING) {
        blending(w, d);
    }
    if is(EVERY) {
        draw(w, d);
    }
}

/// What a draw that reads its target waits for: what was drawn before it in memory, and the texture caches emptied.
fn barrier(w: &mut impl Sink, d: &Draw) {
    if matches!(d.barrier, TILE_HEAVY | MEMORY) {
        w.wait_for_idle();
    }
    if d.barrier == MEMORY {
        let (at, value) = (d.table.wrapping_add(TARGET_FLUSH.0), TARGET_FLUSH.1);
        w.event_value(Event::FlushColourTs, at, value, false);
        w.wait_equal(at, value);
    }
    if matches!(d.barrier, TILE | TILE_HEAVY | MEMORY) {
        w.event(Event::CacheInvalidate);
        w.wait_for_idle();
    }
}

fn depth_target(w: &mut impl Sink, d: &Draw) {
    let Some(z) = d.depth else {
        w.registers(a6xx::RB_DEPTH_BUFFER_INFO, [0; 6]);
        w.reg(a6xx::GRAS_SU_DEPTH_BUFFER_INFO, 0);
        w.reg(a6xx::RB_STENCIL_INFO, 0);
        return;
    };
    const DEPTH32: u32 = 4;
    w.registers(a6xx::RB_DEPTH_BUFFER_INFO, [DEPTH32, z.pitch >> 6 & 0x3fff, z.layer >> 6 & 0xfff_ffff, lo(z.at), hi(z.at), z.bin]);
    w.reg(a6xx::GRAS_SU_DEPTH_BUFFER_INFO, DEPTH32);
    w.registers(a6xx::RB_DEPTH_FLAG_BUFFER_BASE, [0; 3]);
    if z.stencil_at != 0 {
        w.registers(
            a6xx::RB_STENCIL_INFO,
            [1, z.stencil_pitch >> 6, z.stencil_layer >> 6, lo(z.stencil_at), hi(z.stencil_at), z.stencil_bin],
        );
    } else {
        w.reg(a6xx::RB_STENCIL_INFO, 0);
    }
}

fn colour_targets(w: &mut impl Sink, d: &Draw) {
    let colours = d.colours.get();
    for (i, c) in (0u32..).zip(colours) {
        w.registers(a6xx::RB_MRT_BUF_INFO + 8 * i, c.target);
        w.reg(a6xx::SP_FS_MRT_REG + i, c.shader);
        w.registers(a6xx::RB_MRT_FLAG_BUFFER_ADDR + 3 * i, c.flags);
    }
    // (the format alone, and it is the info's lowest field in both)
    w.reg(a6xx::GRAS_LRZ_MRT_BUF_INFO_0, colours.first().map_or(0, |c| c.target[0] & 0xff));
    w.reg(a6xx::RB_DITHER_CNTL, 0);
    w.reg(a6xx::RB_SRGB_CNTL, d.srgb);
    w.reg(a6xx::SP_SRGB_CNTL, d.srgb);
    w.reg(a6xx::GRAS_MAX_LAYER_INDEX, 0);
}

fn samples(w: &mut impl Sink, d: &Draw) {
    let count = match d.samples {
        4 => 2,
        2 => 1,
        _ => 0,
    };
    let drawn = if count == 0 { 4 } else { count }; // (MSAA_DISABLE)
    w.registers(a6xx::SP_TP_RAS_MSAA_CNTL, [count, drawn]);
    w.reg(a6xx::SP_TP_SAMPLE_CONFIG, 0);
    w.registers(a6xx::GRAS_RAS_MSAA_CNTL, [count, drawn, 0]);
    w.registers(a6xx::RB_RAS_MSAA_CNTL, [count, drawn, 0]);
    w.reg(a6xx::RB_BLIT_GMEM_MSAA_CNTL, 0);
}

fn render_control(w: &mut impl Sink, d: &Draw) {
    let flags = (0u32..).zip(d.colours.get()).fold(0, |all, (i, c)| all | when(c.flags[2] != 0, 1 << i));
    // (CCUSINGLECACHELINESIZE 2)
    w.reg(a6xx::RB_RENDER_CNTL, if d.is(draws::NO_CACHE_LINES) { 0 } else { 2 << 3 | (flags & 0xff) << 16 });
}

fn low_resolution_depth(w: &mut impl Sink) {
    w.reg(a6xx::GRAS_LRZ_CNTL, 0);
    w.reg(a6xx::RB_LRZ_CNTL, 0);
    w.registers(a6xx::GRAS_LRZ_BUFFER_BASE, [0; 5]);
}

fn config(w: &mut impl Sink, d: &Draw) {
    const ENABLED: u32 = 0x100;
    let config = |s: &Shader| ENABLED | (s.samplers << 9) & 0x1_fe00 | (s.samplers << 17) & 0x3e_0000 | (s.buffers << 22) & 0x1fc0_0000;
    // (in units of four vec4)
    let constants = |s: &Shader| ENABLED | s.constants.wrapping_add(3) >> 2 & 0xff;
    // (every stage's state and the buffers')
    w.reg(a6xx::HLSQ_INVALIDATE_CMD, 0x9f);
    w.reg(a6xx::SP_VS_CONFIG, config(&d.vs));
    w.reg(a6xx::HLSQ_VS_CNTL, constants(&d.vs));
    for none in [a6xx::SP_HS_CONFIG, a6xx::HLSQ_HS_CNTL, a6xx::SP_DS_CONFIG, a6xx::HLSQ_DS_CNTL, a6xx::SP_GS_CONFIG, a6xx::HLSQ_GS_CNTL] {
        w.reg(none, 0);
    }
    w.reg(a6xx::SP_FS_CONFIG, config(&d.fs));
    w.reg(a6xx::HLSQ_FS_CNTL, constants(&d.fs));
}

fn buffers(w: &mut impl Sink, d: &Draw) {
    w.reg(a6xx::SP_IBO_COUNT, d.ibos);
    if d.ibos != 0 {
        w.descriptors(a6xx::CP_LOAD_STATE6, SHADER, IBO, d.ibos, d.table.wrapping_add(IBOS), a6xx::SP_IBO);
    }
}

/// What both stages' control registers have at the same places.
fn control(s: &Shader) -> u32 {
    (s.half << 1) & 0x7e | (s.full << 7) & 0x1f80 | (s.branches << 14) & 0xf_c000
}
fn vertex_control(s: &Shader) -> u32 {
    control(s) | when(s.is & shaders::MERGED != 0, 1 << 20) | when(s.is & shaders::EARLY_PREAMBLE != 0, 1 << 21)
}
fn pixel_control(d: &Draw) -> u32 {
    let is = |bit: u32, set: u32| when(d.fs.is & bit != 0, set);
    control(&d.fs)
        | is(shaders::DOUBLED, 1 << 20)
        | when(d.fragment.varyings != 0, 1 << 22)
        | is(shaders::WHOLE_QUADS, 1 << 23)
        | 1 << 24
        | is(shaders::LODS, 1 << 26)
        | is(shaders::EARLY_PREAMBLE, 1 << 28)
        | is(shaders::MERGED, 1 << 31)
}

/// A stage's program and what its code alone decides.
fn code(w: &mut impl Sink, at: &Stage, s: &Shader, control: u32) {
    w.reg(at.control, control);
    w.reg(at.instructions, s.instructions);
    w.registers(
        at.code,
        [
            0,
            lo(s.code),
            hi(s.code),
            s.private_per_fiber >> 9 & 0xff,
            lo(s.private_at),
            hi(s.private_at),
            s.private_per_sp >> 12 & 0x3_ffff | when(s.private_per_wave != 0, 1 << 31),
        ],
    );
    w.reg(at.stack, s.private_per_sp >> 11 & 0x7_ffff);
    w.load_from(at.load, SHADER, at.block, 0, s.instructions.min(CACHED_CODE), s.code);
    let immediates = s.immediates.get();
    if !immediates.is_empty() {
        let units = immediates.len().div_ceil(4);
        w.load_words(at, CONSTANTS, s.immediates_at, units as u32, immediates, 4 * units - immediates.len());
    }
}

/// What a vertex stage reads its base vertex and first instance from.
fn parameters(w: &mut impl Sink, d: &Draw) {
    if let Ok(to) = u32::try_from(d.params) {
        w.load_words(&VERTEX, CONSTANTS, to, 1, &[0, d.start, d.base_instance, 0], 0);
    }
}

/// The constants its buffers hold, and the descriptors of those it reads as it runs.
fn constants(w: &mut impl Sink, at: &Stage, s: &Shader, table: u64) {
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

fn fetch(w: &mut impl Sink, d: &Draw) {
    const NONE: u32 = NO_REGISTER;
    let f = d.fetch;
    let count = ATTRIBUTES.min(f.count as usize);
    w.reg(a6xx::PC_MULTIVIEW_CNTL, 0);
    w.reg(a6xx::VFD_MULTIVIEW_CNTL, 0);
    w.registers(
        a6xx::VFD_CONTROL_0,
        [
            count as u32 | (count as u32) << 8,
            bytes(d.vertex_id, d.instance_id, NONE, NONE),
            bytes(NONE, NONE, 0, 0),
            bytes(NONE, NONE, NONE, NONE),
            NONE,
            bytes(NONE, NONE, 0, 0),
            0,
        ],
    );
    if count != 0 {
        let decode: [[u32; 2]; ATTRIBUTES] = core::array::from_fn(|i| [f.decode[i], f.step[i]]);
        w.registers_all(a6xx::VFD_DECODE_INSTR, decode[..count].as_flattened());
        w.registers_all(a6xx::VFD_DEST_CNTL_INSTR, &f.dest[..count]);
        for i in (0..ATTRIBUTES).filter(|i| f.used >> i & 1 != 0) {
            w.registers(a6xx::VFD_FETCH_BASE + 4 * i as u32, [lo(f.base[i]), hi(f.base[i]), f.size[i], f.stride[i]]);
        }
    }
    w.registers(a6xx::VFD_INDEX_OFFSET, [d.start, d.base_instance]);
    // (the index that starts a strip again: all ones)
    w.reg(a6xx::PC_RESTART_INDEX, if d.index_size == 2 { 0xffff } else { !0 });
}

fn varyings(w: &mut impl Sink, d: &Draw) {
    let link = d.link;
    let entries = &link.entries[..link.entries.len().min(link.count as usize)];
    for (i, pair) in (0u32..).zip(entries.chunks(2)) {
        let half = |n: usize| pair.get(n).map_or(0, |e| u32::from(e.register) | (u32::from(e.components) & 0xf) << 8);
        w.reg(a6xx::SP_VS_OUT_REG + i, half(0) | half(1) << 16);
    }
    for (i, four) in (0u32..).zip(entries.chunks(4)) {
        let location = |n: usize| four.get(n).map_or(0, |e| e.location.into());
        w.reg(a6xx::SP_VS_VPC_DST_REG + i, bytes(location(0), location(1), location(2), location(3)));
    }
    let none = bytes(0, NO_LOCATION, NO_LOCATION, 0);
    w.reg(a6xx::VPC_VS_PACK, bytes(link.locations, link.position, link.point_size, 0));
    w.reg(a6xx::VPC_VS_CLIP_CNTL, none);
    w.reg(a6xx::VPC_VS_CLIP_CNTL_V2, none);
    w.reg(a6xx::GRAS_VS_CL_CNTL, 0);
    w.reg(a6xx::PC_VS_OUT_CNTL, link.locations & 0xff | when(link.point_size != NO_LOCATION, 0x100));
    w.reg(a6xx::SP_VS_PRIMITIVE_CNTL, link.count & 0x3f);
    w.reg(a6xx::VPC_VS_LAYER_CNTL, 0xff_ffff);
    w.reg(a6xx::VPC_VS_LAYER_CNTL_V2, 0xff_ffff);
    w.reg(a6xx::GRAS_VS_LAYER_CNTL, 0);
    w.registers(a6xx::VPC_VARYING_INTERP_MODE, link.interpolation);
    w.registers(a6xx::VPC_VARYING_PS_REPL_MODE, link.sprite);
    w.reg(a6xx::PC_PS_CNTL, 0);
    w.reg(a6xx::VPC_SO_CNTL, 0);
    w.reg(a6xx::VPC_SO_STREAM_CNTL, 0);
    w.reg(a6xx::PC_SO_STREAM_CNTL, 0);
}

fn inputs(w: &mut impl Sink, d: &Draw) {
    const NONE: u32 = NO_REGISTER;
    let f = d.fragment;
    let per_sample = f.is & fragments::PER_SAMPLE != 0;
    let varying = f.varyings != 0;
    // prefetches in the same packet as their count
    let mut prefetch = [0; 5];
    let count = f.prefetch.len().min(f.prefetches as usize);
    prefetch[0] = count as u32 | when(!read(f.ij[ij::PERSP_PIXEL]), 8) | when(f.is & fragments::QUADS_END != 0, 0x10);
    for (to, p) in prefetch[1..].iter_mut().zip(&f.prefetch) {
        *to = u32::from(p.src) & 0x7f
            | u32::from(p.sampler) << 7 & 0x780
            | u32::from(p.texture) << 11 & 0xf800
            | u32::from(p.dst) << 16 & 0x3f_0000
            | u32::from(p.mask) << 22 & 0x3c0_0000
            | when(p.half != 0, 1 << 26)
            | u32::from(p.command) << 29;
    }
    w.registers_all(a6xx::SP_FS_PREFETCH_CNTL, &prefetch[..=count]);
    w.registers(
        a6xx::HLSQ_CONTROL_1_REG,
        [
            7, // (PRIMALLOCTHRESHOLD, this chip's)
            bytes(f.face, f.sample, f.sample_mask, f.ij[ij::PERSP_CENTER_RHW]),
            bytes(f.ij[ij::PERSP_PIXEL], f.ij[ij::LINEAR_PIXEL], f.ij[ij::PERSP_CENTROID], f.ij[ij::LINEAR_CENTROID]),
            bytes(
                f.ij[ij::PERSP_SAMPLE],
                f.ij[ij::LINEAR_SAMPLE],
                f.coordinate,
                if read(f.coordinate) { f.coordinate.wrapping_add(2) } else { NONE },
            ),
            bytes(NONE, NONE, 0, 0),
        ],
    );
    w.reg(a6xx::HLSQ_FS_CNTL_0, when(d.fs.is & shaders::DOUBLED != 0, 1) | when(varying, 2));
    // which barycentrics are made, and the pixel's coordinates
    let sized = read(f.face) || f.coordinate_mask != 0;
    let made = when(read(f.ij[ij::PERSP_PIXEL]), 1)
        | when(read(f.ij[ij::PERSP_CENTROID]), 2)
        | when(read(f.ij[ij::PERSP_SAMPLE]), 4)
        | when(read(f.ij[ij::LINEAR_PIXEL]) || sized, 8)
        | when(read(f.ij[ij::LINEAR_CENTROID]), 0x10)
        | when(read(f.ij[ij::LINEAR_SAMPLE]) || (per_sample && read(f.ij[ij::PERSP_CENTER_RHW])), 0x20)
        | (f.coordinate_mask << 6) & 0x3c0;
    w.reg(a6xx::GRAS_CNTL, made);
    // (the pixel's coordinate at its sample, not its centre: FRAGCOORD_SAMPLE)
    let at_sample = when(per_sample, 3);
    w.registers(
        a6xx::RB_RENDER_CONTROL0,
        [
            made | when(varying, 0x400),
            when(read(f.sample_mask), 1)
                | when(read(f.face), 4)
                | when(read(f.sample), 8)
                | at_sample << 4
                | when(read(f.ij[ij::PERSP_CENTER_RHW]), 0x40),
        ],
    );
    w.reg(a6xx::RB_SAMPLE_CNTL, when(per_sample, 1));
    w.reg(a6xx::GRAS_LRZ_PS_INPUT_CNTL, when(read(f.sample), 1) | at_sample << 1);
    w.reg(a6xx::GRAS_SAMPLE_CNTL, when(per_sample, 1));
    w.registers(a6xx::VPC_VAR_DISABLE, d.link.read.map(|used| !used));
    w.reg(a6xx::VPC_CNTL_0, bytes(f.varyings, NO_LOCATION, u32::from(varying), NO_LOCATION));
}

fn outputs(w: &mut impl Sink, d: &Draw) {
    let f = d.fragment;
    // (four components for each colour of the link's that is handed on)
    let components = (0..COLOURS as u32).fold(0, |all, i| all | when(d.written >> i & 1 != 0, 0xf << (4 * i))) & d.link.colors;
    let depth = read(f.depth) && d.is(draws::HAS_DEPTH);
    let targets = d.targets & 0xf;
    let count = COLOURS.min(d.outputs as usize);
    let mut out = [0; 3 + COLOURS];
    out[0] = components;
    out[1] = when(d.is(draws::DUAL), 1) | bytes(0, if depth { f.depth } else { NO_REGISTER }, NO_REGISTER, NO_REGISTER);
    out[2] = targets;
    for (i, (to, &register)) in out[3..].iter_mut().zip(&f.colours).enumerate() {
        *to = if d.written >> i & 1 != 0 { register & 0xff } else { NO_REGISTER } | when(f.half >> i & 1 != 0, 0x100);
    }
    w.registers_all(a6xx::SP_FS_RENDER_COMPONENTS, &out[..3 + count]);
    w.registers(a6xx::RB_FS_OUTPUT_CNTL0, [when(depth, 2) | when(d.is(draws::DUAL), 1), targets, components]);
}

fn raster(w: &mut impl Sink, d: &Draw) {
    let clamped = when(d.is(draws::DEPTH_CLAMP), 0x26); // (cut at neither depth plane, and held to the range)
    w.reg(a6xx::GRAS_CL_CNTL, 0xc0 | clamped);
    // (a line of a pixel, rectangular)
    let line = 2 << 3 | 1 << 13;
    w.reg(
        a6xx::GRAS_SU_CNTL,
        when(d.cull == 1, 1) | when(d.cull == 2, 2) | when(d.winding == 0, 4) | line | when(d.is(draws::BIAS), 0x800),
    );
    let polygons = if d.is(draws::OUTLINED) { 2 } else { 3 };
    w.reg(a6xx::VPC_POLYGON_MODE, polygons);
    w.reg(a6xx::PC_POLYGON_MODE, polygons);
    w.reg(a6xx::PC_RASTER_CNTL, when(d.is(draws::DISCARDED), 4));
    w.reg(a6xx::VPC_UNKNOWN_9107, when(d.is(draws::DISCARDED), 1));
    // (a point of 1, from a sixteenth to 4092)
    w.registers(a6xx::GRAS_SU_POINT_MINMAX, [0xffc0_0001, 16]);
    w.registers(a6xx::GRAS_SU_POLY_OFFSET_SCALE, d.bias.map(bits));
    for none in [a6xx::RB_UNKNOWN_8A00, a6xx::RB_UNKNOWN_8A10, a6xx::RB_UNKNOWN_8A20, a6xx::RB_UNKNOWN_8A30] {
        w.reg(none, 0);
    }
    let order = match d.order {
        ORDER_IN_TILE => 3,   // (FLUSH_PER_OVERLAP)
        ORDER_IN_MEMORY => 1, // (FLUSH_PER_OVERLAP_AND_OVERWRITE)
        _ => 0,
    };
    w.reg(a6xx::GRAS_SC_CNTL, 2 | order << 3);
    w.reg(a6xx::PC_PRIMITIVE_CNTL_0, when(d.index_size != 0, 1)); // (an indexed strip starts again)
}

fn viewport(w: &mut impl Sink, d: &Draw) {
    let v = &d.viewport;
    let (across, down) = (v.width as f32 / 2.0, v.height as f32 / 2.0);
    // (y up, and row 0 at the top)
    w.registers(
        a6xx::GRAS_CL_VPORT_XOFFSET,
        [v.x as f32 + across, across, v.y as f32 + down, -down, v.near as f32, v.far as f32 - v.near as f32].map(bits),
    );
    // the pixels it covers, held to the target
    let first = |at: f64| if at > 0.0 { at as u32 } else { 0 };
    let last = |end: f64, size: u32| {
        let whole = end as u32;
        let up = if end >= f64::from(size) { size } else { whole + u32::from(f64::from(whole) < end) };
        up.wrapping_sub(1)
    };
    w.registers(
        a6xx::GRAS_SC_VIEWPORT_SCISSOR_TL,
        [corner(first(v.x), first(v.y)), corner(last(v.x + v.width, d.width), last(v.y + v.height, d.height))],
    );
    let (least, most) = if v.far < v.near { (v.far, v.near) } else { (v.near, v.far) };
    let depths = [bits(least as f32), bits(most as f32)];
    w.registers(a6xx::GRAS_CL_Z_CLAMP_MIN, depths);
    let guard = guard_band(v.x + v.width / 2.0, v.width / 2.0) | guard_band(v.y + v.height / 2.0, v.height / 2.0) << 10;
    w.reg(a6xx::GRAS_CL_GUARDBAND_CLIP_ADJ, guard);
    w.registers(a6xx::RB_Z_CLAMP_MIN, depths);
    let [x, y, width, height] = d.scissor;
    let end = |at: u32, size: u32| at.wrapping_add(size).wrapping_sub(1);
    w.registers(a6xx::GRAS_SC_SCREEN_SCISSOR_TL, [corner(x, y), corner(end(x, width), end(y, height))]);
}

/// How far past a side of the viewport nothing needs cutting, as the hardware counts it (Mesa's `fd_calc_guardband`): an
/// exponent and six bits of the number, of what is left of 16 bits.
fn guard_band(middle: f64, half: f64) -> u32 {
    const MOST: u32 = 0x1ff;
    let (middle, half) = (middle as f32, half as f32);
    if half == 0.0 {
        return MOST;
    }
    let (below, above) = (-((-32768.0 - middle) / half), (32767.0 - middle) / half);
    let band = if below < above { below } else { above };
    if !(1.0..256.0).contains(&band) {
        return MOST; // (the viewport is not inside, or as good as everything is)
    }
    // (from 1 up to 256: its own exponent and its six highest bits)
    let exponent = (band.to_bits() >> 23) - 127;
    exponent << 6 | band.to_bits() >> 17 & 0x3f
}

fn blending(w: &mut impl Sink, d: &Draw) {
    let is = |bit: u32, set: u32| when(d.is(bit), set);
    let blended = d.blended & 0xff | is(draws::DUAL, 0x200) | is(draws::TO_COVERAGE, 0x400) | 0x100;
    w.reg(a6xx::SP_BLEND_CNTL, blended);
    w.reg(a6xx::RB_BLEND_CNTL, blended | is(draws::TO_ONE, 0x800) | 0xffff_0000); // (every sample)
    for (i, b) in (0u32..).zip(d.blends.get()) {
        w.registers(a6xx::RB_MRT_CONTROL + 8 * i, [b.control, b.factors]);
    }
    let [r, g, b, a] = d.blend_colour.map(bits);
    w.registers(a6xx::RB_BLEND_RED_F32, [r, g, b, a, 0]);

    // The depth is tested before the stage unless what the stage does decides it: a pixel it takes back, a depth it
    // writes, a coverage out of its alpha. One declared [[early_fragment_tests]] is tested first whatever it does.
    let f = d.fragment;
    let (has, stencil) = (d.is(draws::HAS_DEPTH), d.is(draws::STENCIL));
    let (test, write) = (d.is(draws::DEPTH_TEST), d.is(draws::DEPTH_WRITE));
    let stores = write || (stencil && (d.front.write != 0 || d.back.write != 0));
    let late = has
        && f.is & fragments::TESTED_EARLY == 0
        && ((!test && !stencil) || d.is(draws::TO_COVERAGE) || (f.is & fragments::DISCARDS != 0 && stores) || read(f.depth));
    let tested = when(test, 0x41) | when(test && write, 2) | is(draws::DEPTH_CLAMP, 0x20) | (d.compare & 7) << 2;
    w.registers(a6xx::RB_DEPTH_PLANE_CNTL, [u32::from(late), when(has, tested)]);
    w.registers(a6xx::GRAS_SU_DEPTH_CNTL, [u32::from(test && has), u32::from(stencil)]);
    w.reg(a6xx::GRAS_SU_DEPTH_PLANE_CNTL, u32::from(late));
    if stencil {
        let face = |f: &Face| f.compare & 7 | (f.fail & 7) << 3 | (f.pass & 7) << 6 | (f.depth_fail & 7) << 9;
        let both = |front: u32, back: u32| front & 0xff | (back & 0xff) << 8;
        w.reg(a6xx::RB_STENCIL_CONTROL, 7 | face(&d.front) << 8 | face(&d.back) << 20);
        w.registers(
            a6xx::RB_STENCILREF,
            [both(d.front_reference, d.back_reference), both(d.front.read, d.back.read), both(d.front.write, d.back.write)],
        );
    } else {
        w.reg(a6xx::RB_STENCIL_CONTROL, 0);
        w.registers(a6xx::RB_STENCILREF, [0; 3]);
    }
    w.registers(a6xx::RB_Z_BOUNDS_MIN, [0, bits(1.0)]);
}

/// The draw itself, between two counts of the samples that passed where they are asked for.
fn draw<S: Sink>(w: &mut S, d: &Draw) {
    let (counted, start) = (d.counted, d.table.wrapping_add(SNAPSHOTS));
    let count = |w: &mut S, at: u64| {
        w.reg(a6xx::RB_SAMPLE_COUNT_CONTROL, 2); // (COPY)
        w.registers(a6xx::RB_SAMPLE_COUNT_ADDR, [lo(at), hi(at)]);
        w.event(Event::SamplesPassed);
    };
    if counted != 0 {
        if d.is(draws::COUNT_FROM_ZERO) {
            w.command(a6xx::CP_MEM_WRITE, [lo(counted), hi(counted), 0, 0]);
        }
        count(w, start);
    }
    let indexed = d.index_size != 0;
    // (without indices they are counted up: AUTO_INDEX; with them, what size they are)
    let from = d.primitive & 0x3f
        | if !indexed { 2 << 6 } else { when(d.index_size == 2, 1 << 10) | when(d.index_size != 2, 2 << 10) }
        | when(d.is(draws::BY_VISIBILITY), 1 << 8);
    let indices = [lo(d.indices), hi(d.indices), d.max_indices];
    if d.arguments != 0 {
        // (the command processor writes the draw's own base vertex and instance where the stage reads them)
        let params = (d.params.max(0) as u32) << 8 & 0x3f_ff00;
        let arguments = [lo(d.arguments), hi(d.arguments)];
        if indexed {
            let ([a, b, c], [d, e]) = (indices, arguments);
            w.command(a6xx::CP_DRAW_INDIRECT_MULTI, [from, 4 | params, 1, a, b, c, d, e, 20]);
        } else {
            w.command(a6xx::CP_DRAW_INDIRECT_MULTI, [from, 2 | params, 1, arguments[0], arguments[1], 16]);
        }
    } else if indexed {
        w.command(a6xx::CP_DRAW_INDX_OFFSET, [from, d.instances, d.count, 0, indices[0], indices[1], indices[2]]);
    } else {
        w.command(a6xx::CP_DRAW_INDX_OFFSET, [from, d.instances, d.count]);
    }
    if counted != 0 {
        // The count lands when the RB has it, not when the command processor moves on: the word is all ones first, and
        // waited on until it is something else.
        let end = start.wrapping_add(SNAPSHOT_END);
        w.command(a6xx::CP_MEM_WRITE, [lo(end), hi(end), !0, !0]);
        w.command(a6xx::CP_WAIT_MEM_WRITES, []);
        count(w, end);
        w.wait_not_equal(end, !0);
        // the word += end - start, in 64 bits
        let (to, end, start) = ([lo(counted), hi(counted)], [lo(end), hi(end)], [lo(start), hi(start)]);
        w.command(a6xx::CP_MEM_TO_MEM, [0x2000_0004, to[0], to[1], to[0], to[1], end[0], end[1], start[0], start[1]]);
        w.command(a6xx::CP_WAIT_MEM_WRITES, []);
    }
}

impl Draw<'_> {
    fn is(&self, bit: u32) -> bool {
        self.is & bit != 0
    }
}
