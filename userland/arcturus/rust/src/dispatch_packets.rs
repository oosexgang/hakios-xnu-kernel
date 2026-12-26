//! A dispatch's packets from numbers alone. `adreno/dispatch_packets.cpp` has the C++ and the reasons for the order;
//! `adreno/compute.cpp` decides whether the dispatch may be, and where the numbers come from.

use crate::a6xx::{self, Event};
use crate::link::NO_REGISTER;
use crate::packets::{hi, lo, when, Common};
use crate::pm4::Sink;
use crate::shader_packets::{constants, control, load_code, private, shaders, Loads, Shader, Stage, BUFFER, CONSTANTS, SHADER};

/// Bits of [`Dispatch::is`].
pub mod dispatches {
    #![allow(missing_docs)] // (the header has them)
    pub const PRELUDE: u32 = 1;
    pub const TEXTURE_MODE: u32 = 2;
    pub const DROPS_LOADS: u32 = 4;
    pub const COPIES: u32 = 8;
    pub const NO_PRIVATE: u32 = 16;
    pub const INVALIDATES: u32 = 32;
    pub const MARKER: u32 = 64;
    pub const LONG: u32 = 128;
    pub const DONE: u32 = 256;
    pub const FLUSHED: u32 = 512;
    pub const TIMESTAMPS: u32 = 1024;
}

/// A dispatch (dispatch_packets.hpp: `Dispatch`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Dispatch<'a> {
    /// its table's address
    pub table: u64,
    /// where the GPU reads the counts of its groups, 0 for `groups`
    pub indirect: u64,
    /// its kernel
    pub kernel: Shader<'a>,
    /// the groups along each axis
    pub groups: [u32; 3],
    /// the threads of a group
    pub local: [u32; 3],
    /// the bytes of memory a group shares
    pub shared: u32,
    /// the samplers it names
    pub sampler_states: u32,
    /// the units of instructions preloaded
    pub preload: u32,
    /// the constant its group's place is in
    pub group_id: u32,
    /// the register of a thread's place in the group
    pub local_id: u32,
    /// of [`dispatches`]
    pub is: u32,
    /// the vec4 the counts go to when the GPU reads them, -1 for none
    pub counts: i32,
    /// the vec4 of the driver's parameters, -1 for none
    pub params: i32,
}

/// Where the parts of its table are (compute.hpp: `kTable...At`).
const IBOS: u64 = 0;
const TEXTURES: u64 = 4096;
const SAMPLERS: u64 = 6144;
const DONE_WORDS: u64 = 6720;
const COUNTS: u64 = 6736;
const BORDERS: u64 = 6784;

/// (one block for the program, its constants and its buffers, `SB6_CS_SHADER`; another for its textures and samplers)
const COMPUTE: Stage = Stage {
    load: a6xx::CP_LOAD_STATE6_FRAG,
    block: 13,
    control: a6xx::SP_CS_CTRL_REG0,
    instructions: a6xx::SP_CS_INSTRLEN,
    code: a6xx::SP_CS_OBJ_FIRST_EXEC_OFFSET,
    stack: a6xx::SP_CS_PVT_MEM_HW_STACK_OFFSET,
};
const CS_TEX: u32 = 5;
const DIMENSIONS: u32 = 3;

/// The packets of `d`.
pub fn write(w: &mut impl Sink, d: &Dispatch) {
    let is = |bit: u32| d.is & bit != 0;
    let k = &d.kernel;
    let at = |part: u64| d.table.wrapping_add(part);
    if is(dispatches::PRELUDE) {
        w.table(&[(a6xx::SP_MODE_CONTROL, 5), (a6xx::SP_PERFCTR_ENABLE, 0x20), (a6xx::SP_FLOAT_CNTL, 0)]);
    }
    if is(dispatches::TEXTURE_MODE) {
        let borders = at(BORDERS);
        w.reg(a6xx::SP_TP_MODE_CNTL, 0xa2);
        w.registers(a6xx::SP_TP_BORDER_COLOR_BASE_ADDR, [lo(borders), hi(borders)]);
        w.registers(a6xx::SP_PS_TP_BORDER_COLOR_BASE_ADDR, [lo(borders), hi(borders)]);
    }
    if is(dispatches::DROPS_LOADS) {
        w.reg(a6xx::HLSQ_INVALIDATE_CMD, 0xff);
    }
    program(w, d);
    if let Ok(to) = u32::try_from(d.params) {
        // (Mesa's struct ir3_driver_params_cs; the threads of a wave, and that number's logarithm)
        let (fibers, log) = if k.is & shaders::DOUBLED != 0 { (128, 7) } else { (64, 6) };
        let ([across, down, deep], [x, y, z]) = (d.groups, d.local);
        w.load_words(&COMPUTE, CONSTANTS, to, 4, &[across, down, deep, DIMENSIONS, 0, 0, 0, fibers, x, y, z, log], 4);
    }
    constants(w, &COMPUTE, k, d.table);
    if k.buffers != 0 {
        w.descriptors(COMPUTE.load, BUFFER, COMPUTE.block, k.buffers, at(IBOS), a6xx::SP_CS_IBO);
        w.reg(a6xx::SP_CS_IBO_COUNT, k.buffers);
    }
    if k.textures != 0 {
        w.descriptors(COMPUTE.load, SHADER, CS_TEX, k.texture_samplers, at(SAMPLERS), a6xx::SP_CS_TEX_SAMP);
        w.descriptors(COMPUTE.load, CONSTANTS, CS_TEX, k.textures, at(TEXTURES), a6xx::SP_CS_TEX_CONST);
        w.reg(a6xx::SP_CS_TEX_COUNT, k.textures);
    }
    if d.indirect != 0 {
        read_counts(w, d);
    }
    if is(dispatches::INVALIDATES) {
        w.event(Event::CacheInvalidate); // (what the processor or a copy wrote last is what the kernel reads)
    }
    if is(dispatches::MARKER) {
        w.command(a6xx::CP_SET_MARKER, [a6xx::COMPUTE]);
    }
    run(w, d);
    w.wait_for_idle();
    // the end: the GPU says it is done, the caches are flushed, and that is waited for
    let (done, flushed) = (at(DONE_WORDS), at(DONE_WORDS + 4));
    if is(dispatches::DONE) {
        w.event_value(Event::RbDoneTs, done, 1, is(dispatches::TIMESTAMPS));
        w.wait_equal(done, 1);
    }
    if is(dispatches::FLUSHED) {
        w.event_value(Event::CacheFlushTs, flushed, 2, is(dispatches::TIMESTAMPS));
        w.wait_at_least(flushed, 2);
    }
}

/// The kernel, its registers, its private memory and the constants its code has in it.
fn program(w: &mut impl Sink, d: &Dispatch) {
    const ENABLED: u32 = 0x100;
    const NONE: u32 = NO_REGISTER;
    let k = &d.kernel;
    let copies = d.is & dispatches::COPIES != 0;
    let doubled = k.is & shaders::DOUBLED != 0;
    w.reg(a6xx::HLSQ_CS_CNTL, ENABLED | k.constants.wrapping_add(3) >> 2 & 0xff);
    let config = ENABLED | (k.samplers << 9) & 0x1_fe00 | (d.sampler_states << 17) & 0x3e_0000 | (k.buffers << 22) & 0x1fc0_0000;
    w.registers(a6xx::SP_CS_CONFIG, [config, k.instructions]);
    let early = k.is & shaders::EARLY_PREAMBLE != 0;
    let merged = k.is & shaders::MERGED != 0;
    w.reg(COMPUTE.control, control(k) | when(doubled, 1 << 20) | when(early, 1 << 23) | when(merged, 1 << 31));
    // the memory a group shares, in KiB less one and never less than two; and how the constants are split
    let shared = (d.shared.saturating_sub(1) / 1024).max(1) & 0x1f;
    let split = match k.constants {
        0..=128 => 0,
        129..=192 => 1,
        193..=256 => 2,
        _ => 3,
    };
    w.reg(a6xx::SP_CS_CTRL_REG1, shared | split << 5);
    if copies {
        w.reg(a6xx::HLSQ_CS_CTRL_REG1, shared | split << 5);
    }
    let ids = [d.group_id & 0xff | NONE << 8 | NONE << 16 | d.local_id << 24, NONE | when(doubled, 1 << 9)];
    w.registers(a6xx::HLSQ_CS_CNTL_0, ids);
    if copies {
        w.registers(a6xx::SP_CS_CNTL_0, ids);
    }
    w.registers(COMPUTE.code, [0, lo(k.code), hi(k.code)]);
    if k.private_at != 0 {
        w.registers(a6xx::SP_CS_PVT_MEM_PARAM, private(k));
        w.reg(COMPUTE.stack, k.private_per_sp >> 11 & 0x7_ffff);
    } else if d.is & dispatches::NO_PRIVATE != 0 {
        w.registers(a6xx::SP_CS_PVT_MEM_PARAM, [0; 4]);
        w.reg(COMPUTE.stack, 0);
    }
    load_code(w, &COMPUTE, k, d.preload);
}

/// The counts out of the caller's buffer, which need not be a multiple of 16: copied into the table once what wrote them
/// has, and loaded over what the packet put into the constants.
fn read_counts(w: &mut impl Sink, d: &Dispatch) {
    let copies = [d.table.wrapping_add(COUNTS), d.table.wrapping_add(COUNTS + 16)];
    w.wait_for_idle();
    for copy in copies {
        for word in [0, 4, 8] {
            let (to, from) = (copy.wrapping_add(word), d.indirect.wrapping_add(word));
            w.command(a6xx::CP_MEM_TO_MEM, [0, lo(to), hi(to), lo(from), hi(from)]);
        }
    }
    w.command(a6xx::CP_WAIT_MEM_WRITES, []);
    w.event(Event::CacheInvalidate);
    w.wait_for_idle();
    for (to, copy) in [d.counts, d.params].into_iter().zip(copies) {
        if let Ok(to) = u32::try_from(to) {
            w.load_from(COMPUTE.load, CONSTANTS, COMPUTE.block, to, 1, copy);
        }
    }
}

/// The grid, and the packet that runs it.
fn run(w: &mut impl Sink, d: &Dispatch) {
    let [x, y, z] = d.local;
    let [across, down, deep] = d.groups;
    let threads = x.wrapping_sub(1) << 2 & 0xffc | y.wrapping_sub(1) << 12 & 0x3f_f000 | z.wrapping_sub(1) << 22;
    w.registers(
        a6xx::HLSQ_CS_NDRANGE_0,
        [DIMENSIONS | threads, x.wrapping_mul(across), 0, y.wrapping_mul(down), 0, z.wrapping_mul(deep), 0],
    );
    w.registers(a6xx::HLSQ_CS_KERNEL_GROUP_X, [1; 3]);
    // What of a program is not in the cache is fetched as it runs, and that fetch is held to the fragment stage's length
    // in the other set of registers: so that is the kernel's too, and an event before and after moves on to the next set.
    let long = d.is & dispatches::LONG != 0;
    if long {
        w.reg(a6xx::SP_FS_INSTRLEN, d.kernel.instructions);
        w.event(Event::Label);
    }
    if d.indirect != 0 {
        w.command(a6xx::CP_EXEC_CS_INDIRECT, [0, lo(d.indirect), hi(d.indirect), threads]);
    } else {
        w.command(a6xx::CP_EXEC_CS, [0, across, down, deep]);
    }
    if long {
        w.event(Event::Label);
    }
}
