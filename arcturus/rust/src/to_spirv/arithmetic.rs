//! The instructions one after another: arithmetic, the way through, and what is asked of the other lanes.

use super::*;
use crate::program::Instruction;
use crate::spirv::{capability, glsl};

const ONE: u32 = 0x3f80_0000;

/// What a constant becomes through an instruction with one slot and perhaps a number: so that the constants a shader is
/// written with (a texture's offsets, a buffer's places) stay ones here.
fn folded(op: Op, v: u32, n: u32) -> Option<u32> {
    Some(match op {
        Op::Mov => v,
        Op::Sext8 => v as u8 as i8 as u32,
        Op::Sext16 => v as u16 as i16 as u32,
        Op::IaddI => v.wrapping_add(n),
        Op::IandI => v & n,
        Op::IshlI => v << (n & 31),
        Op::UshrI => v >> (n & 31),
        Op::IshrI => ((v as i32) >> (n & 31)) as u32,
        _ => return None,
    })
}

impl Writer<'_, '_> {
    pub(super) fn instruction(&mut self, i: &Instruction) -> Result<()> {
        let a = i.args;
        if matches!(a.len(), 2 | 3) && i.op.signature()[..2] == *b"ds" {
            if let Some(v) = self.known(a[1]).and_then(|v| folded(i.op, v, a.get(2).copied().unwrap_or(0))) {
                self.define(a[0], Form::Known(v));
                return Ok(());
            }
        }
        match i.op {
            Op::Const => self.define(a[0], Form::Known(a[1])),
            Op::Mov | Op::Merge => self.copy(a[0], a[1]),
            Op::Select => self.select(a),
            Op::Fadd => self.floats(a, op::F_ADD),
            Op::Fsub => self.floats(a, op::F_SUB),
            Op::Fmul => self.floats(a, op::F_MUL),
            Op::Fdiv => self.floats(a, op::F_DIV),
            Op::Ffma => {
                let of = [self.real(a[1]), self.real(a[2]), self.real(a[3])];
                self.floating_glsl(a[0], glsl::FMA, &of);
            }
            Op::Fneg => {
                let v = self.real(a[1]);
                self.floating(a[0], op::F_NEGATE, &[v]);
            }
            Op::Fsat => {
                let of = [self.real(a[1]), self.m.real(0.0), self.m.real(1.0)];
                self.floating_glsl(a[0], glsl::N_CLAMP, &of);
            }
            Op::Fmin => self.floats_glsl(a, glsl::N_MIN),
            Op::Fmax => self.floats_glsl(a, glsl::N_MAX),
            Op::Frcp => {
                let of = [self.m.real(1.0), self.real(a[1])];
                self.floating(a[0], op::F_DIV, &of);
            }
            Op::Fabs => self.float_glsl(a, glsl::F_ABS),
            Op::Fsqrt => self.float_glsl(a, glsl::SQRT),
            Op::Frsq => self.float_glsl(a, glsl::INVERSE_SQRT),
            Op::Ffloor => self.float_glsl(a, glsl::FLOOR),
            Op::Fceil => self.float_glsl(a, glsl::CEIL),
            Op::Ftrunc => self.float_glsl(a, glsl::TRUNC),
            Op::Fround => self.float_glsl(a, glsl::ROUND_EVEN),
            Op::Ffract => self.float_glsl(a, glsl::FRACT),
            Op::Fsign => self.float_glsl(a, glsl::F_SIGN),
            Op::Fexp2 => self.float_glsl(a, glsl::EXP2),
            Op::Flog2 => self.float_glsl(a, glsl::LOG2),
            Op::Fsin => self.float_glsl(a, glsl::SIN),
            Op::Fcos => self.float_glsl(a, glsl::COS),
            Op::Flt => self.floats_compared(a, op::F_ORD_LESS_THAN),
            Op::Fge => self.floats_compared(a, op::F_ORD_GREATER_THAN_EQUAL),
            Op::Feq => self.floats_compared(a, op::F_ORD_EQUAL),
            Op::Fneu => self.floats_compared(a, op::F_UNORD_NOT_EQUAL),

            Op::Iadd => self.wholes(a, op::I_ADD),
            Op::Isub => self.wholes(a, op::I_SUB),
            Op::Imul => self.wholes(a, op::I_MUL),
            Op::Idiv => self.wholes(a, op::S_DIV),
            Op::Udiv => self.wholes(a, op::U_DIV),
            Op::Umod => self.wholes(a, op::U_MOD),
            Op::Irem | Op::Imod => self.remainder(a, i.op == Op::Imod),
            Op::Imin => self.wholes_glsl(a, glsl::S_MIN),
            Op::Imax => self.wholes_glsl(a, glsl::S_MAX),
            Op::Umin => self.wholes_glsl(a, glsl::U_MIN),
            Op::Umax => self.wholes_glsl(a, glsl::U_MAX),
            Op::Ilt => self.wholes_compared(a, op::S_LESS_THAN),
            Op::Ige => self.wholes_compared(a, op::S_GREATER_THAN_EQUAL),
            Op::Ult => self.wholes_compared(a, op::U_LESS_THAN),
            Op::Uge => self.wholes_compared(a, op::U_GREATER_THAN_EQUAL),
            Op::Ieq => self.wholes_compared(a, op::I_EQUAL),
            Op::Ine => self.wholes_compared(a, op::I_NOT_EQUAL),
            Op::Iand => self.logic(a, op::BITWISE_AND, Some(op::LOGICAL_AND)),
            Op::Ior => self.logic(a, op::BITWISE_OR, Some(op::LOGICAL_OR)),
            Op::Ixor => self.logic(a, op::BITWISE_XOR, None),
            Op::Inot => {
                if self.has_truth(a[1]) {
                    let (v, bool) = (self.truth(a[1]), self.m.bool());
                    let id = self.m.value(op::LOGICAL_NOT, bool, &[v]);
                    self.define(a[0], Form::Truth(id));
                } else {
                    self.whole_of(a, op::NOT);
                }
            }
            Op::Ineg => self.whole_of(a, op::S_NEGATE),
            Op::Iabs => self.whole_of_glsl(a, glsl::S_ABS),
            Op::Ishl => self.shift(a, op::SHIFT_LEFT_LOGICAL),
            Op::Ishr => self.shift(a, op::SHIFT_RIGHT_ARITHMETIC),
            Op::Ushr => self.shift(a, op::SHIFT_RIGHT_LOGICAL),
            Op::ImulHigh => self.high(a, op::S_MUL_EXTENDED),
            Op::UmulHigh => self.high(a, op::U_MUL_EXTENDED),
            Op::BitCount => self.whole_of(a, op::BIT_COUNT),
            Op::BitReverse => self.whole_of(a, op::BIT_REVERSE),
            Op::UfindMsb => self.whole_of_glsl(a, glsl::FIND_U_MSB),
            Op::IfindMsb => self.whole_of_glsl(a, glsl::FIND_S_MSB),
            Op::FindLsb => self.whole_of_glsl(a, glsl::FIND_LSB),
            Op::IaddI => self.with_number(a, op::I_ADD, a[2]),
            Op::IandI if self.has_truth(a[1]) => self.truth_as(a[0], a[1], a[2]),
            Op::IandI => self.with_number(a, op::BITWISE_AND, a[2]),
            Op::IshlI => self.with_number(a, op::SHIFT_LEFT_LOGICAL, a[2] & 31),
            Op::UshrI => self.with_number(a, op::SHIFT_RIGHT_LOGICAL, a[2] & 31),
            Op::IshrI => self.with_number(a, op::SHIFT_RIGHT_ARITHMETIC, a[2] & 31),

            Op::F2i => self.made_whole(a, true),
            Op::F2u => self.made_whole(a, false),
            Op::I2f => {
                let v = self.word(a[1]);
                self.floating(a[0], op::CONVERT_S_TO_F, &[v]);
            }
            Op::U2f => {
                let v = self.word(a[1]);
                self.floating(a[0], op::CONVERT_U_TO_F, &[v]);
            }
            Op::F2h => {
                let (v, none, float) = (self.real(a[1]), self.m.real(0.0), self.m.float());
                let two = self.m.vector(float, 2);
                let pair = self.m.value(op::COMPOSITE_CONSTRUCT, two, &[v, none]);
                self.whole_glsl(a[0], glsl::PACK_HALF, &[pair]);
            }
            Op::H2f => {
                let (v, float) = (self.word(a[1]), self.m.float());
                let two = self.m.vector(float, 2);
                let pair = self.m.glsl(glsl::UNPACK_HALF, two, &[v]);
                self.component(a[0], pair, Element::Float, 0);
            }
            Op::Sext8 => self.sign_extended(a, 24),
            Op::Sext16 => self.sign_extended(a, 16),

            Op::If => self.branch(a),
            Op::Else => self.otherwise(),
            Op::EndIf => {
                let mut side = self.sides[self.depth - 1];
                if !self.dead {
                    self.go(side.merge);
                    side.reached = true;
                }
                self.after(side);
            }
            Op::Loop => self.turn(),
            Op::EndLoop => {
                let side = self.sides[self.depth - 1];
                if !self.dead {
                    self.go(side.again);
                }
                self.label(side.again);
                self.go(side.header);
                self.after(side);
            }
            Op::Break | Op::Continue => {
                // (the innermost loop: a program that has been verified is in one)
                if let Some(side) = self.sides[..self.depth].iter_mut().rev().find(|s| s.is_loop) {
                    side.reached |= i.op == Op::Break;
                    let to = if i.op == Op::Break { side.merge } else { side.again };
                    self.go(to);
                }
            }
            Op::Barrier => {
                // acquire and release, of buffers, the threadgroup's memory and images
                const ORDER: u32 = 0x8 | 0x40 | 0x100 | 0x800;
                let (group, order) = (self.m.number(WORKGROUP), self.m.number(ORDER));
                self.m.run(op::CONTROL_BARRIER, &[group, group, order]);
            }
            Op::Kill => self.discard(None),
            Op::KillIf => {
                let v = self.truth(a[0]);
                self.discard(Some(v));
            }
            Op::End => self.leave(),

            Op::VoteAny | Op::VoteAll => {
                self.group(capability::GROUP_VOTE);
                let (scope, v, bool) = (self.m.number(SUBGROUP), self.truth(a[1]), self.m.bool());
                let which = if i.op == Op::VoteAny { op::GROUP_ANY } else { op::GROUP_ALL };
                let id = self.m.value(which, bool, &[scope, v]);
                self.define(a[0], Form::Truth(id));
            }
            Op::Ballot => {
                self.group(capability::GROUP_BALLOT);
                self.facts.used.needs |= if self.stage == Stage::Kernel { needs::NARROW } else { needs::NARROW_IN_DRAWS };
                let (scope, v, uint) = (self.m.number(SUBGROUP), self.truth(a[1]), self.m.uint());
                let four = self.m.vector(uint, 4);
                let all = self.m.value(op::GROUP_BALLOT, four, &[scope, v]);
                self.component(a[0], all, Element::Uint, 0);
            }
            Op::Elect => {
                self.group(capability::GROUP);
                let (scope, bool) = (self.m.number(SUBGROUP), self.m.bool());
                let id = self.m.value(op::GROUP_ELECT, bool, &[scope]);
                self.define(a[0], Form::Truth(id));
            }
            Op::ReadFirst => {
                self.group(capability::GROUP_BALLOT);
                let of = [self.m.number(SUBGROUP), self.word(a[1])];
                self.whole(a[0], op::GROUP_BROADCAST_FIRST, &of);
            }
            Op::Shuffle => {
                self.group(capability::GROUP_SHUFFLE);
                let (lanes, uint, from) = (self.lanes(), self.m.uint(), self.word(a[2]));
                let one = self.m.number(1);
                let last = self.m.value(op::I_SUB, uint, &[lanes, one]);
                let from = self.m.value(op::BITWISE_AND, uint, &[from, last]);
                let of = [self.m.number(SUBGROUP), self.word(a[1]), from];
                self.whole(a[0], op::GROUP_SHUFFLE, &of);
            }
            Op::Reduce => self.reduce(a),
            Op::QuadSwap => {
                self.group(capability::GROUP_QUAD);
                let of = [self.m.number(SUBGROUP), self.word(a[1]), self.m.number(a[2] - 1)];
                self.whole(a[0], op::GROUP_QUAD_SWAP, &of);
            }
            Op::QuadRead => self.quad_read(a),

            _ if self.memory(i) => {}
            _ if self.of_stage(i)? => {}
            _ => self.texture(i)?,
        }
        Ok(())
    }

    // --- arithmetic ---

    fn floats(&mut self, a: &[u32], op: u32) {
        let of = [self.real(a[1]), self.real(a[2])];
        self.floating(a[0], op, &of);
    }
    fn floats_glsl(&mut self, a: &[u32], which: u32) {
        let of = [self.real(a[1]), self.real(a[2])];
        self.floating_glsl(a[0], which, &of);
    }
    fn float_glsl(&mut self, a: &[u32], which: u32) {
        let v = self.real(a[1]);
        self.floating_glsl(a[0], which, &[v]);
    }
    fn floats_compared(&mut self, a: &[u32], op: u32) {
        let (x, y) = (self.real(a[1]), self.real(a[2]));
        self.compared(a[0], op, x, y);
    }
    fn wholes(&mut self, a: &[u32], op: u32) {
        let of = [self.word(a[1]), self.word(a[2])];
        self.whole(a[0], op, &of);
    }
    fn wholes_glsl(&mut self, a: &[u32], which: u32) {
        let of = [self.word(a[1]), self.word(a[2])];
        self.whole_glsl(a[0], which, &of);
    }
    fn wholes_compared(&mut self, a: &[u32], op: u32) {
        let (x, y) = (self.word(a[1]), self.word(a[2]));
        self.compared(a[0], op, x, y);
    }
    fn whole_of(&mut self, a: &[u32], op: u32) {
        let v = self.word(a[1]);
        self.whole(a[0], op, &[v]);
    }
    fn whole_of_glsl(&mut self, a: &[u32], which: u32) {
        let v = self.word(a[1]);
        self.whole_glsl(a[0], which, &[v]);
    }
    fn with_number(&mut self, a: &[u32], op: u32, n: u32) {
        let of = [self.word(a[1]), self.m.number(n)];
        self.whole(a[0], op, &of);
    }

    fn copy(&mut self, d: u32, s: u32) {
        let from = self.slots[s as usize];
        let form = match self.known(s) {
            Some(v) => Form::Known(v),
            None if self.holds(from.truth) => Form::Truth(from.truth.id),
            None if self.holds(from.float) => Form::Float(from.float.id),
            None => Form::Word(self.word(s)),
        };
        self.define(d, form);
    }
    /// One of two values, in the form both have.
    fn select(&mut self, a: &[u32]) {
        let c = self.truth(a[1]);
        let float = |w: &Self, s: u32| w.has_float(s) || w.known(s).is_some();
        if (self.has_float(a[2]) || self.has_float(a[3])) && float(self, a[2]) && float(self, a[3]) {
            let of = [c, self.real(a[2]), self.real(a[3])];
            self.floating(a[0], op::SELECT, &of);
        } else {
            let of = [c, self.word(a[2]), self.word(a[3])];
            self.whole(a[0], op::SELECT, &of);
        }
    }
    fn truth_as(&mut self, d: u32, s: u32, n: u32) {
        let c = self.truth(s);
        if n == ONE {
            let of = [c, self.m.real(1.0), self.m.real(0.0)];
            self.floating(d, op::SELECT, &of);
        } else {
            let of = [c, self.m.number(n), self.m.number(0)];
            self.whole(d, op::SELECT, &of);
        }
    }
    fn logic(&mut self, a: &[u32], bits: u32, truths: Option<u32>) {
        match truths {
            Some(op) if self.has_truth(a[1]) && self.has_truth(a[2]) => {
                let (x, y) = (self.truth(a[1]), self.truth(a[2]));
                self.compared(a[0], op, x, y);
            }
            _ => self.wholes(a, bits),
        }
    }
    /// A shift by a slot counts its low five bits, as Metal's do.
    fn shift(&mut self, a: &[u32], op: u32) {
        let by = match self.known(a[2]) {
            Some(n) => self.m.number(n & 31),
            None => {
                let (uint, by, last) = (self.m.uint(), self.word(a[2]), self.m.number(31));
                self.m.value(op::BITWISE_AND, uint, &[by, last])
            }
        };
        let v = self.word(a[1]);
        self.whole(a[0], op, &[v, by]);
    }
    fn high(&mut self, a: &[u32], op: u32) {
        let (uint, x, y) = (self.m.uint(), self.word(a[1]), self.word(a[2]));
        let pair = self.m.kind(op::TYPE_STRUCT, &[uint, uint]);
        let both = self.m.value(op, pair, &[x, y]);
        self.component(a[0], both, Element::Uint, 1);
    }
    /// What a signed division leaves. (Vulkan's own `OpSRem` promises nothing for a negative number.)
    fn remainder(&mut self, a: &[u32], of_divisor: bool) {
        let (x, y, uint) = (self.word(a[1]), self.word(a[2]), self.m.uint());
        let times = self.m.value(op::S_DIV, uint, &[x, y]);
        let whole = self.m.value(op::I_MUL, uint, &[times, y]);
        if !of_divisor {
            return self.whole(a[0], op::I_SUB, &[x, whole]);
        }
        // with the divisor's sign: moved by one divisor where it is not nothing and its sign is another
        let rest = self.m.value(op::I_SUB, uint, &[x, whole]);
        let (bool, none) = (self.m.bool(), self.m.number(0));
        let some = self.m.value(op::I_NOT_EQUAL, bool, &[rest, none]);
        let signs = self.m.value(op::BITWISE_XOR, uint, &[rest, y]);
        let other = self.m.value(op::S_LESS_THAN, bool, &[signs, none]);
        let moved = self.m.value(op::LOGICAL_AND, bool, &[some, other]);
        let by = self.m.value(op::SELECT, uint, &[moved, y, none]);
        self.whole(a[0], op::I_ADD, &[rest, by]);
    }
    /// A float to a whole number, held to what one can be; one that is no number gives 0.
    fn made_whole(&mut self, a: &[u32], signed: bool) {
        let (x, bool, uint, float) = (self.real(a[1]), self.m.bool(), self.m.uint(), self.m.float());
        // the largest float below the end, and the end itself
        let (least, most, end, last, convert) = if signed {
            (-2_147_483_648.0, 2_147_483_520.0, 2_147_483_648.0, i32::MAX as u32, op::CONVERT_F_TO_S)
        } else {
            (0.0, 4_294_967_040.0, 4_294_967_296.0, u32::MAX, op::CONVERT_F_TO_U)
        };
        let of = [x, self.m.real(least), self.m.real(most)];
        let inside = self.m.glsl(glsl::N_CLAMP, float, &of);
        let whole = self.m.value(convert, uint, &[inside]);
        let (end, last) = (self.m.real(end), self.m.number(last));
        let past = self.m.value(op::F_ORD_GREATER_THAN_EQUAL, bool, &[x, end]);
        if !signed {
            return self.whole(a[0], op::SELECT, &[past, last, whole]);
        }
        let held = self.m.value(op::SELECT, uint, &[past, last, whole]);
        let none = self.m.number(0);
        let no_number = self.m.value(op::F_UNORD_NOT_EQUAL, bool, &[x, x]);
        self.whole(a[0], op::SELECT, &[no_number, none, held]);
    }
    fn sign_extended(&mut self, a: &[u32], by: u32) {
        let (v, uint, by) = (self.word(a[1]), self.m.uint(), self.m.number(by));
        let up = self.m.value(op::SHIFT_LEFT_LOGICAL, uint, &[v, by]);
        self.whole(a[0], op::SHIFT_RIGHT_ARITHMETIC, &[up, by]);
    }

    // --- the way through ---

    fn branch(&mut self, a: &[u32]) {
        let c = self.truth(a[0]);
        let (then, merge) = (self.m.id(), self.m.id());
        let two = self.p.is_else(a[1]);
        let other = if two { self.m.id() } else { merge };
        self.m.run(op::SELECTION_MERGE, &[merge, 0]);
        self.m.run(op::BRANCH_CONDITIONAL, &[c, then, other]);
        let serial = self.next_serial();
        self.enter(Side { serial, merge, other, reached: !two, ..Side::default() });
        self.label(then);
    }
    fn otherwise(&mut self) {
        let serial = self.next_serial();
        let (dead, merge) = (self.dead, self.sides[self.depth - 1].merge);
        let side = &mut self.sides[self.depth - 1];
        side.reached |= !dead;
        side.serial = serial;
        let other = side.other;
        if !dead {
            self.go(merge);
        }
        self.open[self.depth] = serial;
        self.label(other);
    }
    fn turn(&mut self) {
        let (header, body) = (self.m.id(), self.m.id());
        let (merge, again) = (self.m.id(), self.m.id());
        self.go(header);
        let serial = self.next_serial();
        self.enter(Side { is_loop: true, serial, merge, again, header, ..Side::default() });
        self.label(header);
        self.m.run(op::LOOP_MERGE, &[merge, again, 0]);
        self.go(body);
        self.label(body);
    }
    /// The pixel is gone (where `when`): the device goes on with it as a helper, or it is remembered to the end, so that
    /// its neighbours' slopes stay right either way.
    fn discard(&mut self, when: Option<u32>) {
        if self.killed != 0 {
            let id = match when {
                Some(c) => {
                    let bool = self.m.bool();
                    let was = self.m.value(op::LOAD, bool, &[self.killed]);
                    self.m.value(op::LOGICAL_OR, bool, &[was, c])
                }
                None => self.m.truth(true),
            };
            return self.m.run(op::STORE, &[self.killed, id]);
        }
        self.m.extension("SPV_EXT_demote_to_helper_invocation", capability::DEMOTE);
        let end = when.map(|c| self.guard(c));
        self.m.run(op::DEMOTE, &[]);
        if let Some(end) = end {
            self.go(end);
            self.label(end);
        }
    }
    /// What follows only where `c`: the label to go to after it.
    pub(super) fn guard(&mut self, c: u32) -> u32 {
        let (then, end) = (self.m.id(), self.m.id());
        self.m.run(op::SELECTION_MERGE, &[end, 0]);
        self.m.run(op::BRANCH_CONDITIONAL, &[c, then, end]);
        self.label(then);
        end
    }
    fn leave(&mut self) {
        if self.dead {
            return;
        }
        if self.killed != 0 {
            let bool = self.m.bool();
            let gone = self.m.value(op::LOAD, bool, &[self.killed]);
            let end = self.guard(gone);
            self.m.run(op::KILL, &[]);
            self.label(end);
        }
        self.m.run(op::RETURN, &[]);
        self.dead = true;
    }

    // --- the other lanes ---

    /// An operation of the capability `which` is used, as wide as the GPU's SIMD-groups are: Metal promises no width.
    pub(super) fn group(&mut self, which: u32) {
        for c in [capability::GROUP, which] {
            self.m.capability(c);
            self.facts.used.needs |= 1 << (needs::GROUP_OPERATIONS + c - capability::GROUP);
        }
        self.facts.used.needs |= match self.stage {
            Stage::Kernel => 0,
            Stage::Fragment => needs::GROUPS_IN_FRAGMENT,
            Stage::Vertex => needs::GROUPS_IN_VERTEX,
        };
    }
    /// The value of one of the quad's four. Which one has to be a constant to SPIR-V 1.3, so all four are asked.
    fn quad_read(&mut self, a: &[u32]) {
        self.group(capability::GROUP_QUAD);
        let (scope, uint, bool) = (self.m.number(SUBGROUP), self.m.uint(), self.m.bool());
        let (v, which, three) = (self.word(a[1]), self.word(a[2]), self.m.number(3));
        let which = self.m.value(op::BITWISE_AND, uint, &[which, three]);
        let zero = self.m.number(0);
        let mut found = self.m.value(op::GROUP_QUAD_BROADCAST, uint, &[scope, v, zero]);
        for n in 1..4 {
            let n = self.m.number(n);
            let other = self.m.value(op::GROUP_QUAD_BROADCAST, uint, &[scope, v, n]);
            let this = self.m.value(op::I_EQUAL, bool, &[which, n]);
            found = self.m.value(op::SELECT, uint, &[this, other, found]);
        }
        self.define(a[0], Form::Word(found));
    }
    fn reduce(&mut self, a: &[u32]) {
        /// `cpu.hpp`'s operations: SPIR-V's, counted from `OpGroupNonUniformIAdd`, and whether it is one of floats.
        const HOW: [(u32, bool); 13] = [
            (0, false),
            (1, true),
            (2, false),
            (3, true),
            (4, false),
            (7, false),
            (5, false),
            (8, false),
            (6, true),
            (9, true),
            (10, false),
            (11, false),
            (12, false),
        ];
        const CLUSTERED: u32 = 3;
        self.group(capability::GROUP_ARITHMETIC);
        let (which, float) = HOW[a[3] as usize];
        let (scope, cluster) = (self.m.number(SUBGROUP), a[4]);
        let v = if float { self.real(a[1]) } else { self.word(a[1]) };
        let mut of = [scope, a[2], v, 0];
        let mut n = 3;
        if a[2] == 0 && cluster != 0 && cluster < 32 {
            self.m.capability(capability::GROUP_CLUSTERED);
            (of[1], of[3], n) = (CLUSTERED, self.m.number(cluster), 4);
        }
        if float {
            self.floating(a[0], op::GROUP_I_ADD + which, &of[..n]);
        } else {
            self.whole(a[0], op::GROUP_I_ADD + which, &of[..n]);
        }
    }
}
