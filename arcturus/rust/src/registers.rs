//! What each register written in a pass holds, so that a draw writes only what changed (`adreno/registers.hpp`). The memory
//! is C++'s, and both languages read it alike.

use crate::a6xx;
use crate::pm4::{Packet, Packets, Words};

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

/// The program part of `from`, a piece at a time.
fn program(from: Packets, mut each: impl FnMut(&[u32])) {
    for p in from {
        match p {
            Packet::Registers { reg, values } => {
                if may_be_of_program(reg, values) {
                    for (reg, &value) in (reg..).zip(values) {
                        if of_program(reg) {
                            each(&[reg, value]);
                        }
                    }
                }
            }
            Packet::Command { opcode, words, whole } => {
                if loads_code(opcode, words) {
                    each(whole);
                }
            }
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
        let (mut same, mut len) = (true, 0);
        program(from, |piece| {
            if let Some(last) = self.program.get_mut(len..len + piece.len()) {
                if last != piece {
                    last.copy_from_slice(piece);
                    same = false;
                }
            }
            len += piece.len();
        });
        same &= len != 0 && len == self.program_words as usize;
        self.program_words = if len <= PROGRAM { len as u32 } else { 0 };
        same
    }
}

/// The most words [`changed`] makes of so many: every other value of a packet changed, each behind a header of its own.
pub const fn most(words: usize) -> usize {
    1 + 2 * words
}

/// The packets of `from` without the register writes that change nothing, by what `held` says; and that kept up to date. A
/// draw of the last one's program writes none of it again. True: a packet that may change registers behind the stream's
/// back was among them, and `held` starts from there.
pub fn changed(w: &mut Words, from: &[u32], held: &mut Held) -> bool {
    // whether the program is the last draw's: looked at where its part begins, as most draws have none
    let mut same_program = None;
    let mut forgot = false;
    w.command(a6xx::CP_NOP, []);
    let mut rest = Packets::new(from);
    loop {
        let here = rest;
        let Some(p) = rest.next() else { break };
        match p {
            Packet::Registers { reg, values } => {
                let of_program = may_be_of_program(reg, values);
                if !of_program && held.holds(reg, values) {
                    continue;
                }
                let mut start = 0;
                for (k, &value) in values.iter().enumerate() {
                    let reg = reg + k as u32;
                    let mut leave = held.hold(reg, value);
                    if of_program && self::of_program(reg) {
                        let same = *same_program.get_or_insert_with(|| held.same_program(here));
                        if reg == a6xx::HLSQ_INVALIDATE_CMD {
                            leave = same; // (a command: written, it does something whatever it held)
                        }
                    }
                    if leave {
                        if k > start {
                            w.registers_all(reg - (k - start) as u32, &values[start..k]);
                        }
                        start = k + 1;
                    }
                }
                w.registers_all(reg + start as u32, &values[start..]);
            }
            Packet::Command { opcode, words, whole } => {
                if !keeps(opcode) {
                    held.forget();
                    forgot = true;
                    same_program = Some(false);
                }
                if !(loads_code(opcode, words) && *same_program.get_or_insert_with(|| held.same_program(here))) {
                    w.packets(whole);
                }
            }
        }
    }
    forgot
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
