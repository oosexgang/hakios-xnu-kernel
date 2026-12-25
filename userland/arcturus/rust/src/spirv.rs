//! A SPIR-V module written down (the Khronos specification, version 1.3, which is what Vulkan 1.1 takes): its sections in
//! the order a module has them, a type or a constant once however often it is asked for. [`crate::to_spirv`] says what is in
//! one.
//!
//! Nothing here allocates. A module is written by going the same way more than once: with no room given the words are only
//! counted, section by section, and once each section's place is known they are put there.

/// The instructions used, by the specification's numbers.
#[allow(missing_docs)]
pub mod op {
    pub const EXTENSION: u32 = 10;
    pub const EXT_INST_IMPORT: u32 = 11;
    pub const EXT_INST: u32 = 12;
    pub const MEMORY_MODEL: u32 = 14;
    pub const ENTRY_POINT: u32 = 15;
    pub const EXECUTION_MODE: u32 = 16;
    pub const CAPABILITY: u32 = 17;
    pub const TYPE_VOID: u32 = 19;
    pub const TYPE_BOOL: u32 = 20;
    pub const TYPE_INT: u32 = 21;
    pub const TYPE_FLOAT: u32 = 22;
    pub const TYPE_VECTOR: u32 = 23;
    pub const TYPE_IMAGE: u32 = 25;
    pub const TYPE_SAMPLER: u32 = 26;
    pub const TYPE_SAMPLED_IMAGE: u32 = 27;
    pub const TYPE_ARRAY: u32 = 28;
    pub const TYPE_RUNTIME_ARRAY: u32 = 29;
    pub const TYPE_STRUCT: u32 = 30;
    pub const TYPE_POINTER: u32 = 32;
    pub const TYPE_FUNCTION: u32 = 33;
    pub const CONSTANT_TRUE: u32 = 41;
    pub const CONSTANT_FALSE: u32 = 42;
    pub const CONSTANT: u32 = 43;
    pub const CONSTANT_COMPOSITE: u32 = 44;
    pub const CONSTANT_NULL: u32 = 46;
    pub const SPEC_CONSTANT: u32 = 50;
    pub const SPEC_CONSTANT_COMPOSITE: u32 = 51;
    pub const FUNCTION: u32 = 54;
    pub const FUNCTION_END: u32 = 56;
    pub const VARIABLE: u32 = 59;
    pub const LOAD: u32 = 61;
    pub const STORE: u32 = 62;
    pub const ACCESS_CHAIN: u32 = 65;
    pub const ARRAY_LENGTH: u32 = 68;
    pub const DECORATE: u32 = 71;
    pub const MEMBER_DECORATE: u32 = 72;
    pub const COMPOSITE_CONSTRUCT: u32 = 80;
    pub const COMPOSITE_EXTRACT: u32 = 81;
    pub const SAMPLED_IMAGE: u32 = 86;
    pub const IMAGE_SAMPLE_IMPLICIT_LOD: u32 = 87;
    pub const IMAGE_SAMPLE_EXPLICIT_LOD: u32 = 88;
    pub const IMAGE_SAMPLE_DREF_IMPLICIT_LOD: u32 = 89;
    pub const IMAGE_SAMPLE_DREF_EXPLICIT_LOD: u32 = 90;
    pub const IMAGE_FETCH: u32 = 95;
    pub const IMAGE_GATHER: u32 = 96;
    pub const IMAGE_DREF_GATHER: u32 = 97;
    pub const IMAGE_READ: u32 = 98;
    pub const IMAGE_WRITE: u32 = 99;
    pub const IMAGE_QUERY_SIZE_LOD: u32 = 103;
    pub const IMAGE_QUERY_SIZE: u32 = 104;
    pub const IMAGE_QUERY_LOD: u32 = 105;
    pub const IMAGE_QUERY_LEVELS: u32 = 106;
    pub const IMAGE_QUERY_SAMPLES: u32 = 107;
    pub const CONVERT_F_TO_U: u32 = 109;
    pub const CONVERT_F_TO_S: u32 = 110;
    pub const CONVERT_S_TO_F: u32 = 111;
    pub const CONVERT_U_TO_F: u32 = 112;
    pub const BITCAST: u32 = 124;
    pub const S_NEGATE: u32 = 126;
    pub const F_NEGATE: u32 = 127;
    pub const I_ADD: u32 = 128;
    pub const F_ADD: u32 = 129;
    pub const I_SUB: u32 = 130;
    pub const F_SUB: u32 = 131;
    pub const I_MUL: u32 = 132;
    pub const F_MUL: u32 = 133;
    pub const U_DIV: u32 = 134;
    pub const S_DIV: u32 = 135;
    pub const F_DIV: u32 = 136;
    pub const U_MOD: u32 = 137;
    pub const U_MUL_EXTENDED: u32 = 151;
    pub const S_MUL_EXTENDED: u32 = 152;
    pub const LOGICAL_OR: u32 = 166;
    pub const LOGICAL_AND: u32 = 167;
    pub const LOGICAL_NOT: u32 = 168;
    pub const SELECT: u32 = 169;
    pub const I_EQUAL: u32 = 170;
    pub const I_NOT_EQUAL: u32 = 171;
    pub const U_GREATER_THAN_EQUAL: u32 = 174;
    pub const S_GREATER_THAN_EQUAL: u32 = 175;
    pub const U_LESS_THAN: u32 = 176;
    pub const S_LESS_THAN: u32 = 177;
    pub const F_ORD_EQUAL: u32 = 180;
    pub const F_UNORD_NOT_EQUAL: u32 = 183;
    pub const F_ORD_LESS_THAN: u32 = 184;
    pub const F_ORD_GREATER_THAN_EQUAL: u32 = 190;
    pub const SHIFT_RIGHT_LOGICAL: u32 = 194;
    pub const SHIFT_RIGHT_ARITHMETIC: u32 = 195;
    pub const SHIFT_LEFT_LOGICAL: u32 = 196;
    pub const BITWISE_OR: u32 = 197;
    pub const BITWISE_XOR: u32 = 198;
    pub const BITWISE_AND: u32 = 199;
    pub const NOT: u32 = 200;
    pub const BIT_REVERSE: u32 = 204;
    pub const BIT_COUNT: u32 = 205;
    pub const DPDX: u32 = 207;
    pub const DPDY: u32 = 208;
    pub const CONTROL_BARRIER: u32 = 224;
    pub const ATOMIC_LOAD: u32 = 227;
    pub const ATOMIC_EXCHANGE: u32 = 229;
    pub const ATOMIC_COMPARE_EXCHANGE: u32 = 230;
    pub const ATOMIC_I_ADD: u32 = 234;
    pub const ATOMIC_S_MIN: u32 = 236;
    pub const ATOMIC_U_MIN: u32 = 237;
    pub const ATOMIC_S_MAX: u32 = 238;
    pub const ATOMIC_U_MAX: u32 = 239;
    pub const ATOMIC_AND: u32 = 240;
    pub const ATOMIC_OR: u32 = 241;
    pub const ATOMIC_XOR: u32 = 242;
    pub const PHI: u32 = 245;
    pub const LOOP_MERGE: u32 = 246;
    pub const SELECTION_MERGE: u32 = 247;
    pub const LABEL: u32 = 248;
    pub const BRANCH: u32 = 249;
    pub const BRANCH_CONDITIONAL: u32 = 250;
    pub const KILL: u32 = 252;
    pub const RETURN: u32 = 253;
    pub const UNREACHABLE: u32 = 255;
    pub const GROUP_ELECT: u32 = 333;
    pub const GROUP_ALL: u32 = 334;
    pub const GROUP_ANY: u32 = 335;
    pub const GROUP_BROADCAST_FIRST: u32 = 338;
    pub const GROUP_BALLOT: u32 = 339;
    pub const GROUP_SHUFFLE: u32 = 345;
    pub const GROUP_I_ADD: u32 = 349;
    pub const GROUP_QUAD_BROADCAST: u32 = 365;
    pub const GROUP_QUAD_SWAP: u32 = 366;
    pub const DEMOTE: u32 = 5380;
}
/// `GLSL.std.450`'s instructions.
#[allow(missing_docs)]
pub mod glsl {
    pub const ROUND_EVEN: u32 = 2;
    pub const TRUNC: u32 = 3;
    pub const F_ABS: u32 = 4;
    pub const S_ABS: u32 = 5;
    pub const F_SIGN: u32 = 6;
    pub const FLOOR: u32 = 8;
    pub const CEIL: u32 = 9;
    pub const FRACT: u32 = 10;
    pub const SIN: u32 = 13;
    pub const COS: u32 = 14;
    pub const EXP2: u32 = 29;
    pub const LOG2: u32 = 30;
    pub const SQRT: u32 = 31;
    pub const INVERSE_SQRT: u32 = 32;
    pub const U_MIN: u32 = 38;
    pub const S_MIN: u32 = 39;
    pub const U_MAX: u32 = 41;
    pub const S_MAX: u32 = 42;
    pub const FMA: u32 = 50;
    pub const PACK_HALF: u32 = 58;
    pub const UNPACK_HALF: u32 = 62;
    pub const FIND_LSB: u32 = 73;
    pub const FIND_S_MSB: u32 = 74;
    pub const FIND_U_MSB: u32 = 75;
    pub const INTERPOLATE_AT_OFFSET: u32 = 78;
    pub const N_MIN: u32 = 79;
    pub const N_MAX: u32 = 80;
    pub const N_CLAMP: u32 = 81;
}
/// What a module asks of the device.
#[allow(missing_docs)]
pub mod capability {
    pub const SHADER: u32 = 1;
    pub const GEOMETRY: u32 = 2;
    pub const CLIP_DISTANCE: u32 = 32;
    pub const IMAGE_CUBE_ARRAY: u32 = 34;
    pub const SAMPLE_RATE_SHADING: u32 = 35;
    pub const INPUT_ATTACHMENT: u32 = 40;
    pub const SAMPLED_1D: u32 = 43;
    pub const IMAGE_1D: u32 = 44;
    pub const SAMPLED_CUBE_ARRAY: u32 = 45;
    pub const MORE_IMAGE_FORMATS: u32 = 49;
    pub const IMAGE_QUERY: u32 = 50;
    pub const INTERPOLATION_FUNCTION: u32 = 52;
    pub const READ_WITHOUT_FORMAT: u32 = 55;
    pub const WRITE_WITHOUT_FORMAT: u32 = 56;
    pub const GROUP: u32 = 61;
    pub const GROUP_VOTE: u32 = 62;
    pub const GROUP_ARITHMETIC: u32 = 63;
    pub const GROUP_BALLOT: u32 = 64;
    pub const GROUP_SHUFFLE: u32 = 65;
    pub const GROUP_CLUSTERED: u32 = 67;
    pub const GROUP_QUAD: u32 = 68;
    pub const DRAW_PARAMETERS: u32 = 4427;
    pub const STENCIL_EXPORT: u32 = 5013;
    pub const LAYER_FROM_VERTEX: u32 = 5254;
    pub const DEMOTE: u32 = 5379;
}
/// The decorations used.
#[allow(missing_docs)]
pub mod decoration {
    pub const SPEC_ID: u32 = 1;
    pub const BLOCK: u32 = 2;
    pub const ARRAY_STRIDE: u32 = 6;
    pub const BUILT_IN: u32 = 11;
    pub const NO_PERSPECTIVE: u32 = 13;
    pub const FLAT: u32 = 14;
    pub const SAMPLE: u32 = 17;
    pub const INVARIANT: u32 = 18;
    pub const NON_WRITABLE: u32 = 24;
    pub const NON_READABLE: u32 = 25;
    pub const LOCATION: u32 = 30;
    pub const INDEX: u32 = 32;
    pub const BINDING: u32 = 33;
    pub const DESCRIPTOR_SET: u32 = 34;
    pub const OFFSET: u32 = 35;
    pub const INPUT_ATTACHMENT_INDEX: u32 = 43;
}
/// Where a variable lies.
#[allow(missing_docs)]
pub mod storage {
    pub const UNIFORM_CONSTANT: u32 = 0;
    pub const INPUT: u32 = 1;
    pub const UNIFORM: u32 = 2;
    pub const OUTPUT: u32 = 3;
    pub const WORKGROUP: u32 = 4;
    pub const PRIVATE: u32 = 6;
    pub const FUNCTION: u32 = 7;
    pub const PUSH_CONSTANT: u32 = 9;
    pub const IMAGE: u32 = 11;
    pub const STORAGE_BUFFER: u32 = 12;
}

/// A module's parts, in the order they are written.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(usize)]
pub enum Section {
    /// `OpCapability`
    Capabilities,
    /// `OpExtension`
    Extensions,
    /// the import of `GLSL.std.450`, the memory model, the entry point and its modes
    Model,
    /// `OpDecorate`
    Decorations,
    /// types, constants and the variables outside of the function
    Globals,
    /// the function's beginning, with its variables
    Locals,
    /// its instructions
    Body,
}
const SECTIONS: usize = 7;
/// The words before the first section.
pub(crate) const HEADER: u32 = 5;

/// A constant already written: of which type, its bits, its id (0: a free place).
#[derive(Clone, Copy, Debug, Default)]
#[repr(C)]
pub struct Constant {
    kind: u32,
    value: u32,
    id: u32,
}
/// A type already written: its instruction, what tells it from another with the same operands, and those.
#[derive(Clone, Copy)]
struct Type {
    op: u32,
    layout: u32,
    operands: [u32; OPERANDS],
    count: usize,
    id: u32,
}
const OPERANDS: usize = 7;
const TYPES: usize = 128;
const CAPABILITIES: usize = 32;
const INTERFACE: usize = 96;

/// How many places a table of constants has to have for a program of `words`: a power of two, never full.
pub fn constants_for(words: usize) -> usize {
    (4 * words).clamp(1024, 1 << 24).next_power_of_two()
}

/// Where a module's sections begin.
#[derive(Clone, Copy, Debug, Default)]
pub struct Places([u32; SECTIONS]);

/// A module being written.
pub struct Module<'a> {
    out: &'a mut [u32],
    start: [u32; SECTIONS],
    at: [u32; SECTIONS],
    next: u32,
    constants: &'a mut [Constant],
    held: usize,
    types: [Type; TYPES],
    type_count: usize,
    capabilities: [u32; CAPABILITIES],
    capability_count: usize,
    interface: [u32; INTERFACE],
    interface_count: usize,
    glsl: u32,
    full: bool,
}

impl<'a> Module<'a> {
    /// A module into `out`, each section at its place; with none of either only counted. `constants` is
    /// [`constants_for`] long.
    pub fn new(out: &'a mut [u32], places: Places, constants: &'a mut [Constant]) -> Self {
        constants.fill(Constant::default());
        let none = Type { op: 0, layout: 0, operands: [0; OPERANDS], count: 0, id: 0 };
        let mut m = Module {
            out,
            start: places.0,
            at: places.0,
            next: 1,
            constants,
            held: 0,
            types: [none; TYPES],
            type_count: 0,
            capabilities: [0; CAPABILITIES],
            capability_count: 0,
            interface: [0; INTERFACE],
            interface_count: 0,
            glsl: 0,
            full: false,
        };
        m.glsl = m.id();
        m.capability(capability::SHADER);
        m
    }

    /// A new id.
    pub fn id(&mut self) -> u32 {
        self.next += 1;
        self.next - 1
    }
    /// An instruction into a section, its operands in up to three parts.
    pub fn put(&mut self, section: Section, op: u32, parts: [&[u32]; 3]) {
        let count = 1 + parts.iter().map(|p| p.len()).sum::<usize>();
        self.full |= count > 0xffff;
        let s = section as usize;
        let from = self.at[s] as usize;
        self.at[s] += count as u32;
        if let Some(room) = self.out.get_mut(from..from + count) {
            let words = core::iter::once((count as u32) << 16 | op).chain(parts.into_iter().flatten().copied());
            for (to, word) in room.iter_mut().zip(words) {
                *to = word;
            }
        }
    }
    /// An instruction of the function's body that gives nothing.
    pub fn run(&mut self, op: u32, operands: &[u32]) {
        self.put(Section::Body, op, [operands, &[], &[]]);
    }
    /// One that gives a value of type `kind`, which is what comes back.
    pub fn value(&mut self, op: u32, kind: u32, operands: &[u32]) -> u32 {
        self.value_more(op, kind, operands, &[])
    }
    /// The same, with operands in two parts.
    pub fn value_more(&mut self, op: u32, kind: u32, operands: &[u32], more: &[u32]) -> u32 {
        let id = self.id();
        self.put(Section::Body, op, [&[kind, id], operands, more]);
        id
    }
    /// One of `GLSL.std.450`'s.
    pub fn glsl(&mut self, which: u32, kind: u32, operands: &[u32]) -> u32 {
        let set = self.glsl;
        self.value_more(op::EXT_INST, kind, &[set, which], operands)
    }

    /// The device has to have `which`.
    pub fn capability(&mut self, which: u32) {
        if self.capabilities[..self.capability_count].contains(&which) {
            return;
        }
        match self.capabilities.get_mut(self.capability_count) {
            Some(place) => *place = which,
            None => return self.full = true,
        }
        self.capability_count += 1;
        self.put(Section::Capabilities, op::CAPABILITY, [&[which], &[], &[]]);
    }
    /// ...which an extension brings.
    pub fn extension(&mut self, name: &str, which: u32) {
        if self.capabilities[..self.capability_count].contains(&which) {
            return;
        }
        let (words, n) = literal(name);
        self.put(Section::Extensions, op::EXTENSION, [&words[..n], &[], &[]]);
        self.capability(which);
    }
    /// The capabilities asked for.
    pub fn capabilities(&self) -> &[u32] {
        &self.capabilities[..self.capability_count]
    }

    /// The type `op` makes of `operands`, once. `layout` tells apart two that differ in what they are decorated with: the
    /// second answer is whether it is new, and has no decorations yet.
    pub fn laid_out(&mut self, op: u32, layout: u32, operands: &[u32]) -> (u32, bool) {
        let known = &self.types[..self.type_count];
        if let Some(t) = known.iter().find(|t| t.op == op && t.layout == layout && t.operands[..t.count] == *operands) {
            return (t.id, false);
        }
        let id = self.id();
        self.put(Section::Globals, op, [&[id], operands, &[]]);
        let mut t = Type { op, layout, operands: [0; OPERANDS], count: operands.len(), id };
        match (self.types.get_mut(self.type_count), t.operands.get_mut(..operands.len())) {
            (Some(place), Some(o)) => {
                o.copy_from_slice(operands);
                *place = t;
                self.type_count += 1;
            }
            _ => self.full = true,
        }
        (id, true)
    }
    /// The same, for one with no decorations.
    pub fn kind(&mut self, op: u32, operands: &[u32]) -> u32 {
        self.laid_out(op, 0, operands).0
    }
    /// 32 bits, not signed: what every value here is unless something says otherwise.
    pub fn uint(&mut self) -> u32 {
        self.kind(op::TYPE_INT, &[32, 0])
    }
    /// 32 bits, signed.
    pub fn int(&mut self) -> u32 {
        self.kind(op::TYPE_INT, &[32, 1])
    }
    /// A 32-bit float.
    pub fn float(&mut self) -> u32 {
        self.kind(op::TYPE_FLOAT, &[32])
    }
    /// True or false.
    pub fn bool(&mut self) -> u32 {
        self.kind(op::TYPE_BOOL, &[])
    }
    /// `n` of `of`; for one, `of` itself.
    pub fn vector(&mut self, of: u32, n: u32) -> u32 {
        if n == 1 { of } else { self.kind(op::TYPE_VECTOR, &[of, n]) }
    }
    /// A pointer to a `to` lying in `class`.
    pub fn pointer(&mut self, class: u32, to: u32) -> u32 {
        self.kind(op::TYPE_POINTER, &[class, to])
    }

    /// The constant with these bits, of a type of 32.
    pub fn constant(&mut self, kind: u32, value: u32) -> u32 {
        let mask = self.constants.len().wrapping_sub(1);
        let mut at = (value ^ kind.rotate_left(16)).wrapping_mul(0x9e37_79b1) as usize;
        at ^= at >> 15;
        // (a quarter stays free, so that the search ends)
        if self.held >= self.constants.len() / 4 * 3 {
            self.full = true;
            return 0;
        }
        loop {
            at &= mask;
            let c = self.constants[at];
            if c.id == 0 {
                break;
            }
            if c.kind == kind && c.value == value {
                return c.id;
            }
            at += 1;
        }
        let id = self.id();
        self.held += 1;
        self.constants[at] = Constant { kind, value, id };
        self.put(Section::Globals, op::CONSTANT, [&[kind, id, value], &[], &[]]);
        id
    }
    /// A number.
    pub fn number(&mut self, n: u32) -> u32 {
        let uint = self.uint();
        self.constant(uint, n)
    }
    /// A float.
    pub fn real(&mut self, x: f32) -> u32 {
        let float = self.float();
        self.constant(float, x.to_bits())
    }
    /// True, or false.
    pub fn truth(&mut self, yes: bool) -> u32 {
        // (written as the types are: there are two)
        let bool = self.bool();
        let op = if yes { op::CONSTANT_TRUE } else { op::CONSTANT_FALSE };
        self.global(op, bool, &[])
    }
    /// Zeros of any type.
    pub fn null(&mut self, kind: u32) -> u32 {
        self.global(op::CONSTANT_NULL, kind, &[])
    }
    /// Something of the globals' that has a type, once.
    fn global(&mut self, op: u32, kind: u32, operands: &[u32]) -> u32 {
        let known = &self.types[..self.type_count];
        if let Some(t) = known.iter().find(|t| t.op == op && t.layout == kind) {
            return t.id;
        }
        let id = self.id();
        self.put(Section::Globals, op, [&[kind, id], operands, &[]]);
        match self.types.get_mut(self.type_count) {
            Some(place) => *place = Type { op, layout: kind, operands: [0; OPERANDS], count: 0, id },
            None => self.full = true,
        }
        self.type_count = (self.type_count + 1).min(TYPES);
        id
    }
    /// A constant made of others, written each time it is asked for.
    pub fn composite(&mut self, op: u32, kind: u32, of: &[u32]) -> u32 {
        let id = self.id();
        self.put(Section::Globals, op, [&[kind, id], of, &[]]);
        id
    }

    /// An array of `words` numbers under the id `id`: `data`, every one of them asked for by [`Module::number`] before, and
    /// zeros after them.
    pub fn numbers(&mut self, array: u32, id: u32, data: &[u32], words: u32) {
        let none = self.number(0);
        let count = words as usize + 3;
        self.full |= count > 0xffff;
        let from = self.at[Section::Globals as usize] as usize;
        self.at[Section::Globals as usize] += count as u32;
        let uint = self.uint();
        for (k, at) in (from..from + count).enumerate() {
            let word = match k {
                0 => (count as u32) << 16 | op::CONSTANT_COMPOSITE,
                1 => array,
                2 => id,
                _ => data.get(k - 3).map_or(none, |&v| self.constant(uint, v)),
            };
            if let Some(place) = self.out.get_mut(at) {
                *place = word;
            }
        }
    }

    /// A variable outside of the function; what `with` names is what it begins with.
    pub fn variable(&mut self, class: u32, of: u32, with: Option<u32>) -> u32 {
        let pointer = self.pointer(class, of);
        let id = self.id();
        self.put(Section::Globals, op::VARIABLE, [&[pointer, id, class], with.as_slice(), &[]]);
        if class == storage::INPUT || class == storage::OUTPUT {
            match self.interface.get_mut(self.interface_count) {
                Some(place) => *place = id,
                None => self.full = true,
            }
            self.interface_count = (self.interface_count + 1).min(INTERFACE);
        }
        id
    }
    /// A variable of the function's.
    pub fn local(&mut self, of: u32, with: Option<u32>) -> u32 {
        let pointer = self.pointer(storage::FUNCTION, of);
        let id = self.id();
        self.put(Section::Locals, op::VARIABLE, [&[pointer, id, storage::FUNCTION], with.as_slice(), &[]]);
        id
    }
    /// A decoration.
    pub fn decorate(&mut self, what: u32, how: u32, operands: &[u32]) {
        self.put(Section::Decorations, op::DECORATE, [&[what, how], operands, &[]]);
    }

    /// The function's beginning, and the entry point it is; the label of its first block.
    pub fn begin(&mut self) -> u32 {
        let void = self.kind(op::TYPE_VOID, &[]);
        let function = self.kind(op::TYPE_FUNCTION, &[void]);
        let (main, first) = (self.id(), self.id());
        self.put(Section::Locals, op::FUNCTION, [&[void, main, 0, function], &[], &[]]);
        self.put(Section::Locals, op::LABEL, [&[first], &[], &[]]);
        main
    }
    /// The function `main` ended, run as `model` in the modes given, each with its operands.
    pub fn end(&mut self, main: u32, model: u32, modes: &[(u32, &[u32])]) {
        const LOGICAL: u32 = 0;
        const GLSL450: u32 = 1;
        self.run(op::FUNCTION_END, &[]);
        let (words, n) = literal("GLSL.std.450");
        let glsl = self.glsl;
        self.put(Section::Model, op::EXT_INST_IMPORT, [&[glsl], &words[..n], &[]]);
        self.put(Section::Model, op::MEMORY_MODEL, [&[LOGICAL, GLSL450], &[], &[]]);
        let (words, n) = literal("main");
        let (list, count) = (self.interface, self.interface_count);
        self.put(Section::Model, op::ENTRY_POINT, [&[model, main], &words[..n], &list[..count]]);
        for &(mode, operands) in modes {
            self.put(Section::Model, op::EXECUTION_MODE, [&[main, mode], operands, &[]]);
        }
    }

    /// Where the sections go once it is known how long each is, and the words of the whole; none when a table was too small.
    pub fn places(&self) -> Option<(Places, usize)> {
        let (mut places, mut at) = (Places::default(), HEADER);
        for s in 0..SECTIONS {
            places.0[s] = at;
            at = at.checked_add(self.at[s] - self.start[s])?;
        }
        (!self.full).then_some((places, at as usize))
    }
    /// The header, once the rest is there: whether every section is as long as it was counted.
    pub fn finish(&mut self) -> bool {
        const MAGIC: u32 = 0x0723_0203;
        const VERSION: u32 = 0x0001_0300;
        let next = self.next;
        let ends = (1..SECTIONS).all(|s| self.at[s - 1] == self.start[s]);
        let whole = self.at[SECTIONS - 1] as usize == self.out.len();
        match self.out.first_chunk_mut::<{ HEADER as usize }>() {
            Some(h) if ends && whole && !self.full => *h = [MAGIC, VERSION, 0, next, 0],
            _ => return false,
        }
        true
    }
}

/// A name as a module holds it, the zero after it included, and how many words that is.
fn literal(name: &str) -> ([u32; 16], usize) {
    let mut words = [0u32; 16];
    debug_assert!(name.len() < 64);
    for (i, &b) in name.as_bytes().iter().enumerate().take(63) {
        words[i / 4] |= u32::from(b) << (8 * (i % 4));
    }
    (words, name.len() / 4 + 1)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn small(m: &mut Module) {
        let main = m.begin();
        let two = m.number(2);
        let uint = m.uint();
        let four = m.value(op::I_ADD, uint, &[two, two]);
        assert_eq!(m.number(2), two);
        let _ = m.value(op::I_ADD, uint, &[four, two]);
        m.run(op::RETURN, &[]);
        m.end(main, 5, &[(17, &[1, 1, 1])]);
    }

    #[test]
    fn a_module_is_as_long_as_it_was_counted() {
        let mut table = vec![Constant::default(); constants_for(0)];
        let mut m = Module::new(&mut [], Places::default(), &mut table);
        small(&mut m);
        let (places, words) = m.places().unwrap();
        let mut out = vec![0; words];
        let mut m = Module::new(&mut out, places, &mut table);
        small(&mut m);
        assert!(m.finish());
        assert_eq!(out[0], 0x0723_0203);
        // every instruction as long as it says, to the last word
        let mut at = 5;
        while at < out.len() {
            assert_ne!(out[at] >> 16, 0);
            at += (out[at] >> 16) as usize;
        }
        assert_eq!(at, out.len());
        assert_eq!(out.last(), Some(&(1 << 16 | op::FUNCTION_END)));
    }

    #[test]
    fn a_full_table_is_no_module() {
        let mut table = vec![Constant::default(); 1024];
        let mut m = Module::new(&mut [], Places::default(), &mut table);
        for n in 0..5000 {
            m.number(n);
        }
        assert!(m.places().is_none());
    }

    #[test]
    fn a_name_ends_in_a_zero() {
        assert_eq!(literal("main").1, 2);
        assert_eq!(literal("abc"), literal("abc"));
        assert_eq!(literal("abc").1, 1);
    }
}
