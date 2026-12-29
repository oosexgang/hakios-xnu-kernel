//! Textures: sampled, fetched, gathered from, asked about; and written as storage images.

use super::*;
use crate::program::Instruction;
use crate::spirv::{capability, storage};

const IMAGES: u32 = 32;
const SAMPLERS: u32 = 64;

/// `cpu.hpp`'s `TexFlags` and `TexOp`.
const ARRAY: u32 = 1 << 7;
const SHADOW: u32 = 1 << 8;
const WHOLE: u32 = 1 << 11;
const SAMPLE: u32 = 0;
const BIAS: u32 = 1;
const LEVEL: u32 = 2;
const GRADIENT: u32 = 3;
const FETCH: u32 = 4;
const FETCH_SAMPLE: u32 = 5;

/// The image operands of an instruction, by their bits.
mod operand {
    pub const BIAS: u32 = 0x1;
    pub const LOD: u32 = 0x2;
    pub const GRAD: u32 = 0x4;
    pub const CONST_OFFSET: u32 = 0x8;
    pub const SAMPLE: u32 = 0x40;
}

/// `KernelTextureDim`.
#[derive(Clone, Copy, PartialEq)]
enum Dim {
    One,
    Two,
    Three,
    Cube,
    Many,
}
impl Dim {
    fn numbered(n: u32) -> Dim {
        match n {
            1 => Dim::One,
            3 => Dim::Three,
            4 => Dim::Cube,
            5 => Dim::Many,
            _ => Dim::Two,
        }
    }
    /// SPIR-V's.
    fn number(self) -> u32 {
        match self {
            Dim::One => 0,
            Dim::Two | Dim::Many => 1,
            Dim::Three => 2,
            Dim::Cube => 3,
        }
    }
    /// The coordinates a point of it has, and the numbers its size is made of.
    fn coordinates(self) -> usize {
        match self {
            Dim::One => 1,
            Dim::Two | Dim::Many => 2,
            Dim::Three | Dim::Cube => 3,
        }
    }
    fn sizes(self) -> usize {
        if self == Dim::Cube { 2 } else { self.coordinates() }
    }
}

/// A texture's type.
#[derive(Clone, Copy)]
struct Kind {
    dim: Dim,
    array: bool,
    element: Element,
}

/// The operands gathered for an image instruction, in the order of their bits.
#[derive(Default)]
struct Operands {
    mask: u32,
    ids: [u32; 4],
    count: usize,
}
impl Operands {
    fn add(&mut self, bit: u32, ids: &[u32]) {
        self.mask |= bit;
        self.ids[self.count..self.count + ids.len()].copy_from_slice(ids);
        self.count += ids.len();
    }
    /// As they are written: the mask before them, or nothing at all.
    fn words(&self) -> ([u32; 5], usize) {
        let mut w = [self.mask, 0, 0, 0, 0];
        w[1..].copy_from_slice(&self.ids);
        (w, if self.mask == 0 { 0 } else { 1 + self.count })
    }
}

impl Writer<'_, '_> {
    pub(super) fn texture(&mut self, i: &Instruction) -> Result<()> {
        let a = i.args;
        match i.op {
            Op::Tex => return self.sampled(a, i.at),
            Op::TexSize => {
                let k = self.declared(a[3]);
                let image = self.image(a[3], k, true);
                let mut of = [image, 0];
                let which = if k.dim == Dim::Many {
                    op::IMAGE_QUERY_SIZE
                } else {
                    of[1] = if a[4] == NONE { self.m.number(0) } else { self.word(a[4]) };
                    op::IMAGE_QUERY_SIZE_LOD
                };
                let n = if k.dim == Dim::Many { 1 } else { 2 };
                self.size(&a[..3], which, k, &of[..n]);
            }
            Op::ImageSize => {
                let k = self.declared(a[3]);
                let image = self.image(a[3], k, false);
                self.size(&a[..3], op::IMAGE_QUERY_SIZE, k, &[image]);
            }
            Op::TexLevels | Op::TexSamples => {
                self.m.capability(capability::IMAGE_QUERY);
                let k = self.declared(a[1]);
                let (many, levels) = (k.dim == Dim::Many, i.op == Op::TexLevels);
                // (only one kind has levels, and only the other samples)
                if many == levels {
                    self.define(a[0], Form::Known(1));
                    return Ok(());
                }
                let image = self.image(a[1], k, true);
                let which = if levels { op::IMAGE_QUERY_LEVELS } else { op::IMAGE_QUERY_SAMPLES };
                self.whole(a[0], which, &[image]);
            }
            Op::TexLod => {
                self.m.capability(capability::IMAGE_QUERY);
                let k = Kind { dim: Dim::numbered(a[4] >> 4 & 7), ..self.declared(a[2]) };
                let both = self.with_sampler(a[2], a[3], k);
                let mut at = [0; 4];
                let n = k.dim.coordinates();
                self.coordinates(&mut at[..n], &a[5..8], k, a[2], a[3]);
                let at = self.gathered(&at[..n], Element::Float);
                let float = self.m.float();
                let two = self.m.vector(float, 2);
                let lod = self.m.value(op::IMAGE_QUERY_LOD, two, &[both, at]);
                for (c, &slot) in a[..2].iter().enumerate().filter(|&(_, &slot)| slot != NONE) {
                    self.component(slot, lod, Element::Float, c as u32);
                }
            }
            Op::ImageLoad => {
                let k = self.declared(a[4]);
                let image = self.image(a[4], k, false);
                let at = self.texel(&a[5..8], k);
                let kind = self.element(k.element);
                let four = self.m.vector(kind, 4);
                let all = self.m.value(op::IMAGE_READ, four, &[image, at]);
                let to = if self.turned(a[4]) { [a[2], a[1], a[0], a[3]] } else { [a[0], a[1], a[2], a[3]] };
                self.four(&to, all, k.element);
            }
            Op::ImageStore => {
                let k = self.declared(a[0]);
                let image = self.image(a[0], k, false);
                self.facts.used.needs |= needs::STORES;
                let at = self.texel(&a[1..4], k);
                let mut ids = [0; 4];
                let from = if self.turned(a[0]) { [a[6], a[5], a[4], a[7]] } else { [a[4], a[5], a[6], a[7]] };
                for (id, &slot) in ids.iter_mut().zip(&from) {
                    let kind = self.element(k.element);
                    *id = if slot == NONE { self.m.constant(kind, 0) } else { self.as_element(slot, k.element) };
                }
                let value = self.gathered(&ids, k.element);
                let end = self.not_discarded();
                self.m.run(op::IMAGE_WRITE, &[image, at, value]);
                if let Some((end, _)) = end {
                    self.go(end);
                    self.label(end);
                }
            }
            _ => return Err(Refusal::NotOfStage(i.at)),
        }
        Ok(())
    }

    // --- what there is ---

    fn declared(&self, n: u32) -> Kind {
        let t = &self.o.textures[n as usize];
        Kind {
            dim: Dim::numbered(u32::from(t.dim)),
            array: t.array != 0,
            element: Element::numbered(u32::from(t.element)),
        }
    }
    /// Texture `n`, loaded: to be sampled, or as a storage image.
    fn image(&mut self, n: u32, k: Kind, sampled: bool) -> u32 {
        let (variable, kind) = self.image_variable(n, k, sampled);
        self.m.value(op::LOAD, kind, &[variable])
    }
    fn image_type(&mut self, n: u32, k: Kind, sampled: bool) -> u32 {
        let format = if sampled { 0 } else { u32::from(self.o.textures[n as usize].format & !TURNED) };
        let element = self.element(k.element);
        let of = [k.dim.number(), 0, u32::from(k.array), u32::from(k.dim == Dim::Many), if sampled { 1 } else { 2 }, format];
        self.m.kind(op::TYPE_IMAGE, &[element, of[0], of[1], of[2], of[3], of[4], of[5]])
    }
    fn image_variable(&mut self, n: u32, k: Kind, sampled: bool) -> (u32, u32) {
        let kind = self.image_type(n, k, sampled);
        let key = n | u32::from(sampled) << 8;
        let mut free = self.textures.len();
        for (place, &(of, as_, variable)) in self.textures.iter().enumerate() {
            if variable == 0 {
                free = place;
                break;
            }
            if of == key && as_ == kind {
                return (variable, kind);
            }
        }
        let variable = self.m.variable(storage::UNIFORM_CONSTANT, kind, None);
        if let Some(place) = self.textures.get_mut(free) {
            *place = (key, kind, variable);
        }
        self.bind(variable, 1, if sampled { n } else { IMAGES + n });
        match (k.dim, sampled) {
            (Dim::One, true) => self.m.capability(capability::SAMPLED_1D),
            (Dim::One, false) => self.m.capability(capability::IMAGE_1D),
            (Dim::Cube, _) if k.array => {
                self.m.capability(if sampled { capability::SAMPLED_CUBE_ARRAY } else { capability::IMAGE_CUBE_ARRAY });
                self.facts.used.needs |= needs::CUBE_ARRAY;
            }
            _ => {}
        }
        if sampled {
            self.facts.used.sampled |= 1 << n;
            return (variable, kind);
        }
        self.facts.used.images |= 1 << n;
        let format = self.o.textures[n as usize].format & !TURNED;
        let any = format == 0;
        // (what every Vulkan device stores into; the others are a capability of their own)
        if !matches!(format, 0..=5 | 21..=24 | 30..=33) {
            self.m.capability(capability::MORE_IMAGE_FORMATS);
            self.facts.used.needs |= needs::MORE_FORMATS;
        }
        let (stored, read) = (self.facts.used.stored >> n & 1 != 0, self.reads_image(n));
        if !stored {
            self.m.decorate(variable, decoration::NON_WRITABLE, &[]);
        } else if any {
            self.m.capability(capability::WRITE_WITHOUT_FORMAT);
            self.facts.used.needs |= needs::ANY_FORMAT_WRITTEN;
        }
        if !read {
            self.m.decorate(variable, decoration::NON_READABLE, &[]);
        } else if any {
            self.m.capability(capability::READ_WITHOUT_FORMAT);
            self.facts.used.needs |= needs::ANY_FORMAT_READ;
        }
        (variable, kind)
    }
    fn turned(&self, n: u32) -> bool {
        self.o.textures[n as usize].format & TURNED != 0
    }
    fn reads_image(&self, n: u32) -> bool {
        self.p.instructions().any(|i| i.op == Op::ImageLoad && i.args[4] == n)
    }
    /// Texture `n` with sampler `s`: used in the block it is made in, as SPIR-V has it.
    fn with_sampler(&mut self, n: u32, s: u32, k: Kind) -> u32 {
        let kind = self.m.kind(op::TYPE_SAMPLER, &[]);
        if self.samplers[s as usize] == 0 {
            self.samplers[s as usize] = self.m.variable(storage::UNIFORM_CONSTANT, kind, None);
            self.bind(self.samplers[s as usize], 1, SAMPLERS + s);
            self.facts.used.samplers |= 1 << s;
        }
        let image = self.image(n, k, true);
        let sampler = self.m.value(op::LOAD, kind, &[self.samplers[s as usize]]);
        let of = self.image_type(n, k, true);
        let both = self.m.kind(op::TYPE_SAMPLED_IMAGE, &[of]);
        self.m.value(op::SAMPLED_IMAGE, both, &[image, sampler])
    }

    // --- where in it ---

    /// The coordinates of a sample. A sampler of texels is one of a texture's whole width here: Vulkan's own takes neither
    /// a mip level nor a comparison, nor the slope of anything.
    fn coordinates(&mut self, at: &mut [u32], slots: &[u32], k: Kind, texture: u32, sampler: u32) {
        let float = self.m.float();
        for (id, &slot) in at.iter_mut().zip(slots) {
            *id = if slot == NONE { self.m.real(0.0) } else { self.real(slot) };
        }
        if self.o.texels >> sampler & 1 == 0 || k.dim == Dim::Cube {
            return;
        }
        self.m.capability(capability::IMAGE_QUERY);
        let int = self.m.int();
        let n = k.dim.sizes() + usize::from(k.array);
        let ints = self.m.vector(int, n as u32);
        let (image, none) = (self.image(texture, k, true), self.m.number(0));
        let size = self.m.value(op::IMAGE_QUERY_SIZE_LOD, ints, &[image, none]);
        for (c, id) in at.iter_mut().enumerate().take(k.dim.coordinates()) {
            let n = if n == 1 { size } else { self.m.value(op::COMPOSITE_EXTRACT, int, &[size, c as u32]) };
            let n = self.m.value(op::CONVERT_S_TO_F, float, &[n]);
            *id = self.m.value(op::F_DIV, float, &[*id, n]);
        }
    }
    /// A texel of a storage image: a layer is a coordinate, and a cube's side.
    fn texel(&mut self, slots: &[u32], k: Kind) -> u32 {
        let n = (k.dim.coordinates() + usize::from(k.array && k.dim != Dim::Cube)).min(3);
        self.whole_numbers(&slots[..n])
    }
    /// Slots as a vector of signed numbers, nothing where there is no slot.
    fn whole_numbers(&mut self, slots: &[u32]) -> u32 {
        let mut ids = [0; 4];
        for (id, &slot) in ids.iter_mut().zip(slots) {
            *id = if slot == NONE { self.m.number(0) } else { self.word(slot) };
        }
        self.signed(&ids[..slots.len()])
    }
    fn signed(&mut self, ids: &[u32]) -> u32 {
        let all = self.gathered(ids, Element::Uint);
        let int = self.m.int();
        let of = self.m.vector(int, ids.len() as u32);
        self.m.value(op::BITCAST, of, &[all])
    }
    /// A constant offset, where there is one that is not nothing.
    fn offset(&mut self, slots: &[u32], at: u32) -> Result<Option<u32>> {
        let mut by = [0; 3];
        for (n, &slot) in by.iter_mut().zip(slots) {
            if slot != NONE {
                *n = self.known(slot).ok_or(Refusal::Offset(at))?;
            }
        }
        if by == [0; 3] {
            return Ok(None);
        }
        let int = self.m.int();
        let ids = by.map(|n| self.m.constant(int, n));
        if let [one] = ids[..slots.len()] {
            return Ok(Some(one));
        }
        let of = self.m.vector(int, slots.len() as u32);
        Ok(Some(self.m.composite(op::CONSTANT_COMPOSITE, of, &ids[..slots.len()])))
    }

    // --- the instructions ---

    /// Four results, of which some are wanted.
    fn four(&mut self, d: &[u32], all: u32, element: Element) {
        for (c, &slot) in d.iter().enumerate() {
            if slot != NONE {
                self.component(slot, all, element, c as u32);
            }
        }
    }
    fn size(&mut self, d: &[u32], which: u32, k: Kind, of: &[u32]) {
        self.m.capability(capability::IMAGE_QUERY);
        let int = self.m.int();
        let n = k.dim.sizes() + usize::from(k.array);
        let ints = self.m.vector(int, n as u32);
        let size = self.m.value(which, ints, of);
        for (c, &slot) in d.iter().enumerate() {
            if slot == NONE {
                continue;
            }
            if c >= n {
                self.define(slot, Form::Known(1));
            } else if n == 1 {
                self.define_as(slot, size, Element::Int);
            } else {
                self.component(slot, size, Element::Int, c as u32);
            }
        }
    }

    fn sampled(&mut self, a: &[u32], at: u32) -> Result<()> {
        let (n, s, flags) = (a[4], a[5], a[6]);
        let (xyz, layer, lod, reference) = (&a[7..10], a[10], a[11], a[12]);
        let (dx, dy, offset, sample) = (&a[13..16], &a[16..19], &a[19..22], a[22]);
        let dim = Dim::numbered(flags >> 4 & 7);
        // (what the flags say a whole number is, the declaration says of which sign)
        let element = match (flags & WHOLE != 0, self.declared(n).element) {
            (false, _) => Element::Float,
            (true, Element::Int) => Element::Int,
            (true, _) => Element::Uint,
        };
        let k = Kind { dim, array: flags & ARRAY != 0, element };
        let kind = self.element(element);
        let four = self.m.vector(kind, 4);
        let how = flags & 0xf;
        let sizes = dim.sizes();
        let mut operands = Operands::default();

        if how == FETCH || how == FETCH_SAMPLE {
            let mut ids = [0; 4];
            for c in 0..sizes {
                ids[c] = if xyz[c] == NONE { self.m.number(0) } else { self.word(xyz[c]) };
                if offset[c] != NONE {
                    let (uint, by) = (self.m.uint(), self.word(offset[c]));
                    ids[c] = self.m.value(op::I_ADD, uint, &[ids[c], by]);
                }
            }
            let mut count = sizes;
            if k.array {
                ids[count] = if layer == NONE { self.m.number(0) } else { self.word(layer) };
                count += 1;
            }
            let place = self.signed(&ids[..count]);
            if dim == Dim::Many {
                let which = if sample == NONE { self.m.number(0) } else { self.word(sample) };
                operands.add(operand::SAMPLE, &[which]);
            } else {
                let level = if lod == NONE { self.m.number(0) } else { self.word(lod) };
                operands.add(operand::LOD, &[level]);
            }
            let image = self.image(n, k, true);
            let (more, m) = operands.words();
            let all = self.m.value_more(op::IMAGE_FETCH, four, &[image, place], &more[..m]);
            self.four(&a[..4], all, element);
            return Ok(());
        }

        let mut ids = [0; 4];
        let count = dim.coordinates();
        self.coordinates(&mut ids[..count], xyz, k, n, s);
        let mut total = count;
        if k.array {
            ids[total] = if layer == NONE { self.m.real(0.0) } else { self.real(layer) };
            total += 1;
        }
        let place = self.gathered(&ids[..total], Element::Float);
        let shadow = flags & SHADOW != 0 && reference != NONE;
        let mut explicit = false;
        match how {
            SAMPLE => {}
            BIAS => {
                if lod != NONE {
                    let by = self.real(lod);
                    operands.add(operand::BIAS, &[by]);
                }
            }
            LEVEL => {
                let level = if lod == NONE { self.m.real(0.0) } else { self.real(lod) };
                operands.add(operand::LOD, &[level]);
                explicit = true;
            }
            GRADIENT => {
                let mut slopes = [0; 2];
                for (slope, slots) in slopes.iter_mut().zip([dx, dy]) {
                    let mut by = [0; 4];
                    self.coordinates(&mut by[..count], slots, k, n, s);
                    *slope = self.gathered(&by[..count], Element::Float);
                }
                operands.add(operand::GRAD, &slopes);
                explicit = true;
            }
            _ => {}
        }
        if let (Some(by), true) = (self.offset(&offset[..sizes], at)?, dim != Dim::Cube) {
            operands.add(operand::CONST_OFFSET, &[by]);
        }
        let gather = how > FETCH_SAMPLE;
        let against = if shadow { self.real(reference) } else { 0 };
        let both = self.with_sampler(n, s, k);
        let (more, m) = operands.words();
        let more = &more[..m];
        if gather {
            let (which, by) = if shadow {
                (op::IMAGE_DREF_GATHER, against)
            } else {
                (op::IMAGE_GATHER, self.m.number(flags >> 9 & 3))
            };
            let all = self.m.value_more(which, four, &[both, place, by], more);
            self.four(&a[..4], all, element);
        } else if shadow {
            let which = if explicit { op::IMAGE_SAMPLE_DREF_EXPLICIT_LOD } else { op::IMAGE_SAMPLE_DREF_IMPLICIT_LOD };
            let float = self.m.float();
            let one = self.m.value_more(which, float, &[both, place, against], more);
            for &d in a[..4].iter().filter(|&&d| d != NONE) {
                self.define(d, Form::Float(one));
            }
        } else {
            let which = if explicit { op::IMAGE_SAMPLE_EXPLICIT_LOD } else { op::IMAGE_SAMPLE_IMPLICIT_LOD };
            let all = self.m.value_more(which, four, &[both, place], more);
            self.four(&a[..4], all, element);
        }
        Ok(())
    }
}
