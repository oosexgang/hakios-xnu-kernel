//! What a stage is given and gives: builtins, a vertex's attributes, the locations between the stages, colours.

use super::*;
use crate::program::Instruction;
use crate::spirv::{capability, glsl, storage};

/// The numbers of `cpu.hpp`'s `System`.
mod system {
    pub const VERTEX_ID: u32 = 0;
    pub const INSTANCE_ID: u32 = 1;
    pub const BASE_VERTEX: u32 = 2;
    pub const FIRST_VERTEX: u32 = 3;
    pub const BASE_INSTANCE: u32 = 4;
    pub const DRAW_ID: u32 = 5;
    pub const FRAG_X: u32 = 6;
    pub const FRAG_W: u32 = 9;
    pub const FRONT_FACE: u32 = 10;
    pub const SAMPLE_ID: u32 = 11;
    pub const SAMPLE_MASK: u32 = 12;
    pub const POINT_X: u32 = 13;
    pub const POINT_Y: u32 = 14;
    pub const PRIMITIVE_ID: u32 = 15;
    pub const HELPER: u32 = 16;
    pub const LOCAL_X: u32 = 20;
    pub const LOCAL_Z: u32 = 22;
    pub const LOCAL_INDEX: u32 = 23;
    pub const GROUP_X: u32 = 24;
    pub const GROUP_Z: u32 = 26;
    pub const GROUPS_X: u32 = 27;
    pub const GROUPS_Z: u32 = 29;
    pub const SIZE_X: u32 = 30;
    pub const SIZE_Z: u32 = 32;
    pub const SUBGROUP_ID: u32 = 33;
    pub const SUBGROUPS: u32 = 34;
    pub const LANE: u32 = 35;
    pub const LAYER: u32 = 36;
    pub const LANES: u32 = 37;
}

/// What a variable of a stage's is.
enum What {
    BuiltIn(u32),
    Location(u32),
}
/// The places of [`Writer::outputs`]: a vertex stage's, and a fragment stage's.
const POSITION: usize = 0;
const POINT_SIZE: usize = 1;
const LAYER: usize = 2;
const VIEWPORT: usize = 3;
const CLIP: usize = 4;
pub(super) const FRAG_DEPTH: usize = 0;
pub(super) const STENCIL: usize = 1;
const SAMPLE_MASK: usize = 2;

impl Writer<'_, '_> {
    /// Whether the instruction is one of these, and then it is written.
    pub(super) fn of_stage(&mut self, i: &Instruction) -> Result<bool> {
        let a = i.args;
        match i.op {
            Op::System => self.system(a[0], a[1], i.at)?,
            Op::Attribute => {
                let (n, k) = (a[1] / 4, a[1] % 4);
                let element = Element::numbered(self.o.attributes[n as usize / 16] >> (2 * (n % 16)));
                if self.attributes[n as usize] == 0 {
                    self.attributes[n as usize] = self.input(What::Location(n), element, 4);
                    self.facts.used.attributes |= 1 << n;
                }
                let id = self.read(storage::INPUT, self.attributes[n as usize], element, k);
                self.define_as(a[0], id, element);
            }
            Op::Varying => {
                let (variable, element) = self.varying(a[1] / 4);
                let id = self.read(storage::INPUT, variable, element, a[1] % 4);
                self.define_as(a[0], id, element);
            }
            Op::VaryingAt => {
                let (variable, element) = self.varying(a[1] / 4);
                if let Element::Float = element {
                    self.m.capability(capability::INTERPOLATION_FUNCTION);
                    let float = self.m.float();
                    let four = self.m.vector(float, 4);
                    let (at, _) = self.vector(&a[3..5], Element::Float);
                    let all = self.m.glsl(glsl::INTERPOLATE_AT_OFFSET, four, &[variable, at]);
                    self.component(a[0], all, element, a[1] % 4);
                } else {
                    let id = self.read(storage::INPUT, variable, element, a[1] % 4);
                    self.define_as(a[0], id, element);
                }
            }
            Op::Output if self.stage == Stage::Vertex => self.vertex_output(a[0], a[1], i.at)?,
            Op::Output => self.fragment_output(a[0], a[1], i.at)?,
            Op::Target => self.target(a),
            Op::Ddx | Op::Ddy => {
                let v = self.real(a[1]);
                self.floating(a[0], if i.op == Op::Ddx { op::DPDX } else { op::DPDY }, &[v]);
            }
            _ => return Ok(false),
        }
        Ok(true)
    }

    // --- variables ---

    fn input(&mut self, what: What, element: Element, n: u32) -> u32 {
        let kind = self.element(element);
        let of = self.m.vector(kind, n);
        let id = self.m.variable(storage::INPUT, of, None);
        self.name(id, what);
        id
    }
    fn name(&mut self, id: u32, what: What) {
        match what {
            What::BuiltIn(b) => self.m.decorate(id, decoration::BUILT_IN, &[b]),
            What::Location(l) => self.m.decorate(id, decoration::LOCATION, &[l]),
        }
    }
    /// An output of zeros to begin with: what a stage leaves unwritten is not what another draw left there.
    fn output(&mut self, what: What, element: Element, n: u32) -> u32 {
        let kind = self.element(element);
        let of = self.m.vector(kind, n);
        let none = self.m.null(of);
        let id = self.m.variable(storage::OUTPUT, of, Some(none));
        self.name(id, what);
        id
    }
    fn part(&mut self, class: u32, variable: u32, element: Element, k: u32) -> u32 {
        let kind = self.element(element);
        let pointer = self.m.pointer(class, kind);
        let k = self.m.number(k);
        self.m.value(op::ACCESS_CHAIN, pointer, &[variable, k])
    }
    fn read(&mut self, class: u32, variable: u32, element: Element, k: u32) -> u32 {
        let kind = self.element(element);
        let part = self.part(class, variable, element, k);
        self.m.value(op::LOAD, kind, &[part])
    }

    /// The location a fragment stage reads. One taken from one vertex goes as it is: a number of whole ones is no float
    /// on the way.
    fn varying(&mut self, n: u32) -> (u32, Element) {
        let flat = self.facts.used.flat >> n & 1 != 0;
        let element = if flat { Element::Uint } else { Element::Float };
        if self.varyings[n as usize] == 0 {
            let id = self.input(What::Location(n), element, 4);
            self.varyings[n as usize] = id;
            self.facts.used.varyings |= 1 << n;
            if flat {
                self.m.decorate(id, decoration::FLAT, &[]);
            } else {
                if self.facts.linear >> n & 1 != 0 {
                    self.m.decorate(id, decoration::NO_PERSPECTIVE, &[]);
                }
                if self.p.flags & program::PER_SAMPLE != 0 {
                    self.per_sample();
                    self.m.decorate(id, decoration::SAMPLE, &[]);
                }
            }
        }
        (self.varyings[n as usize], element)
    }
    fn per_sample(&mut self) {
        self.m.capability(capability::SAMPLE_RATE_SHADING);
        self.facts.used.needs |= needs::PER_SAMPLE;
    }

    /// A builtin's variable, and whether it is new.
    fn builtin(&mut self, which: Given, number: u32, element: Element, n: u32) -> u32 {
        if self.given[which as usize] == 0 {
            let id = self.input(What::BuiltIn(number), element, n);
            // (a whole number of a pixel's is never between two)
            if self.stage == Stage::Fragment && !matches!(element, Element::Float) {
                self.m.decorate(id, decoration::FLAT, &[]);
            }
            self.given[which as usize] = id;
        }
        self.given[which as usize]
    }
    fn builtin_word(&mut self, which: Given, number: u32) -> u32 {
        let (variable, uint) = (self.builtin(which, number, Element::Uint, 1), self.m.uint());
        self.m.value(op::LOAD, uint, &[variable])
    }
    /// How many lanes a SIMD-group has.
    pub(super) fn lanes(&mut self) -> u32 {
        self.builtin_word(Given::Lanes, 36)
    }
    fn builtin_truth(&mut self, which: Given, number: u32) -> u32 {
        let bool = self.m.bool();
        if self.given[which as usize] == 0 {
            let id = self.m.variable(storage::INPUT, bool, None);
            self.name(id, What::BuiltIn(number));
            self.given[which as usize] = id;
        }
        self.m.value(op::LOAD, bool, &[self.given[which as usize]])
    }
    fn builtin_part(&mut self, which: Given, number: u32, element: Element, n: u32, k: u32) -> u32 {
        let variable = self.builtin(which, number, element, n);
        self.read(storage::INPUT, variable, element, k)
    }
    fn draw_parameters(&mut self) {
        self.m.capability(capability::DRAW_PARAMETERS);
        self.facts.used.needs |= needs::DRAW_PARAMETERS;
    }

    fn system(&mut self, d: u32, which: u32, at: u32) -> Result<()> {
        use system as s;
        let stage = match which {
            s::VERTEX_ID..=s::DRAW_ID => Some(Stage::Vertex),
            s::FRAG_X..=s::HELPER | s::LAYER => Some(Stage::Fragment),
            s::LOCAL_X..=s::SUBGROUPS => Some(Stage::Kernel),
            _ => None,
        };
        if stage.is_some_and(|stage| stage != self.stage) {
            return Err(Refusal::NotOfStage(at));
        }
        let word = match which {
            s::VERTEX_ID => self.builtin_word(Given::VertexIndex, 42),
            // (Vulkan's counts from the draw's first instance, and this one from 0)
            s::INSTANCE_ID => {
                self.draw_parameters();
                let of = [self.builtin_word(Given::InstanceIndex, 43), self.builtin_word(Given::BaseInstance, 4425)];
                let uint = self.m.uint();
                self.m.value(op::I_SUB, uint, &of)
            }
            s::BASE_VERTEX | s::FIRST_VERTEX => {
                self.draw_parameters();
                self.builtin_word(Given::BaseVertex, 4424)
            }
            s::BASE_INSTANCE => {
                self.draw_parameters();
                self.builtin_word(Given::BaseInstance, 4425)
            }
            s::DRAW_ID => {
                self.draw_parameters();
                self.builtin_word(Given::DrawIndex, 4426)
            }
            s::FRAG_X..=s::FRAG_W => {
                let id = self.builtin_part(Given::FragCoord, 15, Element::Float, 4, which - s::FRAG_X);
                self.define(d, Form::Float(id));
                return Ok(());
            }
            s::POINT_X | s::POINT_Y => {
                let id = self.builtin_part(Given::PointCoord, 16, Element::Float, 2, which - s::POINT_X);
                self.define(d, Form::Float(id));
                return Ok(());
            }
            s::FRONT_FACE => {
                let id = self.builtin_truth(Given::FrontFacing, 17);
                self.define(d, Form::Truth(id));
                return Ok(());
            }
            s::HELPER => {
                let mut id = self.builtin_truth(Given::Helper, 23);
                if self.killed != 0 {
                    let bool = self.m.bool();
                    let gone = self.m.value(op::LOAD, bool, &[self.killed]);
                    id = self.m.value(op::LOGICAL_OR, bool, &[id, gone]);
                }
                self.define(d, Form::Truth(id));
                return Ok(());
            }
            s::SAMPLE_ID => {
                self.per_sample();
                self.builtin_word(Given::SampleId, 18)
            }
            s::SAMPLE_MASK => {
                if self.given[Given::SampleMask as usize] == 0 {
                    let (uint, one) = (self.m.uint(), self.m.number(1));
                    let array = self.m.kind(op::TYPE_ARRAY, &[uint, one]);
                    let id = self.m.variable(storage::INPUT, array, None);
                    self.name(id, What::BuiltIn(20));
                    self.m.decorate(id, decoration::FLAT, &[]);
                    self.given[Given::SampleMask as usize] = id;
                }
                self.read(storage::INPUT, self.given[Given::SampleMask as usize], Element::Uint, 0)
            }
            s::PRIMITIVE_ID | s::LAYER => {
                self.m.capability(capability::GEOMETRY);
                self.facts.used.needs |= needs::GEOMETRY;
                if which == s::LAYER {
                    self.builtin_word(Given::Layer, 9)
                } else {
                    self.builtin_word(Given::PrimitiveId, 7)
                }
            }
            s::LOCAL_X..=s::LOCAL_Z => self.builtin_part(Given::LocalId, 27, Element::Uint, 3, which - s::LOCAL_X),
            s::LOCAL_INDEX => self.builtin_word(Given::LocalIndex, 29),
            s::GROUP_X..=s::GROUP_Z => self.builtin_part(Given::GroupId, 26, Element::Uint, 3, which - s::GROUP_X),
            s::GROUPS_X..=s::GROUPS_Z => self.builtin_part(Given::Groups, 24, Element::Uint, 3, which - s::GROUPS_X),
            s::SIZE_X..=s::SIZE_Z => self.sizes[(which - s::SIZE_X) as usize],
            s::SUBGROUP_ID => {
                self.group(capability::GROUP);
                self.builtin_word(Given::SubgroupId, 40)
            }
            s::SUBGROUPS => {
                self.group(capability::GROUP);
                self.builtin_word(Given::Subgroups, 38)
            }
            s::LANES => {
                self.group(capability::GROUP);
                self.lanes()
            }
            s::LANE => {
                self.group(capability::GROUP);
                self.builtin_word(Given::Lane, 41)
            }
            // (barycentric coordinates want an extension few phones have)
            _ => return Err(Refusal::Device(at)),
        };
        self.define(d, Form::Word(word));
        Ok(())
    }

    // --- what comes out ---

    fn write(&mut self, variable: u32, element: Element, k: u32, slot: u32) {
        let v = self.as_element(slot, element);
        let to = self.part(storage::OUTPUT, variable, element, k);
        self.m.run(op::STORE, &[to, v]);
    }
    fn write_all(&mut self, variable: u32, element: Element, slot: u32) {
        let v = self.as_element(slot, element);
        self.m.run(op::STORE, &[variable, v]);
    }
    /// A size for points no instruction gives one: what one gives later goes over it.
    pub(super) fn one_pixel(&mut self) {
        self.outputs[POINT_SIZE] = self.output(What::BuiltIn(1), Element::Float, 1);
        let one = self.m.real(1.0);
        self.m.run(op::STORE, &[self.outputs[POINT_SIZE], one]);
    }
    fn vertex_output(&mut self, which: u32, slot: u32, at: u32) -> Result<()> {
        match which {
            0..=3 => {
                if self.outputs[POSITION] == 0 {
                    let id = self.output(What::BuiltIn(0), Element::Float, 4);
                    // (two passes over one shape have to give one depth, however each shader came out)
                    self.m.decorate(id, decoration::INVARIANT, &[]);
                    self.outputs[POSITION] = id;
                }
                self.write(self.outputs[POSITION], Element::Float, which, slot);
            }
            out::POINT_SIZE => {
                if self.outputs[POINT_SIZE] == 0 {
                    self.outputs[POINT_SIZE] = self.output(What::BuiltIn(1), Element::Float, 1);
                }
                self.write_all(self.outputs[POINT_SIZE], Element::Float, slot);
            }
            out::LAYER | out::VIEWPORT => {
                if self.o.has & LAYER_FROM_VERTEX == 0 {
                    return Err(Refusal::Device(at));
                }
                self.m.extension("SPV_EXT_shader_viewport_index_layer", capability::LAYER_FROM_VERTEX);
                let (place, builtin) = if which == out::LAYER { (LAYER, 9) } else { (VIEWPORT, 10) };
                if self.outputs[place] == 0 {
                    self.outputs[place] = self.output(What::BuiltIn(builtin), Element::Int, 1);
                }
                self.write_all(self.outputs[place], Element::Int, slot);
            }
            _ if which >= out::VARYINGS => {
                let (n, k) = ((which - out::VARYINGS) / 4, (which - out::VARYINGS) % 4);
                let flat = self.o.flat >> n & 1 != 0;
                let element = if flat { Element::Uint } else { Element::Float };
                if self.varyings[n as usize] == 0 {
                    let id = self.output(What::Location(n), element, 4);
                    if flat {
                        self.m.decorate(id, decoration::FLAT, &[]);
                    }
                    self.varyings[n as usize] = id;
                    self.facts.used.varyings |= 1 << n;
                }
                self.write(self.varyings[n as usize], element, k, slot);
            }
            _ if (out::CLIP..out::CLIP + 8).contains(&which) => {
                if self.outputs[CLIP] == 0 {
                    self.m.capability(capability::CLIP_DISTANCE);
                    self.facts.used.needs |= needs::CLIP_DISTANCE;
                    let (float, n) = (self.m.float(), self.m.number(self.facts.clips));
                    let array = self.m.kind(op::TYPE_ARRAY, &[float, n]);
                    let none = self.m.null(array);
                    let id = self.m.variable(storage::OUTPUT, array, Some(none));
                    self.name(id, What::BuiltIn(3));
                    self.outputs[CLIP] = id;
                }
                self.write(self.outputs[CLIP], Element::Float, which - out::CLIP, slot);
            }
            _ => return Err(Refusal::NotOfStage(at)),
        }
        Ok(())
    }
    fn fragment_output(&mut self, which: u32, slot: u32, at: u32) -> Result<()> {
        match which {
            0..=35 => {
                // (the second source of blending is colour 0's other index)
                let (n, k) = (which / 4, which % 4);
                let dual = n == COLORS;
                let of = if dual { 0 } else { n };
                let element = Element::numbered(self.o.colors >> (2 * of));
                if self.colors[n as usize] == 0 {
                    let id = self.output(What::Location(of), element, 4);
                    if dual {
                        self.m.decorate(id, decoration::INDEX, &[1]);
                        self.facts.used.needs |= needs::DUAL_SOURCE;
                    } else {
                        self.facts.used.colors |= 1 << n;
                    }
                    self.colors[n as usize] = id;
                }
                if self.o.alpha >> of & 1 != 0 {
                    // (its blending may still ask for the alpha as such)
                    if k != 3 {
                        return Ok(());
                    }
                    self.write(self.colors[n as usize], element, 0, slot);
                }
                self.write(self.colors[n as usize], element, k, slot);
            }
            out::DEPTH => {
                if self.outputs[FRAG_DEPTH] == 0 {
                    self.outputs[FRAG_DEPTH] = self.output(What::BuiltIn(22), Element::Float, 1);
                }
                self.write_all(self.outputs[FRAG_DEPTH], Element::Float, slot);
            }
            out::STENCIL => {
                if self.o.has & STENCIL_EXPORT == 0 {
                    return Err(Refusal::Device(at));
                }
                self.m.extension("SPV_EXT_shader_stencil_export", capability::STENCIL_EXPORT);
                if self.outputs[STENCIL] == 0 {
                    self.outputs[STENCIL] = self.output(What::BuiltIn(5014), Element::Int, 1);
                }
                self.write_all(self.outputs[STENCIL], Element::Int, slot);
            }
            out::SAMPLE_MASK => {
                if self.outputs[SAMPLE_MASK] == 0 {
                    let (uint, one) = (self.m.uint(), self.m.number(1));
                    let array = self.m.kind(op::TYPE_ARRAY, &[uint, one]);
                    let id = self.m.variable(storage::OUTPUT, array, None);
                    self.name(id, What::BuiltIn(20));
                    self.outputs[SAMPLE_MASK] = id;
                }
                self.write(self.outputs[SAMPLE_MASK], Element::Uint, 0, slot);
            }
            _ => return Err(Refusal::NotOfStage(at)),
        }
        Ok(())
    }

    /// What a colour attachment holds where this pixel goes: the attachment as the pass's input too.
    fn target(&mut self, a: &[u32]) {
        const SUBPASS: u32 = 6;
        const INPUTS: u32 = 96;
        const SAMPLE: u32 = 0x40;
        let n = a[1];
        let element = Element::numbered(self.o.colors >> (2 * n));
        let kind = self.element(element);
        let many = self.o.samples > 1;
        let image = self.m.kind(op::TYPE_IMAGE, &[kind, SUBPASS, 0, 0, u32::from(many), 2, 0]);
        if self.inputs[n as usize] == 0 {
            self.m.capability(capability::INPUT_ATTACHMENT);
            let id = self.m.variable(storage::UNIFORM_CONSTANT, image, None);
            self.bind(id, 1, INPUTS + n);
            self.m.decorate(id, decoration::INPUT_ATTACHMENT_INDEX, &[n]);
            self.inputs[n as usize] = id;
            self.facts.used.inputs |= 1 << n;
        }
        let of = self.m.value(op::LOAD, image, &[self.inputs[n as usize]]);
        let int = self.m.int();
        let (two, four) = (self.m.vector(int, 2), self.m.vector(kind, 4));
        let here = self.m.null(two);
        let all = if many {
            self.per_sample();
            let sample = self.builtin_word(Given::SampleId, 18);
            self.m.value(op::IMAGE_READ, four, &[of, here, SAMPLE, sample])
        } else {
            self.m.value(op::IMAGE_READ, four, &[of, here])
        };
        match (self.o.alpha >> n & 1, a[2]) {
            (0, k) => self.component(a[0], all, element, k),
            (_, 3) => self.component(a[0], all, element, 0),
            _ => self.define(a[0], Form::Known(0)),
        }
    }
}
