//! Buffers, the threadgroup's memory, a lane's own and the constant data: bytes in the program, words here.
//!
//! A read of one byte or two is cut out of the word it is in. A write of them must leave the bytes beside alone while
//! another invocation writes those, so it is two atomic operations; a word written is one ordinary store.

use super::*;
use crate::program::Instruction;
use crate::spirv::{glsl, storage};

/// Where the device buffers' bindings begin.
const DEVICE_BUFFERS: u32 = 32;
/// The push constants every device has room for: 128 bytes.
const PUSHED: u32 = 32;

/// `cpu.hpp`'s atomics as SPIR-V has them; those of floats are made of a comparison.
enum Atomic {
    Is(u32),
    Swap,
    Float(Float),
}
#[derive(Clone, Copy)]
enum Float {
    Add,
    Min,
    Max,
}
const ATOMICS: [Atomic; 13] = [
    Atomic::Is(op::ATOMIC_I_ADD),
    Atomic::Is(op::ATOMIC_S_MIN),
    Atomic::Is(op::ATOMIC_U_MIN),
    Atomic::Is(op::ATOMIC_S_MAX),
    Atomic::Is(op::ATOMIC_U_MAX),
    Atomic::Is(op::ATOMIC_AND),
    Atomic::Is(op::ATOMIC_OR),
    Atomic::Is(op::ATOMIC_XOR),
    Atomic::Is(op::ATOMIC_EXCHANGE),
    Atomic::Swap,
    Atomic::Float(Float::Add),
    Atomic::Float(Float::Min),
    Atomic::Float(Float::Max),
];

impl Writer<'_, '_> {
    /// Whether the instruction is one of memory, and then it is written.
    pub(super) fn memory(&mut self, i: &Instruction) -> bool {
        let a = i.args;
        match i.op {
            Op::LoadUboConst => {
                let from = self.constant_buffer(a[1]);
                self.load(a[0], from, None, a[2], a[3]);
            }
            Op::LoadUbo => {
                let from = self.constant_buffer(a[1]);
                self.load(a[0], from, Some(a[2]), a[3], a[4]);
            }
            Op::LoadSsbo => {
                let from = self.device_buffer(a[1]);
                self.load(a[0], from, Some(a[2]), a[3], a[4]);
            }
            Op::StoreSsbo => {
                let to = self.device_buffer(a[0]);
                self.facts.used.needs |= needs::STORES;
                self.store(to, a[1], a[2], a[3], a[4]);
            }
            Op::LoadShared | Op::LoadScratch | Op::LoadConstData => {
                let from = self.own(i.op);
                self.load(a[0], from, Some(a[1]), a[2], a[3]);
            }
            Op::StoreShared | Op::StoreScratch => {
                let to = self.own(i.op);
                self.store(to, a[0], a[1], a[2], a[3]);
            }
            Op::SsboSize => {
                let Memory::Buffer(variable, moved) = self.device_buffer(a[1]) else { return true };
                let uint = self.m.uint();
                let mut words = self.m.value(op::ARRAY_LENGTH, uint, &[variable, 0]);
                if let Some(k) = moved {
                    let before = self.pushed(k);
                    words = self.m.value(op::I_SUB, uint, &[words, before]);
                }
                let two = self.m.number(2);
                self.whole(a[0], op::SHIFT_LEFT_LOGICAL, &[words, two]);
            }
            Op::SsboAtomic => {
                let on = self.device_buffer(a[2]);
                self.facts.used.needs |= needs::STORES;
                self.atomic(a[0], a[1], on, a[3], a[4], a[5], a[6]);
            }
            Op::SharedAtomic => {
                let on = self.own(i.op);
                self.atomic(a[0], a[1], on, a[2], a[3], a[4], a[5]);
            }
            _ => return false,
        }
        true
    }

    // --- what there is ---

    /// A buffer read at constant places near its beginning is a uniform one, which a GPU has short ways to; any other is
    /// a storage buffer nobody writes, as Metal's constant buffers may be as large as they like.
    fn constant_buffer(&mut self, n: u32) -> Memory {
        let k = n as usize;
        let end = self.facts.ends[k];
        let moved = self.moved(0, n);
        if end > UNIFORM_MOST || moved.is_some() {
            if self.ubos[k] == 0 {
                self.ubos[k] = self.storage_buffer(n, true);
                self.facts.used.constant |= 1 << n;
            }
            return Memory::Buffer(self.ubos[k], moved);
        }
        if self.ubos[k] == 0 {
            let uint = self.m.uint();
            let four = self.m.vector(uint, 4);
            let rows = self.m.number(end.div_ceil(16).max(1));
            let (array, new) = self.m.laid_out(op::TYPE_ARRAY, 16, &[four, rows]);
            if new {
                self.m.decorate(array, decoration::ARRAY_STRIDE, &[16]);
            }
            let block = self.block_of(array);
            self.ubos[k] = self.m.variable(storage::UNIFORM, block, None);
            self.bind(self.ubos[k], 0, n);
            self.facts.used.uniform |= 1 << n;
        }
        Memory::Uniform(self.ubos[k])
    }
    fn device_buffer(&mut self, n: u32) -> Memory {
        let k = n as usize;
        if self.ssbos[k] == 0 {
            let read_only = self.facts.used.written >> n & 1 == 0;
            self.ssbos[k] = self.storage_buffer(DEVICE_BUFFERS + n, read_only);
            self.facts.used.device |= 1 << n;
        }
        Memory::Buffer(self.ssbos[k], self.moved(1, n))
    }
    /// Which push constant buffer `n` of a kind has, if it has one.
    fn moved(&self, kind: usize, n: u32) -> Option<u32> {
        let below = (1u32 << n) - 1;
        let earlier = if kind == 1 { self.o.moved[0].count_ones() } else { 0 };
        (self.o.moved[kind] >> n & 1 != 0).then(|| self.o.push + earlier + (self.o.moved[kind] & below).count_ones())
    }
    /// Push constant `k`.
    fn pushed(&mut self, k: u32) -> u32 {
        let uint = self.m.uint();
        if self.pushed == 0 {
            let room = self.m.number(PUSHED);
            let (array, new) = self.m.laid_out(op::TYPE_ARRAY, 4, &[uint, room]);
            if new {
                self.m.decorate(array, decoration::ARRAY_STRIDE, &[4]);
            }
            let block = self.block_of(array);
            self.pushed = self.m.variable(storage::PUSH_CONSTANT, block, None);
        }
        let pointer = self.m.pointer(storage::PUSH_CONSTANT, uint);
        let (first, k) = (self.m.number(0), self.m.number(k.min(PUSHED - 1)));
        let at = self.m.value(op::ACCESS_CHAIN, pointer, &[self.pushed, first, k]);
        self.m.value(op::LOAD, uint, &[at])
    }
    fn storage_buffer(&mut self, binding: u32, read_only: bool) -> u32 {
        let uint = self.m.uint();
        let (array, new) = self.m.laid_out(op::TYPE_RUNTIME_ARRAY, 4, &[uint]);
        if new {
            self.m.decorate(array, decoration::ARRAY_STRIDE, &[4]);
        }
        let block = self.block_of(array);
        let variable = self.m.variable(storage::STORAGE_BUFFER, block, None);
        self.bind(variable, 0, binding);
        if read_only {
            self.m.decorate(variable, decoration::NON_WRITABLE, &[]);
        }
        variable
    }
    fn block_of(&mut self, array: u32) -> u32 {
        let (block, new) = self.m.laid_out(op::TYPE_STRUCT, 1, &[array]);
        if new {
            self.m.decorate(block, decoration::BLOCK, &[]);
            self.m.put(crate::spirv::Section::Decorations, op::MEMBER_DECORATE, [&[block, 0, decoration::OFFSET, 0], &[], &[]]);
        }
        block
    }
    /// The memory an instruction names by its kind alone.
    fn own(&mut self, op: Op) -> Memory {
        let uint = self.m.uint();
        let bytes = match op {
            Op::LoadScratch | Op::StoreScratch => self.p.scratch_bytes,
            Op::LoadConstData => self.p.constant_bytes,
            _ => self.o.shared_bytes,
        };
        let words = bytes.div_ceil(4).max(1);
        let length = self.m.number(words);
        let array = self.m.kind(op::TYPE_ARRAY, &[uint, length]);
        match op {
            Op::LoadScratch | Op::StoreScratch => {
                if self.scratch == 0 {
                    self.scratch = self.m.local(array, None);
                }
                Memory::Own(self.scratch, words)
            }
            Op::LoadConstData => {
                if self.table == 0 {
                    self.table = self.constant_data(array, words);
                }
                Memory::Table(self.table, words)
            }
            _ => {
                if self.shared == 0 {
                    self.shared = self.m.variable(storage::WORKGROUP, array, None);
                }
                Memory::Shared(self.shared, words)
            }
        }
    }
    fn constant_data(&mut self, array: u32, words: u32) -> u32 {
        let data = self.p.constants();
        for &w in data {
            self.m.number(w);
        }
        let all = self.m.id();
        self.m.numbers(array, all, data, words);
        self.m.variable(storage::PRIVATE, array, Some(all))
    }
    pub(super) fn bind(&mut self, variable: u32, set: u32, binding: u32) {
        self.m.decorate(variable, decoration::DESCRIPTOR_SET, &[self.o.set + set]);
        self.m.decorate(variable, decoration::BINDING, &[binding]);
    }

    // --- where in it ---

    /// Byte `slot + number` of `m`.
    fn place(&mut self, m: Memory, slot: Option<u32>, number: u32) -> Place {
        let uint = self.m.uint();
        let known = match slot {
            None => Some(number),
            Some(s) => self.known(s).map(|v| v.wrapping_add(number)),
        };
        if let Some(at) = known {
            return Place { pointer: self.pointer(m, Index::Known(at / 4)), shift: Shift::By(8 * (at & 3)) };
        }
        let (index, byte) = self.word_of(slot.unwrap_or(0), number);
        let three = self.m.number(3);
        let pointer = self.pointer(m, Index::Id(index));
        let low = self.m.value(op::BITWISE_AND, uint, &[byte, three]);
        Place { pointer, shift: Shift::Id(self.m.value(op::SHIFT_LEFT_LOGICAL, uint, &[low, three])) }
    }
    /// The same for a whole word, whose place in it is nothing.
    fn word_place(&mut self, m: Memory, slot: Option<u32>, number: u32) -> u32 {
        let known = match slot {
            None => Some(number),
            Some(s) => self.known(s).map(|v| v.wrapping_add(number)),
        };
        let index = match (known, slot) {
            (Some(at), _) => Index::Known(at / 4),
            (None, slot) => Index::Id(self.word_of(slot.unwrap_or(0), number).0),
        };
        self.pointer(m, index)
    }
    /// The word byte `slot + number` is in, and that byte. The number is added before the shift: an offset below nothing
    /// comes back up through 2^32, which a sum of words would not.
    fn word_of(&mut self, slot: u32, number: u32) -> (u32, u32) {
        let s = self.slots[slot as usize];
        let word = self.word(slot);
        if number == 0 && self.holds(s.index) {
            return (s.index.id, word);
        }
        let (uint, two, at) = (self.m.uint(), self.m.number(2), self.add(word, number));
        let id = self.m.value(op::SHIFT_RIGHT_LOGICAL, uint, &[at, two]);
        if number == 0 {
            let made = self.now(&s);
            self.slots[slot as usize].index = Held { id, made };
        }
        (id, at)
    }
    fn pointer(&mut self, m: Memory, at: Index) -> u32 {
        let uint = self.m.uint();
        let (class, base, words) = match m {
            Memory::Buffer(v, _) => (storage::STORAGE_BUFFER, v, None),
            Memory::Uniform(v) => (storage::UNIFORM, v, None),
            Memory::Shared(v, n) => (storage::WORKGROUP, v, Some(n)),
            Memory::Own(v, n) => (storage::FUNCTION, v, Some(n)),
            Memory::Table(v, n) => (storage::PRIVATE, v, Some(n)),
        };
        let pointer = self.m.pointer(class, uint);
        if let (Memory::Uniform(_), Index::Known(n)) = (m, at) {
            let of = [base, self.m.number(0), self.m.number(n / 4), self.m.number(n % 4)];
            return self.m.value(op::ACCESS_CHAIN, pointer, &of);
        }
        let index = match (at, words) {
            (Index::Known(n), Some(words)) => self.m.number(n.min(words - 1)),
            (Index::Known(n), None) => self.m.number(n),
            (Index::Id(id), Some(words)) => {
                let last = self.m.number(words - 1);
                self.m.glsl(glsl::U_MIN, uint, &[id, last])
            }
            (Index::Id(id), None) => id,
        };
        if words.is_some() {
            return self.m.value(op::ACCESS_CHAIN, pointer, &[base, index]);
        }
        let index = match m {
            Memory::Buffer(_, Some(k)) => {
                let before = self.pushed(k);
                self.m.value(op::I_ADD, uint, &[index, before])
            }
            _ => index,
        };
        let first = self.m.number(0);
        self.m.value(op::ACCESS_CHAIN, pointer, &[base, first, index])
    }

    // --- reads and writes ---

    fn load(&mut self, d: u32, m: Memory, slot: Option<u32>, number: u32, width: u32) {
        let uint = self.m.uint();
        if width == 4 {
            let pointer = self.word_place(m, slot, number);
            return self.whole(d, op::LOAD, &[pointer]);
        }
        let place = self.place(m, slot, number);
        let word = self.m.value(op::LOAD, uint, &[place.pointer]);
        let shifted = self.shifted(op::SHIFT_RIGHT_LOGICAL, word, &place.shift);
        let mask = self.m.number((1 << (8 * width)) - 1);
        self.whole(d, op::BITWISE_AND, &[shifted, mask]);
    }
    fn shifted(&mut self, op: u32, v: u32, by: &Shift) -> u32 {
        let uint = self.m.uint();
        let by = match *by {
            Shift::By(0) => return v,
            Shift::By(n) => self.m.number(n),
            Shift::Id(id) => id,
        };
        self.m.value(op, uint, &[v, by])
    }
    fn store(&mut self, m: Memory, slot: u32, number: u32, width: u32, value: u32) {
        let value = self.word(value);
        // (made before the way parts, so that both sides have it)
        let place = if width == 4 {
            Place { pointer: self.word_place(m, Some(slot), number), shift: Shift::By(0) }
        } else {
            self.place(m, Some(slot), number)
        };
        let end = self.not_discarded();
        if width == 4 {
            self.m.run(op::STORE, &[place.pointer, value]);
        } else {
            self.store_part(m, &place, (1 << (8 * width)) - 1, value);
        }
        if let Some((end, _)) = end {
            self.go(end);
            self.label(end);
        }
    }
    fn store_part(&mut self, m: Memory, place: &Place, mask: u32, value: u32) {
        let (uint, bits) = (self.m.uint(), self.m.number(mask));
        let value = self.m.value(op::BITWISE_AND, uint, &[value, bits]);
        let value = self.shifted(op::SHIFT_LEFT_LOGICAL, value, &place.shift);
        let there = self.shifted(op::SHIFT_LEFT_LOGICAL, bits, &place.shift);
        let others = self.m.value(op::NOT, uint, &[there]);
        let Some(scope) = scope(m) else {
            let was = self.m.value(op::LOAD, uint, &[place.pointer]);
            let kept = self.m.value(op::BITWISE_AND, uint, &[was, others]);
            let now = self.m.value(op::BITWISE_OR, uint, &[kept, value]);
            return self.m.run(op::STORE, &[place.pointer, now]);
        };
        let (scope, order) = (self.m.number(scope), self.m.number(RELAXED));
        self.m.value(op::ATOMIC_AND, uint, &[place.pointer, scope, order, others]);
        self.m.value(op::ATOMIC_OR, uint, &[place.pointer, scope, order, value]);
    }
    /// Memory is not written for a pixel that has been discarded: the label after what is, and the block before it.
    pub(super) fn not_discarded(&mut self) -> Option<(u32, u32)> {
        if self.killed == 0 {
            return None;
        }
        let bool = self.m.bool();
        let gone = self.m.value(op::LOAD, bool, &[self.killed]);
        let here = self.m.value(op::LOGICAL_NOT, bool, &[gone]);
        let from = self.block;
        Some((self.guard(here), from))
    }

    #[allow(clippy::too_many_arguments)]   // (the instruction's own operands)
    fn atomic(&mut self, d: u32, which: u32, on: Memory, slot: u32, number: u32, value: u32, expected: u32) {
        let uint = self.m.uint();
        let none = self.m.number(0);
        let pointer = self.word_place(on, Some(slot), number);
        let (scope, order) = (self.m.number(scope(on).unwrap_or(DEVICE)), self.m.number(RELAXED));
        let atomic = &ATOMICS[which as usize];
        let v = if let Atomic::Float(_) = atomic { self.real(value) } else { self.word(value) };
        let e = if expected == NONE { none } else { self.word(expected) };
        let end = self.not_discarded();
        let was = match *atomic {
            Atomic::Is(op) => self.m.value(op, uint, &[pointer, scope, order, v]),
            Atomic::Swap => self.m.value(op::ATOMIC_COMPARE_EXCHANGE, uint, &[pointer, scope, order, order, v, e]),
            Atomic::Float(how) => self.float_atomic(how, pointer, scope, order, v),
        };
        let was = match end {
            Some((end, before)) => {
                let here = self.block;
                self.go(end);
                self.label(end);
                self.m.value(op::PHI, uint, &[was, here, none, before])
            }
            None => was,
        };
        if d != NONE {
            self.define(d, Form::Word(was));
        }
    }
    /// The word read, and the result put there if it is still the same, until it is.
    fn float_atomic(&mut self, how: Float, pointer: u32, scope: u32, order: u32, v: u32) -> u32 {
        let (uint, float, bool) = (self.m.uint(), self.m.float(), self.m.bool());
        let first = self.m.value(op::ATOMIC_LOAD, uint, &[pointer, scope, order]);
        let (before, header, body) = (self.block, self.m.id(), self.m.id());
        let (again, merge) = (self.m.id(), self.m.id());
        let (now, seen) = (self.m.id(), self.m.id());
        self.go(header);
        self.label(header);
        self.m.run(op::PHI, &[uint, now, first, before, seen, again]);
        self.m.run(op::LOOP_MERGE, &[merge, again, 0]);
        self.go(body);
        self.label(body);
        let was = self.m.value(op::BITCAST, float, &[now]);
        let next = match how {
            Float::Add => self.m.value(op::F_ADD, float, &[was, v]),
            Float::Min => self.m.glsl(glsl::N_MIN, float, &[was, v]),
            Float::Max => self.m.glsl(glsl::N_MAX, float, &[was, v]),
        };
        let next = self.m.value(op::BITCAST, uint, &[next]);
        self.m.run(op::ATOMIC_COMPARE_EXCHANGE, &[uint, seen, pointer, scope, order, order, next, now]);
        let done = self.m.value(op::I_EQUAL, bool, &[seen, now]);
        self.m.run(op::BRANCH_CONDITIONAL, &[done, merge, again]);
        self.label(again);
        self.go(header);
        self.label(merge);
        now
    }
}

#[derive(Clone, Copy)]
enum Index {
    Known(u32),
    Id(u32),
}
/// Who else may be writing the same word; none for a lane's own memory.
fn scope(m: Memory) -> Option<u32> {
    match m {
        Memory::Buffer(..) | Memory::Uniform(_) => Some(DEVICE),
        Memory::Shared(..) => Some(WORKGROUP),
        Memory::Own(..) | Memory::Table(..) => None,
    }
}
