//! A program for the processor ([`crate::program`]) written down as SPIR-V, for a Vulkan driver to run: the way a Metal
//! shader takes to a GPU this engine has no compiler of its own for.
//!
//! The program is a stage already flattened: single 32-bit values in slots, branches and loops one inside another, byte
//! offsets into numbered buffers. Here each of its lanes becomes an invocation. A slot is a value (an id) as long as the
//! place it was made in still holds, and a variable of the function where it is not; a driver's own compiler makes values
//! of those again. A value keeps every form it has been asked for (its bits, a float, a truth), so little is converted
//! twice.
//!
//! **Bindings.** From descriptor set `Options::set` on: that set has the buffers, the constant ones at their own numbers and
//! the device ones at 32 on; the next has textures at their numbers, storage images at 32 on, samplers at 64 on and the
//! colour attachments read back at 96 on. [`Interface`] says what a stage uses of them.
//!
//! **What the driver is relied on for.** Reads outside a buffer or a texture give zero with `robustBufferAccess`, which
//! whoever makes the device asks for; memory of the shader's own is held to its bounds here. A whole number divided by
//! zero, which Metal leaves undefined, is whatever the GPU says.
//!
//! The way is gone three times: to learn which slots need a variable and which buffers how much room, to count the words,
//! and to write them.

use crate::program::{self, out, Op, Program, BUFFERS, COLORS, DEPTH, NONE, TEXTURES, VARYINGS};
use crate::spirv::{decoration, op, Constant, Module, Places};

mod arithmetic;
mod memory;
mod stage;
mod texture;

/// Which stage a program is.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Stage {
    /// of a draw's vertices
    Vertex = 0,
    /// of its pixels
    Fragment = 1,
    /// of a dispatch
    Kernel = 2,
}
/// What the words of a texture, an attribute or an attachment are.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Element {
    Float,
    Uint,
    Int,
}
impl Element {
    fn numbered(n: u32) -> Element {
        match n & 3 {
            1 => Element::Uint,
            2 => Element::Int,
            _ => Element::Float,
        }
    }
}

/// A texture as the stage declares it (`KernelTexture`).
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Texture {
    /// `KernelTextureDim`
    pub dim: u8,
    /// not 0: an array of them
    pub array: u8,
    /// `KernelElement`
    pub element: u8,
    /// a storage image's format, by SPIR-V's numbers; 0: whatever is bound. With [`TURNED`] red and blue change places
    pub format: u8,
}

/// What a stage is made for, beside its program.
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Options {
    /// a [`Stage`]
    pub stage: u32,
    /// the first of the two descriptor sets it uses
    pub set: u32,
    /// a kernel's threadgroup, which specialisation constants 0 to 2 may change
    pub local: [u32; 3],
    /// and its memory, in bytes
    pub shared_bytes: u32,
    /// a vertex stage's locations that the fragment stage takes from one vertex
    pub flat: u32,
    /// two bits an attribute: the element of its format
    pub attributes: [u32; 2],
    /// two bits a colour attachment, likewise
    pub colors: u32,
    /// the samples of the attachments read back
    pub samples: u32,
    /// a bit for each sampler whose coordinates are texels, which Vulkan has too few of to use
    pub texels: u32,
    /// [`DEMOTE`] and the others
    pub has: u32,
    /// a bit for each colour attachment that is an alpha alone, kept in the red of its texture
    pub alpha: u32,
    /// constant and device buffers bound some words before their beginning, as Vulkan's descriptors begin at multiples of
    /// more than Metal's offsets are of: how many is in the push constants, a word each in the order of their numbers
    pub moved: [u32; 2],
    /// the first of those words
    pub push: u32,
    /// the textures by their numbers
    pub textures: [Texture; TEXTURES as usize],
}
/// The device goes on with a discarded pixel as a helper (`VK_EXT_shader_demote_to_helper_invocation`).
pub const DEMOTE: u32 = 1;
/// A fragment stage may write the stencil's reference (`VK_EXT_shader_stencil_export`).
pub const STENCIL_EXPORT: u32 = 2;
/// A vertex stage may say which layer or viewport (`VK_EXT_shader_viewport_index_layer`).
pub const LAYER_FROM_VERTEX: u32 = 4;

/// The vertices are points: a stage that says no size for them has them one pixel wide.
pub const POINTS: u32 = 8;

/// What a module made here uses: the descriptors to give it, and what the device has to do.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Interface {
    /// constant buffers bound as uniform ones, and as storage ones
    pub uniform: u32,
    /// (a bit for each number, as all of these)
    pub constant: u32,
    /// device buffers, and those written
    pub device: u32,
    /// (of `device`)
    pub written: u32,
    /// textures sampled or fetched
    pub sampled: u32,
    /// textures as storage images, and those written
    pub images: u32,
    /// (of `images`)
    pub stored: u32,
    /// samplers
    pub samplers: u32,
    /// colour attachments read back
    pub inputs: u32,
    /// a vertex's attributes
    pub attributes: u32,
    /// the locations between the stages: written, or read
    pub varyings: u32,
    /// of those read, the ones taken from one vertex
    pub flat: u32,
    /// colour attachments written
    pub colors: u32,
    /// [`needs`]
    pub needs: u32,
}
/// In a [`Texture::format`]: BGRA's texels, seen as RGBA's.
pub const TURNED: u8 = 0x80;
/// [`Interface::needs`].
pub mod needs {
    /// SIMD-groups of 32 lanes at the most in kernels: a ballot is one word.
    pub const NARROW: u32 = 1;
    /// `shaderDrawParameters`
    pub const DRAW_PARAMETERS: u32 = 2;
    /// `dualSrcBlend`
    pub const DUAL_SOURCE: u32 = 4;
    /// `sampleRateShading`
    pub const PER_SAMPLE: u32 = 8;
    /// `shaderClipDistance`
    pub const CLIP_DISTANCE: u32 = 16;
    /// `shaderStorageImageReadWithoutFormat`
    pub const ANY_FORMAT_READ: u32 = 32;
    /// `shaderStorageImageWriteWithoutFormat`
    pub const ANY_FORMAT_WRITTEN: u32 = 64;
    /// `shaderStorageImageExtendedFormats`
    pub const MORE_FORMATS: u32 = 1024;
    /// `geometryShader`, for `gl_PrimitiveID` and the layer read
    pub const GEOMETRY: u32 = 128;
    /// `imageCubeArray`
    pub const CUBE_ARRAY: u32 = 256;
    /// `fragmentStoresAndAtomics`, or `vertexPipelineStoresAndAtomics`
    pub const STORES: u32 = 512;
    /// SIMD-groups asked about in a fragment stage, in a vertex stage, and the ballot's limit there
    pub const GROUPS_IN_FRAGMENT: u32 = 2048;
    /// (see above)
    pub const GROUPS_IN_VERTEX: u32 = 4096;
    /// (see above)
    pub const NARROW_IN_DRAWS: u32 = 8192;
    /// from this bit on, `VkSubgroupFeatureFlagBits`: SPIR-V's capabilities from `GroupNonUniform` on, in their order
    pub const GROUP_OPERATIONS: u32 = 16;
}

/// Why a program is not written down.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refusal {
    /// It is no program.
    Program(program::Refusal),
    /// `Options::stage` is none.
    Stage,
    /// It reads or writes what its stage has not.
    NotOfStage(u32),
    /// A texture's offset that is not a constant: Vulkan has them for a gather alone.
    Offset(u32),
    /// A location interpolated in two ways.
    Interpolation(u32),
    /// The device can not do what the instruction here asks.
    Device(u32),
    /// Its tables of slots or constants are smaller than [`room`] says, or it has more of something than a module here.
    Room,
}

impl Refusal {
    /// A number for each (`vulkan/shader.cpp` has the words), and the place in the program or the location it is about.
    pub fn numbers(self) -> (u32, u32) {
        match self {
            Refusal::Program(r) => (1, r.at),
            Refusal::Stage => (2, 0),
            Refusal::NotOfStage(at) => (3, at),
            Refusal::Offset(at) => (4, at),
            Refusal::Interpolation(location) => (5, location),
            Refusal::Device(at) => (6, at),
            Refusal::Room => (7, 0),
        }
    }
}

/// Slots and constants a program needs places for.
pub fn room(p: &Program) -> (usize, usize) {
    (p.slots as usize, crate::spirv::constants_for(p.words().len()))
}

/// Where something was made: how many branches in, and which one it was. It holds until that one is closed.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
struct Stamp {
    depth: u32,
    serial: u32,
}
/// The depth that stands for the block being written: what holds no further than its end.
const BLOCK: usize = DEPTH + 1;

/// One form of a slot's value.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
struct Held {
    id: u32,
    made: Stamp,
}
/// A slot while a program is written down. Whoever calls gives as many as it has.
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Slot {
    word: Held,
    float: Held,
    truth: Held,
    /// the word divided by four: where in a buffer
    index: Held,
    /// the value itself, where it is a constant (its id is 1)
    known: Held,
    value: u32,
    /// its variable's id
    variable: u32,
    /// how often it is written; more than once, or as a register is, and it holds for a block only
    writes: u32,
    /// it is read where its value does not hold: it has a variable
    kept: bool,
}

/// What a value is made as.
#[derive(Clone, Copy)]
enum Form {
    Word(u32),
    Float(u32),
    Truth(u32),
    Known(u32),
}

/// A branch or a loop not yet closed.
#[derive(Clone, Copy, Default)]
struct Side {
    is_loop: bool,
    serial: u32,
    /// the labels of what comes after it, of its other side, and of a loop's next turn
    merge: u32,
    other: u32,
    again: u32,
    header: u32,
    /// something goes on to `merge`
    reached: bool,
}

/// A stage's builtins, where each has a variable of its own once it is read.
#[derive(Clone, Copy)]
#[repr(usize)]
enum Given {
    VertexIndex,
    InstanceIndex,
    BaseVertex,
    BaseInstance,
    DrawIndex,
    FragCoord,
    FrontFacing,
    SampleId,
    SampleMask,
    PointCoord,
    PrimitiveId,
    Helper,
    LocalId,
    LocalIndex,
    GroupId,
    Groups,
    SubgroupId,
    Subgroups,
    Lane,
    Layer,
    Lanes,
}
const GIVEN: usize = 21;

/// What the first way through finds out, for the others.
#[derive(Clone, Copy, Default)]
struct Facts {
    used: Interface,
    /// where the reads of each constant buffer at constant places end; past [`UNIFORM_MOST`] for one also read elsewhere
    ends: [u32; BUFFERS as usize],
    /// locations read with perspective, and without
    smooth: u32,
    linear: u32,
    clips: u32,
    discards: bool,
}
/// The bytes of a uniform buffer every device takes (`maxUniformBufferRange` is 16384 at least).
const UNIFORM_MOST: u32 = 16384;

/// The variables of a kind, by number: 0 for one not made.
type Table<const N: usize> = [u32; N];

struct Writer<'m, 'a> {
    m: Module<'m>,
    p: Program<'a>,
    o: &'a Options,
    slots: &'m mut [Slot],
    facts: Facts,
    stage: Stage,

    /// the branches the writing is in, and the serial number of each (the function itself is the first)
    sides: [Side; DEPTH],
    depth: usize,
    open: [u32; BLOCK + 1],
    serial: u32,
    /// the label of the block being written
    block: u32,
    /// nothing gets here: what follows is left out until a side closes
    dead: bool,
    /// of what is left out, the branches opened
    skipped: u32,

    given: Table<GIVEN>,
    attributes: Table<32>,
    varyings: Table<{ VARYINGS as usize }>,
    /// a stage's outputs by what they are: position, size, layer, viewport, clip distances
    outputs: Table<8>,
    colors: Table<{ COLORS as usize + 1 }>,
    inputs: Table<{ COLORS as usize }>,
    ubos: Table<{ BUFFERS as usize }>,
    ssbos: Table<{ BUFFERS as usize }>,
    /// (one number may be read as textures of several types: Metal's null texture is)
    textures: [(u32, u32, u32); 48],
    samplers: Table<{ TEXTURES as usize }>,
    sizes: Table<3>,
    shared: u32,
    scratch: u32,
    table: u32,
    killed: u32,
    pushed: u32,
}

/// Memory a program reads by bytes.
#[derive(Clone, Copy)]
enum Memory {
    /// a buffer's words, any number of them
    /// (and which push constant says how many of them come before its beginning)
    Buffer(u32, Option<u32>),
    /// a uniform buffer's, four together
    Uniform(u32),
    /// the threadgroup's, a lane's own, the constant data: so many words
    Shared(u32, u32),
    Own(u32, u32),
    Table(u32, u32),
}
/// Where in it: a word, and how many bits into that.
struct Place {
    pointer: u32,
    shift: Shift,
}
enum Shift {
    By(u32),
    Id(u32),
}

type Result<T> = core::result::Result<T, Refusal>;

/// SPIR-V's scopes and orders of memory.
const DEVICE: u32 = 1;
const WORKGROUP: u32 = 2;
const SUBGROUP: u32 = 3;
const RELAXED: u32 = 0;

/// A program written down into `out`, and the words it takes: with `out` shorter than that, nothing is there yet.
pub fn translate(
    p: &Program,
    o: &Options,
    slots: &mut [Slot],
    constants: &mut [Constant],
    out: &mut [u32],
) -> Result<(usize, Interface)> {
    let stage = match o.stage {
        0 => Stage::Vertex,
        1 => Stage::Fragment,
        2 => Stage::Kernel,
        _ => return Err(Refusal::Stage),
    };
    let (slot_count, constant_count) = room(p);
    if slots.len() < slot_count || constants.len() < constant_count || !constants.len().is_power_of_two() {
        return Err(Refusal::Room);
    }
    slots.fill(Slot::default());
    let mut facts = look(p, stage, slots)?;
    // which slots have a variable is known after one way through, and how long that makes the module after another
    let mut words = 0;
    let mut places = Places::default();
    for _ in 0..2 {
        let mut w = Writer::new(p, o, stage, slots, facts, Module::new(&mut [], Places::default(), constants));
        w.all()?;
        facts = w.facts;
        (places, words) = w.m.places().ok_or(Refusal::Room)?;
    }
    if let Some(out) = out.get_mut(..words) {
        let mut w = Writer::new(p, o, stage, slots, facts, Module::new(out, places, constants));
        w.all()?;
        if !w.m.finish() {
            return Err(Refusal::Room);
        }
    }
    Ok((words, facts.used))
}

/// What is known of a program before any of it is written.
fn look(p: &Program, stage: Stage, slots: &mut [Slot]) -> Result<Facts> {
    let mut f = Facts::default();
    for i in p.instructions() {
        for (&v, &letter) in i.args.iter().zip(i.op.signature()) {
            if matches!(letter, b'd' | b'e') && v != NONE {
                // (a register is written wherever a value may come from, and read where they meet)
                slots[v as usize].writes += if i.op == Op::Merge { 2 } else { 1 };
            }
        }
        let a = i.args;
        let of = match i.op {
            Op::Attribute => stage == Stage::Vertex,
            Op::Varying | Op::VaryingAt | Op::Target | Op::Kill | Op::KillIf => stage == Stage::Fragment,
            Op::Barrier | Op::LoadShared | Op::StoreShared | Op::SharedAtomic => stage == Stage::Kernel,
            Op::Output => stage != Stage::Kernel,
            _ => true,
        };
        if !of {
            return Err(Refusal::NotOfStage(i.at));
        }
        match i.op {
            Op::LoadUboConst => {
                let end = &mut f.ends[a[1] as usize];
                *end = (*end).max(a[2].saturating_add(a[3]));
            }
            Op::LoadUbo => f.ends[a[1] as usize] = u32::MAX,
            Op::StoreSsbo => f.used.written |= 1 << a[0],
            Op::SsboAtomic => f.used.written |= 1 << a[2],
            Op::ImageStore => f.used.stored |= 1 << a[0],
            Op::Varying | Op::VaryingAt => {
                let location = 1 << (a[1] / 4);
                *[&mut f.smooth, &mut f.linear, &mut f.used.flat][a[2] as usize] |= location;
            }
            Op::Output if stage == Stage::Vertex && (out::CLIP..out::CLIP + 8).contains(&a[0]) => {
                f.clips = f.clips.max(a[0] - out::CLIP + 1);
            }
            Op::Kill | Op::KillIf => f.discards = true,
            _ => {}
        }
    }
    // (one component taken from one vertex makes the whole location one that is: it is one variable)
    let both = f.smooth & f.linear & !f.used.flat;
    if both != 0 {
        return Err(Refusal::Interpolation(both.trailing_zeros()));
    }
    Ok(f)
}

impl<'m, 'a> Writer<'m, 'a> {
    fn new(p: &Program<'a>, o: &'a Options, stage: Stage, slots: &'m mut [Slot], facts: Facts, m: Module<'m>) -> Self {
        for s in slots.iter_mut() {
            *s = Slot { writes: s.writes, kept: s.kept, ..Slot::default() };
        }
        Writer {
            m,
            p: *p,
            o,
            slots,
            facts,
            stage,
            sides: [Side::default(); DEPTH],
            depth: 0,
            open: [0; BLOCK + 1],
            serial: 1,
            block: 0,
            dead: false,
            skipped: 0,
            given: [0; GIVEN],
            attributes: [0; 32],
            varyings: [0; VARYINGS as usize],
            outputs: [0; 8],
            colors: [0; COLORS as usize + 1],
            inputs: [0; COLORS as usize],
            ubos: [0; BUFFERS as usize],
            ssbos: [0; BUFFERS as usize],
            textures: [(0, 0, 0); 48],
            samplers: [0; TEXTURES as usize],
            sizes: [0; 3],
            shared: 0,
            scratch: 0,
            table: 0,
            killed: 0,
            pushed: 0,
        }
    }

    // --- the whole ---

    fn all(&mut self) -> Result<()> {
        let main = self.m.begin();
        self.open[0] = self.next_serial();
        self.new_block();
        if self.facts.discards && self.o.has & DEMOTE == 0 {
            let (bool, no) = (self.m.bool(), self.m.truth(false));
            self.killed = self.m.local(bool, Some(no));
        }
        if self.stage == Stage::Kernel {
            self.sizes();
        }
        if self.stage == Stage::Vertex && self.o.has & POINTS != 0 {
            self.one_pixel();
        }
        let p = self.p;
        for i in p.instructions() {
            // (the part before main ends too, and main goes on from there)
            if i.op == Op::End && i.at < p.main_at {
                continue;
            }
            if self.dead && !self.wakes(i.op) {
                continue;
            }
            self.instruction(&i)?;
        }
        self.finish(main);
        Ok(())
    }

    /// Whether an instruction nothing gets to is written all the same: the end of the side it is on.
    fn wakes(&mut self, op: Op) -> bool {
        match op {
            Op::If | Op::Loop => self.skipped += 1,
            Op::EndIf | Op::EndLoop if self.skipped != 0 => self.skipped -= 1,
            Op::Else => return self.skipped == 0,
            Op::EndIf | Op::EndLoop | Op::End => return true,
            _ => {}
        }
        false
    }

    fn finish(&mut self, main: u32) {
        const ORIGIN_UPPER_LEFT: u32 = 7;
        const EARLY_FRAGMENT_TESTS: u32 = 9;
        const DEPTH_REPLACING: u32 = 12;
        const LOCAL_SIZE: u32 = 17;
        const STENCIL_REPLACING: u32 = 5027;
        let local = self.o.local.map(|n| n.max(1));
        let mut modes: [(u32, &[u32]); 4] = [(0, &[]); 4];
        let mut n = 0;
        let mut mode = |wanted: bool, which: u32, operands| {
            if wanted {
                modes[n] = (which, operands);
                n += 1;
            }
        };
        let model = match self.stage {
            Stage::Vertex => 0,
            Stage::Fragment => {
                mode(true, ORIGIN_UPPER_LEFT, &[]);
                mode(self.p.flags & program::EARLY_TESTS != 0, EARLY_FRAGMENT_TESTS, &[]);
                mode(self.outputs[stage::FRAG_DEPTH] != 0, DEPTH_REPLACING, &[]);
                mode(self.outputs[stage::STENCIL] != 0, STENCIL_REPLACING, &[]);
                4
            }
            Stage::Kernel => {
                mode(true, LOCAL_SIZE, &local);
                5
            }
        };
        self.m.end(main, model, &modes[..n]);
    }

    /// The threadgroup's size, in constants a pipeline may give anew.
    fn sizes(&mut self) {
        const WORKGROUP_SIZE: u32 = 25;
        let uint = self.m.uint();
        for k in 0..3 {
            let n = self.o.local[k].max(1);
            self.sizes[k] = self.m.composite(op::SPEC_CONSTANT, uint, &[n]);
            self.m.decorate(self.sizes[k], decoration::SPEC_ID, &[k as u32]);
        }
        let three = self.m.vector(uint, 3);
        let all = self.m.composite(op::SPEC_CONSTANT_COMPOSITE, three, &self.sizes);
        self.m.decorate(all, decoration::BUILT_IN, &[WORKGROUP_SIZE]);
    }

    // --- blocks ---

    fn next_serial(&mut self) -> u32 {
        self.serial += 1;
        self.serial
    }
    fn new_block(&mut self) {
        self.open[BLOCK] = self.next_serial();
    }
    fn label(&mut self, id: u32) {
        self.m.run(op::LABEL, &[id]);
        self.block = id;
        self.dead = false;
        self.new_block();
    }
    fn go(&mut self, to: u32) {
        self.m.run(op::BRANCH, &[to]);
        self.dead = true;
    }
    fn enter(&mut self, side: Side) {
        self.sides[self.depth] = side;
        self.depth += 1;
        self.open[self.depth] = side.serial;
    }
    /// What comes after a branch or a loop: `reached`, or nothing gets there and the block only has to be.
    fn after(&mut self, side: Side) {
        self.depth -= 1;
        self.label(side.merge);
        if !side.reached {
            self.m.run(op::UNREACHABLE, &[]);
            self.dead = true;
        }
    }

    // --- values ---

    /// How long what is made now for slot `s` holds.
    fn now(&self, s: &Slot) -> Stamp {
        let depth = if s.writes == 1 { self.depth } else { BLOCK };
        Stamp { depth: depth as u32, serial: self.open[depth] }
    }
    fn holds(&self, h: Held) -> bool {
        h.id != 0 && (h.made.depth as usize <= self.depth || h.made.depth as usize == BLOCK) && {
            self.open[h.made.depth as usize] == h.made.serial
        }
    }
    fn known(&self, slot: u32) -> Option<u32> {
        let s = &self.slots[slot as usize];
        self.holds(s.known).then_some(s.value)
    }

    fn define(&mut self, slot: u32, form: Form) {
        let s = self.slots[slot as usize];
        let made = self.now(&s);
        let mut new = Slot { variable: s.variable, writes: s.writes, kept: s.kept, ..Slot::default() };
        match form {
            Form::Word(id) => new.word = Held { id, made },
            Form::Float(id) => new.float = Held { id, made },
            Form::Truth(id) => new.truth = Held { id, made },
            Form::Known(v) => (new.known, new.value) = (Held { id: 1, made }, v),
        }
        self.slots[slot as usize] = new;
        if s.kept {
            let word = self.word(slot);
            let variable = self.variable(slot);
            self.m.run(op::STORE, &[variable, word]);
        }
    }
    fn variable(&mut self, slot: u32) -> u32 {
        if self.slots[slot as usize].variable == 0 {
            let uint = self.m.uint();
            self.slots[slot as usize].variable = self.m.local(uint, None);
        }
        self.slots[slot as usize].variable
    }

    /// A slot's bits.
    fn word(&mut self, slot: u32) -> u32 {
        if let Some(v) = self.known(slot) {
            return self.m.number(v);
        }
        let s = self.slots[slot as usize];
        if self.holds(s.word) {
            return s.word.id;
        }
        let uint = self.m.uint();
        let id = if self.holds(s.float) {
            self.m.value(op::BITCAST, uint, &[s.float.id])
        } else if self.holds(s.truth) {
            let (all, none) = (self.m.number(u32::MAX), self.m.number(0));
            self.m.value(op::SELECT, uint, &[s.truth.id, all, none])
        } else {
            self.slots[slot as usize].kept = true;
            let variable = self.variable(slot);
            self.m.value(op::LOAD, uint, &[variable])
        };
        let made = self.now(&s);
        self.slots[slot as usize].word = Held { id, made };
        id
    }
    /// A slot as a float.
    fn real(&mut self, slot: u32) -> u32 {
        let float = self.m.float();
        if let Some(v) = self.known(slot) {
            return self.m.constant(float, v);
        }
        let s = self.slots[slot as usize];
        if self.holds(s.float) {
            return s.float.id;
        }
        let word = self.word(slot);
        let id = self.m.value(op::BITCAST, float, &[word]);
        let made = self.now(&s);
        self.slots[slot as usize].float = Held { id, made };
        id
    }
    /// A slot as a truth: every bit of it is set, or none.
    fn truth(&mut self, slot: u32) -> u32 {
        if let Some(v) = self.known(slot) {
            return self.m.truth(v != 0);
        }
        let s = self.slots[slot as usize];
        if self.holds(s.truth) {
            return s.truth.id;
        }
        let (word, none, bool) = (self.word(slot), self.m.number(0), self.m.bool());
        let id = self.m.value(op::I_NOT_EQUAL, bool, &[word, none]);
        let made = self.now(&s);
        self.slots[slot as usize].truth = Held { id, made };
        id
    }
    fn has_truth(&self, slot: u32) -> bool {
        self.holds(self.slots[slot as usize].truth) || matches!(self.known(slot), Some(0 | u32::MAX))
    }
    fn has_float(&self, slot: u32) -> bool {
        self.holds(self.slots[slot as usize].float)
    }

    /// An operation on whole numbers.
    fn whole(&mut self, d: u32, op: u32, operands: &[u32]) {
        let uint = self.m.uint();
        let id = self.m.value(op, uint, operands);
        self.define(d, Form::Word(id));
    }
    fn whole_glsl(&mut self, d: u32, which: u32, operands: &[u32]) {
        let uint = self.m.uint();
        let id = self.m.glsl(which, uint, operands);
        self.define(d, Form::Word(id));
    }
    /// One on floats.
    fn floating(&mut self, d: u32, op: u32, operands: &[u32]) {
        let float = self.m.float();
        let id = self.m.value(op, float, operands);
        self.define(d, Form::Float(id));
    }
    fn floating_glsl(&mut self, d: u32, which: u32, operands: &[u32]) {
        let float = self.m.float();
        let id = self.m.glsl(which, float, operands);
        self.define(d, Form::Float(id));
    }
    /// One that says yes or no.
    fn compared(&mut self, d: u32, op: u32, a: u32, b: u32) {
        let bool = self.m.bool();
        let id = self.m.value(op, bool, &[a, b]);
        self.define(d, Form::Truth(id));
    }
    fn add(&mut self, a: u32, number: u32) -> u32 {
        if number == 0 {
            return a;
        }
        let (uint, n) = (self.m.uint(), self.m.number(number));
        self.m.value(op::I_ADD, uint, &[a, n])
    }
    /// Component `k` of a vector as `slot`'s value: a float, or its bits.
    fn component(&mut self, slot: u32, of: u32, element: Element, k: u32) {
        let kind = self.element(element);
        let id = self.m.value(op::COMPOSITE_EXTRACT, kind, &[of, k]);
        self.define_as(slot, id, element);
    }
    fn define_as(&mut self, slot: u32, id: u32, element: Element) {
        let form = match element {
            Element::Float => Form::Float(id),
            Element::Uint => Form::Word(id),
            Element::Int => {
                let uint = self.m.uint();
                Form::Word(self.m.value(op::BITCAST, uint, &[id]))
            }
        };
        self.define(slot, form);
    }
    /// A slot as what an output of this element takes.
    fn as_element(&mut self, slot: u32, element: Element) -> u32 {
        match element {
            Element::Float => self.real(slot),
            Element::Uint => self.word(slot),
            Element::Int => {
                let (word, int) = (self.word(slot), self.m.int());
                self.m.value(op::BITCAST, int, &[word])
            }
        }
    }
    fn element(&mut self, e: Element) -> u32 {
        match e {
            Element::Float => self.m.float(),
            Element::Uint => self.m.uint(),
            Element::Int => self.m.int(),
        }
    }
    /// The slots there are of these, as a vector of `element`.
    fn vector(&mut self, of: &[u32], element: Element) -> (u32, u32) {
        let mut ids = [0; 4];
        let mut n = 0;
        for &slot in of.iter().filter(|&&s| s != NONE).take(4) {
            ids[n] = self.as_element(slot, element);
            n += 1;
        }
        (self.gathered(&ids[..n], element), n as u32)
    }
    fn gathered(&mut self, ids: &[u32], element: Element) -> u32 {
        if let &[one] = ids {
            return one;
        }
        let kind = self.element(element);
        let vector = self.m.vector(kind, ids.len() as u32);
        self.m.value(op::COMPOSITE_CONSTRUCT, vector, ids)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::program::{tests::program, KINDS};
    use crate::spirv::HEADER;

    fn options(stage: Stage) -> Options {
        Options {
            stage: stage as u32,
            set: 0,
            local: [8, 8, 1],
            shared_bytes: 64,
            flat: 0,
            attributes: [0; 2],
            colors: 0,
            samples: 1,
            texels: 0,
            has: DEMOTE | STENCIL_EXPORT | LAYER_FROM_VERTEX,
            alpha: 0,
            moved: [0; 2],
            push: 0,
            textures: [Texture { dim: 1, ..Texture::default() }; TEXTURES as usize],
        }
    }
    fn written(words: &[u32], o: &Options) -> core::result::Result<(Vec<u32>, Interface), Refusal> {
        let p = Program::open(words).expect("a program");
        let (slots, constants) = room(&p);
        let mut slots = vec![Slot::default(); slots];
        let mut constants = vec![Constant::default(); constants];
        // (without room: only how long it is)
        let (length, _) = translate(&p, o, &mut slots, &mut constants, &mut [])?;
        let mut out = vec![0; length];
        let (again, uses) = translate(&p, o, &mut slots, &mut constants, &mut out)?;
        assert_eq!(again, length);
        Ok((out, uses))
    }
    /// Every instruction as long as it says, every block ended once and by its last instruction, every id under the bound.
    fn holds(module: &[u32]) {
        let (mut at, mut inside, mut functions) = (HEADER as usize, false, 0);
        while at < module.len() {
            let (kind, length) = (module[at] & 0xffff, (module[at] >> 16) as usize);
            assert!(length != 0 && at + length <= module.len(), "word {at}");
            match kind {
                op::LABEL => {
                    assert!(!inside, "a block in a block, word {at}");
                    assert!(module[at + 1] < module[3]);
                    inside = true;
                }
                op::BRANCH | op::BRANCH_CONDITIONAL | op::RETURN | op::UNREACHABLE => {
                    assert!(inside, "an end of no block, word {at}");
                    inside = false;
                }
                op::FUNCTION => functions += 1,
                op::FUNCTION_END => assert!(!inside, "a function that ends in a block"),
                _ => {}
            }
            at += length;
        }
        assert_eq!((at, functions), (module.len(), 1));
    }
    fn count(module: &[u32], wanted: u32) -> usize {
        let (mut at, mut n) = (HEADER as usize, 0);
        while at < module.len() {
            n += usize::from(module[at] & 0xffff == wanted);
            at += (module[at] >> 16) as usize;
        }
        n
    }

    #[test]
    fn every_instruction_has_a_stage_it_is_written_down_for() {
        for n in 0..KINDS as u32 {
            let i = Op::numbered(n).unwrap();
            if matches!(i, Op::If | Op::Else | Op::EndIf | Op::Loop | Op::EndLoop | Op::Break | Op::Continue | Op::End) {
                continue;
            }
            let mut done = 0;
            for number in [0, 1, 4] {
                let a: Vec<u32> = i
                    .signature()
                    .iter()
                    .enumerate()
                    .map(|(k, letter)| match letter {
                        b'i' => number,
                        b'd' | b'e' => 2 + k as u32,
                        _ => k as u32 & 1,
                    })
                    .collect();
                let before: &[(Op, &[u32])] = &[(Op::Const, &[0, 1]), (Op::Const, &[1, 2])];
                let w = program(before, &[(i, &a), (Op::End, &[])], 8, &[1, 2, 3]);
                if Program::open(&w).is_err() {
                    continue;
                }
                for stage in [Stage::Vertex, Stage::Fragment, Stage::Kernel] {
                    if let Ok((module, _)) = written(&w, &options(stage)) {
                        holds(&module);
                        done += 1;
                    }
                }
            }
            assert_ne!(done, 0, "{i:?}");
        }
    }

    #[test]
    fn a_loop_goes_on_until_it_is_left() {
        // while (true) { if (i == 5) break; i += 1; } buffer[0] = i
        let main: &[(Op, &[u32])] = &[
            (Op::Merge, &[2, 0]),
            (Op::Loop, &[]),
            (Op::Ieq, &[3, 2, 1]),
            (Op::If, &[3, 5]),
            (Op::Break, &[]),
            (Op::EndIf, &[5]),
            (Op::IaddI, &[4, 2, 1]),
            (Op::Merge, &[2, 4]),
            (Op::EndLoop, &[2]),
            (Op::StoreSsbo, &[3, 0, 0, 4, 2]),
            (Op::End, &[]),
        ];
        let w = program(&[(Op::Const, &[0, 0]), (Op::Const, &[1, 5])], main, 5, &[]);
        let (module, uses) = written(&w, &options(Stage::Kernel)).unwrap();
        holds(&module);
        assert_eq!((count(&module, op::LOOP_MERGE), count(&module, op::SELECTION_MERGE)), (1, 1));
        // (the one value that crosses the loop's turns)
        assert_eq!(count(&module, op::VARIABLE), 2);
        assert_eq!((uses.device, uses.written), (1 << 3, 1 << 3));
    }

    #[test]
    fn an_offset_is_added_in_bytes() {
        // (word 1 of a buffer from an offset of -4: 2^30 - 1 + 2 would be a word far outside)
        let main: &[(Op, &[u32])] = &[
            (Op::System, &[0, 23]),
            (Op::LoadSsbo, &[1, 0, 0, 8, 4]),
            (Op::StoreSsbo, &[1, 0, 4, 4, 1]),
            (Op::End, &[]),
        ];
        let (module, _) = written(&program(&[], main, 2, &[]), &options(Stage::Kernel)).unwrap();
        let mut at = HEADER as usize;
        let mut last = 0;
        while at < module.len() {
            let kind = module[at] & 0xffff;
            if kind == op::SHIFT_RIGHT_LOGICAL {
                assert_eq!(last, op::I_ADD);
            }
            last = kind;
            at += (module[at] >> 16) as usize;
        }
        assert_eq!((count(&module, op::SHIFT_RIGHT_LOGICAL), count(&module, op::I_ADD)), (2, 2));
    }

    #[test]
    fn a_buffer_bound_early_is_read_from_its_beginning() {
        let main: &[(Op, &[u32])] = &[(Op::LoadUboConst, &[0, 2, 8, 4]), (Op::StoreSsbo, &[1, 0, 4, 4, 0]), (Op::End, &[])];
        let w = program(&[], main, 1, &[]);
        let mut o = options(Stage::Kernel);
        let (_, uses) = written(&w, &o).unwrap();
        assert_eq!((uses.uniform, uses.constant), (1 << 2, 0));
        o.moved = [1 << 2, 1 << 1];
        let (module, uses) = written(&w, &o).unwrap();
        holds(&module);
        // (added to a word's number, so it is no uniform buffer any more)
        assert_eq!((uses.uniform, uses.constant), (0, 1 << 2));
        assert_eq!(count(&module, op::I_ADD), 3);
    }

    #[test]
    fn small_tables_are_refused() {
        let w = program(&[(Op::Const, &[0, 1])], &[(Op::Mov, &[1, 0]), (Op::End, &[])], 2, &[]);
        let p = Program::open(&w).unwrap();
        let mut constants = vec![Constant::default(); room(&p).1];
        let few = translate(&p, &options(Stage::Kernel), &mut [Slot::default()], &mut constants, &mut []);
        assert_eq!(few.unwrap_err(), Refusal::Room);
        let mut o = options(Stage::Kernel);
        o.stage = 3;
        assert_eq!(written(&w, &o).unwrap_err(), Refusal::Stage);
    }
}
