//! A tiled pass's draws with their state in draw-state groups (`adreno/draw_groups.hpp` says why). The memory is C++'s, and
//! both languages read it alike.

use crate::a6xx;
use crate::draw_packets::{self, Draw};
use crate::pm4::{Packet, Packets, Run, Sink, Words, MAX_TYPE4_COUNT};
use crate::registers::{self, Held, PAGE, PAGES};

/// The groups there are (draw_groups.hpp: `kGroups`).
pub const GROUPS: usize = 7;
/// A group's words begin at a multiple of so many.
const ALIGN: usize = 64;
/// Each group's places in the slots: the draw's own words, and two for what it is set to.
const SLOTS: usize = 3;

/// What the groups of a pass hold (draw_groups.hpp: `Groups`).
#[repr(C)]
#[derive(Debug)]
pub struct Groups {
    held: Held,
    /// the static group that is group 0 now, 0 for none
    static_set: u64,
    /// how many registers are held
    registers: u32,
    /// a bit for each group set to what its slot holds
    set: u32,
    /// a bit for each group whose words are in the second of its two slots
    second: u32,
    /// how many they are
    words: [u32; GROUPS],
    /// the numbers of `held`'s pages, in order
    order: [u16; PAGES],
}

/// How a draw's words are to go into groups (draw_groups.hpp: `How`).
#[repr(C)]
#[derive(Debug)]
pub struct How {
    static_gpu: u64,
    static_words: u32,
    is: u32,
}

impl How {
    /// the program in the resources' group
    const ONE_PROGRAM: u32 = 1;
    const ALL_DIRTY: u32 = 2;
    const STATICS_EVERY_DRAW: u32 = 4;
    const STATICS_ALL_AFTER: u32 = 8;

    const fn is(&self, what: u32) -> bool {
        self.is & what != 0
    }
}

/// What came of it, and what it cost (draw_groups.hpp: `Done`).
#[repr(C)]
#[derive(Debug, Default)]
pub struct Done {
    used: u32,
    is: u32,
    packets: u32,
    kept: u32,
    same: u32,
    built: [u32; GROUPS],
    words: [u32; GROUPS],
    own: [u32; GROUPS],
}

impl Done {
    const FORGOT: u32 = 1;
    const FULL: u32 = 2;
    const STATIC_SET: u32 = 4;
}

/// Words of the GPU's for the groups, and the address of the first.
#[derive(Debug)]
pub struct Place<'a> {
    /// the words
    pub words: &'a mut [u32],
    /// where the GPU finds them
    pub gpu: u64,
}

/// The group of a register; `one_program`: the program's with the resources'.
const fn group_of(reg: u32, one_program: bool) -> usize {
    match reg {
        0xa800..=0xbfff if registers::of_program(reg) && !one_program => 0,
        0xa800..=0xbfff => 1,
        0x8000..=0x87ff => 2,
        0x8800..=0x8fff => 3,
        0x9000..=0x97ff => 4,
        0x9800..=0xa7ff => 5,
        _ => 6,
    }
}

/// The pages there are registers of `group` in, from the first of one range to the end of the other.
const fn pages_of(group: usize) -> [core::ops::Range<u16>; 2] {
    match group {
        0 | 1 => [0x2a0..0x300, 0..0],
        2 => [0x200..0x220, 0..0],
        3 => [0x220..0x240, 0..0],
        4 => [0x240..0x260, 0..0],
        5 => [0x260..0x2a0, 0..0],
        _ => [0..0x200, 0x300..0x400],
    }
}

/// The registers of such a page that are in `group`, a bit for each: all of them, but for the program's.
fn of_group(page: u16, group: usize, one_program: bool) -> u64 {
    match group {
        0 | 1 if one_program => (group as u64).wrapping_neg(),
        0 => registers::program_of_page(page.into()),
        1 => !registers::program_of_page(page.into()),
        _ => !0,
    }
}

impl Groups {
    /// `reg` holds `value` from now on, and this draw `wrote` it. False when there is no place for it.
    fn hold(&mut self, wrote: &mut [u64; PAGES], reg: u32, value: u32) -> bool {
        let pages = self.held.pages();
        let Some(place) = self.held.place(reg) else { return false };
        if self.held.pages() != pages {
            let page = (reg as usize / PAGE) as u16;
            let at = self.order[..pages].partition_point(|&p| p < page);
            self.order.copy_within(at..pages, at + 1);
            self.order[at] = page;
        }
        self.registers += u32::from(self.held.put(place, reg, value));
        wrote[place] |= 1 << (reg as usize % PAGE);
        true
    }

    /// The registers of `group` that this draw did not write, as they were left.
    fn left_out(&self, w: &mut Words, group: usize, wrote: &[u64; PAGES], one_program: bool) {
        let mut run = Run::default();
        let order = self.order.get(..self.held.pages()).unwrap_or(&[]);
        for pages in pages_of(group) {
            let first = order.partition_point(|&page| page < pages.start);
            for &page in order[first..].iter().take_while(|&&page| page < pages.end) {
                let Some((place, written, values)) = self.held.page(page.into()) else { continue };
                let mut left = written & of_group(page, group, one_program) & !wrote[place];
                while left != 0 {
                    let at = left.trailing_zeros() as usize;
                    let count = (!(left >> at)).trailing_zeros() as usize; // (64 only from a whole page: `at` is 0 then)
                    w.registers_on(&mut run, u32::from(page) * PAGE as u32 + at as u32, &values[at..at + count]);
                    left = if at + count == PAGE { 0 } else { left >> (at + count) << (at + count) };
                }
            }
        }
    }
}

/// The entries of a `CP_SET_DRAW_STATE`.
struct Entries {
    words: [u32; 3 * (GROUPS + 1)],
    count: usize,
}

impl Entries {
    fn add(&mut self, group: usize, words: usize, dirty: bool, gpu: u64) {
        let dirty = if dirty { a6xx::CP_SET_DRAW_STATE_DIRTY } else { 0 };
        let entry = [words as u32 | a6xx::CP_SET_DRAW_STATE_ALL_MODES | dirty | (group as u32) << 24, gpu as u32, (gpu >> 32) as u32];
        self.words[self.count..self.count + 3].copy_from_slice(&entry);
        self.count += 3;
    }
}

/// A draw on its way to `to`: its registers and loads into the groups, every other packet as it is, the draw behind the
/// groups that changed. A register packet that changes nothing is left out, but for the program's.
struct Grouped<'a, 'w> {
    to: &'a mut Words<'w>,
    groups: &'a mut Groups,
    /// the draw's own words for each group
    own: [Words<'a>; GROUPS],
    /// what each was set to last and what it comes to now
    slots: [[&'a mut [u32]; 2]; GROUPS],
    /// a bit for each register of the pages that the draw wrote
    wrote: [u64; PAGES],
    place: Place<'a>,
    how: &'a How,
    done: Done,
}

impl<'a, 'w> Grouped<'a, 'w> {
    /// `slots` is what the last draw of the pass left there.
    fn new(to: &'a mut Words<'w>, groups: &'a mut Groups, slots: &'a mut [u32], place: Place<'a>, how: &'a How) -> Self {
        let slot = slots.len() / (GROUPS * SLOTS);
        let mut slots = slots.chunks_exact_mut(slot.max(1));
        let mut next = || slots.next().unwrap_or_default();
        let mut own: [&mut [u32]; GROUPS] = Default::default();
        let mut two: [[&mut [u32]; 2]; GROUPS] = Default::default();
        for (own, two) in own.iter_mut().zip(&mut two) {
            *own = next();
            *two = [next(), next()];
        }
        to.command(a6xx::CP_NOP, []);
        Grouped { to, groups, own: own.map(Words::new), slots: two, wrote: [0; PAGES], place, how, done: Done::default() }
    }

    /// The groups the draw changes set, before it; false when there is no room for them.
    fn set(&mut self) -> bool {
        let (g, how) = (&mut *self.groups, self.how);
        let mut entries = Entries { words: [0; 3 * (GROUPS + 1)], count: 0 };
        let mut program = false;
        if how.static_gpu != 0 && (how.static_gpu != g.static_set || how.is(How::STATICS_EVERY_DRAW)) {
            entries.add(0, how.static_words as usize, true, how.static_gpu);
            g.static_set = how.static_gpu;
            // (group 0 is the static group's now, and the program group is set again before a draw that has none)
            g.set &= if how.is(How::STATICS_ALL_AFTER) { 0 } else { !1 };
            program = true;
            self.done.is |= Done::STATIC_SET;
        }
        for (group, (own, slots)) in self.own.iter_mut().zip(&mut self.slots).enumerate() {
            let bit = 1 << group;
            if group == 1 && program {
                g.set &= !bit; // (a program set anew invalidates what the stages had loaded)
            }
            if own.is_empty() && g.set & bit != 0 {
                continue;
            }
            let [last, now] = slots;
            let (last, now) = if g.second & bit == 0 { (last, now) } else { (now, last) };
            let mut words = Words::new(now);
            g.left_out(&mut words, group, &self.wrote, how.is(How::ONE_PROGRAM));
            words.packets(own.written());
            let len = words.len();
            if len == 0 {
                continue;
            }
            let (Some(now), at) = (now.get(..len), self.done.used as usize) else {
                self.done.is |= Done::FULL;
                return false;
            };
            if g.set & bit != 0 && last.get(..g.words[group] as usize) == Some(now) {
                self.done.same += 1;
                continue;
            }
            let Some(room) = self.place.words.get_mut(at..at + len) else {
                self.done.is |= Done::FULL;
                return false;
            };
            room.copy_from_slice(now);
            g.second ^= bit;
            g.set |= bit;
            g.words[group] = len as u32;
            if group == 0 {
                g.static_set = 0; // (group 0 is the program group's now)
                program = true;
            }
            // (dirty where state is loaded: that runs again however the group was set before, as turnip's)
            entries.add(group, len, group <= 1 || how.is(How::ALL_DIRTY), self.place.gpu + 4 * at as u64);
            self.done.used += len.next_multiple_of(ALIGN) as u32;
            self.done.built[group] += 1;
            self.done.words[group] += len as u32;
            self.done.own[group] += own.len() as u32;
        }
        if entries.count != 0 {
            self.to.command_with(a6xx::CP_SET_DRAW_STATE, [], &entries.words[..entries.count], 0);
        }
        self.own.iter_mut().for_each(Words::clear);
        self.wrote = [0; PAGES];
        true
    }

    /// The registers of a packet, each to its group.
    fn write(&mut self, reg: u32, values: &[u32]) {
        let one_program = self.how.is(How::ONE_PROGRAM);
        let mut regs = (reg..).zip(values).peekable();
        let mut start = 0;
        while let Some((first, &value)) = regs.next() {
            let group = group_of(first, one_program);
            let mut count = 1;
            let mut all = self.groups.hold(&mut self.wrote, first, value);
            while let Some((reg, &value)) = regs.next_if(|&(reg, _)| group_of(reg, one_program) == group) {
                all &= self.groups.hold(&mut self.wrote, reg, value);
                count += 1;
            }
            let values = &values[start..start + count];
            self.own[group].registers_all(first, values);
            if !all {
                self.to.registers_all(first, values); // (held by nobody: in the stream, for every tile)
            }
            start += count;
        }
    }

    /// Where a load goes: the program's group, or the resources'.
    #[inline]
    fn loads(&mut self, opcode: u32, words: &[u32]) -> &mut Words<'a> {
        let program = registers::loads_code(opcode, words) && !self.how.is(How::ONE_PROGRAM);
        &mut self.own[usize::from(!program)]
    }

    /// Whether any other packet is to be written: what has to come before it is.
    #[inline]
    fn passes(&mut self, opcode: u32) -> bool {
        if self.done.is & Done::FULL != 0 || (matches!(opcode, a6xx::CP_DRAW_INDX_OFFSET | a6xx::CP_DRAW_INDIRECT_MULTI) && !self.set()) {
            return false;
        }
        if !registers::keeps(opcode) {
            self.groups.set = 0; // (every group is set again before the next draw)
            self.groups.static_set = 0;
            self.done.is |= Done::FORGOT;
        }
        true
    }

    #[inline]
    fn packet(&mut self, reg: u32, values: &[u32]) {
        self.done.packets += 1;
        if registers::any_of_program(reg, values) || !self.groups.held.holds(reg, values) {
            self.done.kept += 1;
            self.write(reg, values);
        }
    }

    /// The draw is written. State after it is held already, and set before the next one.
    fn done(self) -> Done {
        if self.done.is & Done::FULL == 0 {
            for (group, own) in self.own.iter().enumerate() {
                if !own.is_empty() {
                    self.groups.set &= !(1 << group);
                }
            }
        }
        self.done
    }
}

const fn is_load(opcode: u32) -> bool {
    matches!(opcode, a6xx::CP_LOAD_STATE6 | a6xx::CP_LOAD_STATE6_GEOM | a6xx::CP_LOAD_STATE6_FRAG)
}

impl Sink for Grouped<'_, '_> {
    #[inline]
    fn registers<const N: usize>(&mut self, reg: u32, values: [u32; N]) {
        self.packet(reg, &values);
    }

    fn registers_all(&mut self, reg: u32, values: &[u32]) {
        for (n, values) in (0u32..).zip(values.chunks(MAX_TYPE4_COUNT as usize)) {
            self.packet(reg + n * MAX_TYPE4_COUNT, values);
        }
    }

    #[inline]
    fn command<const N: usize>(&mut self, opcode: u32, words: [u32; N]) {
        if is_load(opcode) {
            self.loads(opcode, &words).command(opcode, words);
        } else if self.passes(opcode) {
            self.to.command(opcode, words);
        }
    }

    fn command_with<const N: usize>(&mut self, opcode: u32, words: [u32; N], data: &[u32], zeros: usize) {
        if is_load(opcode) {
            self.loads(opcode, &words).command_with(opcode, words, data, zeros);
        } else if self.passes(opcode) {
            self.to.command_with(opcode, words, data, zeros);
        }
    }
}

/// The packets of `from`, a draw, with its state in the groups, whose words go to `place`.
pub fn append(to: &mut Words, from: &[u32], groups: &mut Groups, slots: &mut [u32], place: Place, how: &How) -> Done {
    let mut w = Grouped::new(to, groups, slots, place, how);
    for p in Packets::new(from) {
        match p {
            Packet::Registers { reg, values } => w.packet(reg, values),
            Packet::Command { opcode, words, whole } if is_load(opcode) => w.loads(opcode, words).packets(whole),
            Packet::Command { opcode, whole, .. } => {
                if w.passes(opcode) {
                    w.to.packets(whole);
                } else {
                    break; // (no room)
                }
            }
        }
    }
    w.done()
}

/// The same for the packets of `d` that are its own ([`draw_packets::write_own`]), without the stream between.
pub fn append_draw(to: &mut Words, d: &Draw, groups: &mut Groups, slots: &mut [u32], place: Place, how: &How) -> Done {
    let mut w = Grouped::new(to, groups, slots, place, how);
    draw_packets::write_own(&mut w, d);
    w.done()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn every_register_is_in_one_group() {
        for one_program in [false, true] {
            for reg in 0..0x1_0000 {
                let (page, bit) = ((reg / PAGE as u32) as u16, 1 << (reg as usize % PAGE));
                let of: [bool; GROUPS] =
                    core::array::from_fn(|group| pages_of(group).iter().any(|r| r.contains(&page)) && of_group(page, group, one_program) & bit != 0);
                assert_eq!(of, core::array::from_fn(|group| group == group_of(reg, one_program)), "{reg:#x}");
            }
        }
    }
}
