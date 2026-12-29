//! What each register written in a pass holds, so that a draw writes only what changed (`adreno/registers.hpp`). The memory
//! is C++'s, and both languages read it alike.

use crate::a6xx;
use crate::draw_packets::{self, Draw};
use crate::pm4::{type7, Packet, Packets, Sink, Words, MAX_TYPE4_COUNT};

/// The registers of a page: [`Held`] keeps them a page at a time.
pub const PAGE: usize = 64;
/// The pages there is room for; a draw writes registers of some 50.
pub const PAGES: usize = 96;
/// The registers that can be held.
const REGISTERS: usize = 0x1_0000;
/// The longest program part that is remembered.
const PROGRAM: usize = 256;

/// What the registers hold (registers.hpp: `Held`).
#[repr(C)]
#[derive(Debug)]
pub struct Held {
    /// for each page of registers its place among the pages here plus one, 0 for none
    page: [u8; REGISTERS / PAGE],
    pages: u32,
    /// how many words of `program` there are
    program_words: u32,
    /// a bit for each register that has been written
    written: [u64; PAGES],
    value: [[u32; PAGE]; PAGES],
    /// the program part of the last draw: each register and its value, each load
    program: [u32; PROGRAM],
}

/// Whether `reg` is part of a draw's program: the stages' configuration and where their code is.
pub const fn of_program(reg: u32) -> bool {
    matches!(
        reg,
        a6xx::HLSQ_INVALIDATE_CMD
            | a6xx::SP_VS_CONFIG
            | a6xx::HLSQ_VS_CNTL
            | a6xx::SP_HS_CONFIG
            | a6xx::HLSQ_HS_CNTL
            | a6xx::SP_DS_CONFIG
            | a6xx::HLSQ_DS_CNTL
            | a6xx::SP_GS_CONFIG
            | a6xx::HLSQ_GS_CNTL
            | a6xx::SP_FS_CONFIG
            | a6xx::HLSQ_FS_CNTL
            | a6xx::SP_VS_CTRL_REG0
            | a6xx::SP_VS_INSTRLEN
            | a6xx::SP_VS_PVT_MEM_HW_STACK_OFFSET
            | a6xx::SP_FS_CTRL_REG0
            | a6xx::SP_FS_INSTRLEN
            | a6xx::SP_FS_PVT_MEM_HW_STACK_OFFSET
    ) || reg.wrapping_sub(a6xx::SP_VS_OBJ_FIRST_EXEC_OFFSET) < 7
        || reg.wrapping_sub(a6xx::SP_FS_OBJ_FIRST_EXEC_OFFSET) < 7
}
/// Those of a page, a bit for each.
pub const fn program_of_page(page: u32) -> u64 {
    const FIRST: u32 = a6xx::SP_VS_CTRL_REG0 / PAGE as u32;
    const ALL: [u64; 80] = {
        let mut all = [0; 80];
        let mut reg = *PROGRAM_REGISTERS.start();
        while reg <= *PROGRAM_REGISTERS.end() {
            if of_program(reg) {
                all[(reg / PAGE as u32 - FIRST) as usize] |= 1 << (reg % PAGE as u32);
            }
            reg += 1;
        }
        all
    };
    let at = page.wrapping_sub(FIRST) as usize;
    if at < ALL.len() {
        ALL[at]
    } else {
        0
    }
}

/// Whether any of the registers from `reg` on, one for each of `values`, is.
pub fn any_of_program(reg: u32, values: &[u32]) -> bool {
    may_be_of_program(reg, values) && (reg..).zip(values).any(|(reg, _)| of_program(reg))
}

/// All of them are among these.
const PROGRAM_REGISTERS: core::ops::RangeInclusive<u32> = a6xx::SP_VS_CTRL_REG0..=a6xx::HLSQ_FS_CNTL;

/// Whether there can be one among those a packet writes.
fn may_be_of_program(reg: u32, values: &[u32]) -> bool {
    reg <= *PROGRAM_REGISTERS.end() && reg + values.len() as u32 > *PROGRAM_REGISTERS.start()
}

/// Whether a packet loads a stage's code.
pub fn loads_code(opcode: u32, words: &[u32]) -> bool {
    const SHADER: u32 = 0;
    const VERTEX_CODE: u32 = 8;
    const PIXEL_CODE: u32 = 12;
    matches!(opcode, a6xx::CP_LOAD_STATE6 | a6xx::CP_LOAD_STATE6_GEOM | a6xx::CP_LOAD_STATE6_FRAG)
        && words.first().is_some_and(|w| w >> 14 & 3 == SHADER && matches!(w >> 18 & 0xf, VERTEX_CODE | PIXEL_CODE))
}

/// Whether the registers hold after `opcode` what they held before it: a wait, a load, a draw, an event, a marker.
pub const fn keeps(opcode: u32) -> bool {
    matches!(
        opcode,
        a6xx::CP_NOP
            | a6xx::CP_WAIT_MEM_GTE
            | a6xx::CP_SKIP_IB2_ENABLE_GLOBAL
            | a6xx::CP_WAIT_FOR_IDLE
            | a6xx::CP_LOAD_STATE6_GEOM
            | a6xx::CP_LOAD_STATE6_FRAG
            | a6xx::CP_LOAD_STATE6
            | a6xx::CP_DRAW_INDX_OFFSET
            | a6xx::CP_DRAW_INDIRECT_MULTI
            | a6xx::CP_WAIT_REG_MEM
            | a6xx::CP_EVENT_WRITE
            | a6xx::CP_SET_MODE
            | a6xx::CP_SET_VISIBILITY_OVERRIDE
            | a6xx::CP_SET_MARKER
            | a6xx::CP_REG_TO_MEM
            | a6xx::CP_MEMCPY
            | a6xx::CP_WAIT_MEM_WRITES
            | a6xx::CP_WAIT_FOR_ME
    )
}

/// A draw's program part, compared with the last draw's as it comes, and remembered in its place.
struct Program<'a> {
    held: &'a mut Held,
    len: usize,
    same: bool,
}

impl<'a> Program<'a> {
    fn new(held: &'a mut Held) -> Self {
        Program { held, len: 0, same: true }
    }

    fn piece(&mut self, piece: &[u32]) {
        if let Some(last) = self.held.program.get_mut(self.len..self.len + piece.len()) {
            if last != piece {
                last.copy_from_slice(piece);
                self.same = false;
            }
        }
        self.len += piece.len();
    }

    /// Whether it was the last draw's, which is not nothing.
    fn same(self) -> bool {
        let same = self.same && self.len != 0 && self.len == self.held.program_words as usize;
        self.held.program_words = if self.len <= PROGRAM { self.len as u32 } else { 0 };
        same
    }
}

impl Sink for Program<'_> {
    fn registers<const N: usize>(&mut self, reg: u32, values: [u32; N]) {
        self.registers_all(reg, &values);
    }

    fn registers_all(&mut self, reg: u32, values: &[u32]) {
        if may_be_of_program(reg, values) {
            for (reg, &value) in (reg..).zip(values) {
                if of_program(reg) {
                    self.piece(&[reg, value]);
                }
            }
        }
    }

    fn command<const N: usize>(&mut self, opcode: u32, words: [u32; N]) {
        self.command_with(opcode, words, &[], 0);
    }

    fn command_with<const N: usize>(&mut self, opcode: u32, words: [u32; N], data: &[u32], zeros: usize) {
        if loads_code(opcode, &words) {
            self.piece(&[type7(opcode, (N + data.len() + zeros) as u32)]);
            self.piece(&words);
            self.piece(data);
            (0..zeros).for_each(|_| self.piece(&[0]));
        }
    }
}

impl Held {
    /// Nothing is known any more.
    fn forget(&mut self) {
        self.page.fill(0);
        self.pages = 0;
        self.program_words = 0;
    }

    /// How many pages there are.
    pub const fn pages(&self) -> usize {
        self.pages as usize
    }

    /// The place of a register's page, which is there from now on if there is room for it.
    #[inline]
    pub fn place(&mut self, reg: u32) -> Option<usize> {
        let place = self.page.get_mut(reg as usize / PAGE)?;
        if *place == 0 {
            *self.written.get_mut(self.pages as usize)? = 0;
            self.pages += 1;
            *place = self.pages as u8;
        }
        Some(usize::from(*place) - 1)
    }

    /// `value` into `reg`, whose page is at `place`; whether it is the first.
    #[inline]
    pub fn put(&mut self, place: usize, reg: u32, value: u32) -> bool {
        let at = reg as usize % PAGE;
        let first = self.written[place] >> at & 1 == 0;
        self.written[place] |= 1 << at;
        self.value[place][at] = value;
        first
    }

    /// A page by its number: its place, a bit for each register that is held, and the values.
    pub fn page(&self, page: u32) -> Option<(usize, u64, &[u32; PAGE])> {
        let place = usize::from(*self.page.get(page as usize)?).checked_sub(1)?;
        Some((place, *self.written.get(place)?, self.value.get(place)?))
    }

    /// Whether `reg` held `value`; it holds it from now on. A register there is no page for is held by nobody.
    #[inline]
    fn hold(&mut self, reg: u32, value: u32) -> bool {
        let at = reg as usize % PAGE;
        let Some(place) = self.place(reg) else { return false };
        let (Some(written), Some(values)) = (self.written.get_mut(place), self.value.get_mut(place)) else { return false };
        if *written >> at & 1 != 0 && values[at] == value {
            return true; // (nothing stored: most registers come here, and each would wait for the store before it)
        }
        *written |= 1 << at;
        values[at] = value;
        false
    }

    /// Whether the registers from `reg` on hold `values` already.
    #[inline]
    pub fn holds(&self, reg: u32, values: &[u32]) -> bool {
        let (page, at) = (reg as usize / PAGE, reg as usize % PAGE);
        let place = usize::from(self.page.get(page).copied().unwrap_or(0)).wrapping_sub(1);
        let (Some(written), Some(value)) = (self.written.get(place), self.value.get(place)) else { return false };
        let Some(value) = value.get(at..at + values.len()) else { return self.pages_hold(reg, values) };
        let all = value.iter().zip(values).all(|(held, new)| held == new);
        all && (!written >> at).trailing_zeros() as usize >= values.len()
    }

    /// [`Held::holds`] of what lies across pages.
    #[cold]
    fn pages_hold(&self, mut reg: u32, mut values: &[u32]) -> bool {
        while !values.is_empty() {
            let (here, rest) = values.split_at(values.len().min(PAGE - reg as usize % PAGE));
            if !self.holds(reg, here) {
                return false;
            }
            reg += here.len() as u32;
            values = rest;
        }
        true
    }

    /// Whether the program part of `from` is the last one's, which is not nothing. If not, it is from now on.
    fn same_program(&mut self, from: Packets) -> bool {
        let mut program = Program::new(self);
        for p in from {
            match p {
                Packet::Registers { reg, values } => program.registers_all(reg, values),
                Packet::Command { opcode, words, whole } if loads_code(opcode, words) => program.piece(whole),
                Packet::Command { .. } => {}
            }
        }
        program.same()
    }
}

/// The most words [`changed`] makes of so many: every other value of a packet changed, each behind a header of its own.
pub const fn most(words: usize) -> usize {
    1 + 2 * words
}

/// Packets on their way to `to` without the register writes that change nothing, by what `held` says; and that kept up to
/// date. A draw of the last one's program writes none of it again.
struct Changed<'a, 'w> {
    to: &'a mut Words<'w>,
    held: &'a mut Held,
    /// whether the program is the last draw's, before the first word of its part comes
    same_program: bool,
    /// a packet that may change registers behind the stream's back was among them, and `held` starts from there
    forgot: bool,
}

impl Changed<'_, '_> {
    /// The registers of a packet, one or more of which may be new.
    fn write(&mut self, reg: u32, values: &[u32]) {
        let mut start = 0;
        for (k, &value) in values.iter().enumerate() {
            let reg = reg + k as u32;
            let mut leave = self.held.hold(reg, value);
            if reg == a6xx::HLSQ_INVALIDATE_CMD {
                leave = self.same_program; // (a command: written, it does something whatever it held)
            }
            if leave {
                if k > start {
                    self.to.registers_all(reg - (k - start) as u32, &values[start..k]);
                }
                start = k + 1;
            }
        }
        self.to.registers_all(reg + start as u32, &values[start..]);
    }

    /// Whether the packet is to be written, `words` its first ones.
    #[inline]
    fn passes(&mut self, opcode: u32, words: &[u32]) -> bool {
        if !keeps(opcode) {
            self.held.forget();
            self.forgot = true;
            self.same_program = false;
        }
        !(self.same_program && loads_code(opcode, words))
    }
}

impl Sink for Changed<'_, '_> {
    #[inline]
    fn registers<const N: usize>(&mut self, reg: u32, values: [u32; N]) {
        if may_be_of_program(reg, &values) || !self.held.holds(reg, &values) {
            self.write(reg, &values);
        }
    }

    fn registers_all(&mut self, reg: u32, values: &[u32]) {
        for (n, values) in (0u32..).zip(values.chunks(MAX_TYPE4_COUNT as usize)) {
            let reg = reg + n * MAX_TYPE4_COUNT;
            if may_be_of_program(reg, values) || !self.held.holds(reg, values) {
                self.write(reg, values);
            }
        }
    }

    #[inline]
    fn command<const N: usize>(&mut self, opcode: u32, words: [u32; N]) {
        if self.passes(opcode, &words) {
            self.to.command(opcode, words);
        }
    }

    fn command_with<const N: usize>(&mut self, opcode: u32, words: [u32; N], data: &[u32], zeros: usize) {
        if self.passes(opcode, &words) {
            self.to.command_with(opcode, words, data, zeros);
        }
    }
}

/// The packets of `from` as [`Changed`] leaves them. True: `held` was forgotten on the way.
pub fn changed(to: &mut Words, from: &[u32], held: &mut Held) -> bool {
    to.command(a6xx::CP_NOP, []);
    let mut w = Changed { to, held, same_program: false, forgot: false };
    // whether the program is the last draw's is looked at where its part begins, as most draws have none
    let mut seen = false;
    let mut rest = Packets::new(from);
    loop {
        let here = rest;
        let Some(p) = rest.next() else { break };
        if !seen {
            seen = match p {
                Packet::Registers { reg, values } => any_of_program(reg, values),
                Packet::Command { opcode, words, .. } => loads_code(opcode, words) || !keeps(opcode),
            };
            if seen && !matches!(p, Packet::Command { opcode, .. } if !keeps(opcode)) {
                w.same_program = w.held.same_program(here);
            }
        }
        match p {
            Packet::Registers { reg, values } => w.registers_all(reg, values),
            Packet::Command { opcode, words, whole } => {
                if w.passes(opcode, words) {
                    w.to.packets(whole);
                }
            }
        }
    }
    w.forgot
}

/// The packets of `d` that are its own ([`draw_packets::write_own`]), as [`changed`] would leave them: without the stream
/// between.
pub fn changed_draw(to: &mut Words, d: &Draw, held: &mut Held) -> bool {
    to.command(a6xx::CP_NOP, []);
    let mut program = Program::new(held);
    draw_packets::write_program(&mut program, d);
    let same_program = program.len != 0 && program.same();
    let mut w = Changed { to, held, same_program, forgot: false };
    draw_packets::write_own(&mut w, d);
    w.forgot
}

#[cfg(test)]
mod tests {
    use super::*;

    fn empty() -> Held {
        Held { page: [0; REGISTERS / PAGE], pages: 0, program_words: 0, written: [0; PAGES], value: [[0; PAGE]; PAGES], program: [0; PROGRAM] }
    }

    fn after<const N: usize>(held: &mut Held, write: impl Fn(&mut Words)) -> [u32; N] {
        let (mut from, mut to) = ([0; 64], [0; 128]);
        let mut w = Words::new(&mut from);
        write(&mut w);
        let len = w.len();
        let mut w = Words::new(&mut to);
        changed(&mut w, &from[..len], held);
        assert_eq!(w.len(), N + 1);
        to[1..=N].try_into().unwrap()
    }

    #[test]
    fn only_what_changed_is_written() {
        let mut held = empty();
        let all = after::<5>(&mut held, |w| w.registers(0x8010, [1, 2, 3, 4]));
        assert_eq!(all[1..], [1, 2, 3, 4]);
        after::<0>(&mut held, |w| w.registers(0x8010, [1, 2, 3, 4]));
        let two = after::<4>(&mut held, |w| w.registers(0x8010, [9, 2, 8, 4]));
        assert_eq!(two, [crate::pm4::type4(0x8010, 1), 9, crate::pm4::type4(0x8012, 1), 8]);
        // a packet nobody knows: everything again
        after::<2>(&mut held, |w| w.command(a6xx::CP_BLIT, [3]));
        after::<5>(&mut held, |w| w.registers(0x8010, [9, 2, 8, 4]));
    }

    #[test]
    fn registers_without_a_page_are_always_written() {
        let mut held = empty();
        for reg in (0..(PAGES + 8) as u32).map(|p| p * PAGE as u32) {
            assert!(!held.hold(reg, 7));
            assert_eq!(held.hold(reg, 7), reg < (PAGES * PAGE) as u32);
        }
        assert!(!held.hold(0x2_0000, 7) && !held.hold(0x2_0000, 7));
    }

    #[test]
    fn a_program_is_loaded_once() {
        let mut held = empty();
        let draw = |w: &mut Words| {
            w.registers(a6xx::HLSQ_INVALIDATE_CMD, [0x9f]);
            w.registers(a6xx::SP_VS_CTRL_REG0, [1]);
            w.command(a6xx::CP_LOAD_STATE6_GEOM, [8 << 18 | 2 << 16 | 1 << 22, 0, 0]);
        };
        after::<8>(&mut held, draw);
        after::<0>(&mut held, draw);
        after::<4>(&mut held, |w| {
            w.registers(a6xx::HLSQ_INVALIDATE_CMD, [0x9f]);
            w.registers(a6xx::SP_VS_CTRL_REG0, [2]);
        });
        after::<8>(&mut held, draw);
    }
}
