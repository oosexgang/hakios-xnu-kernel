//! The packets every encoder writes the same way: a register, an event, a wait (`adreno/packets.hpp`).

use crate::a6xx::{self, Event};
use crate::pm4::{Sink, Words};

pub(crate) const fn lo(a: u64) -> u32 {
    a as u32
}
pub(crate) const fn hi(a: u64) -> u32 {
    (a >> 32) as u32
}
/// A corner, as the window's and the 2D engine's registers have it.
pub(crate) const fn xy(x: u32, y: u32) -> u32 {
    x & 0x3fff | (y << 16) & 0x3fff_0000
}
pub(crate) const fn when(on: bool, bits: u32) -> u32 {
    if on {
        bits
    } else {
        0
    }
}

/// What an encoder writes into any [`Sink`].
pub(crate) trait Common: Sink {
    fn reg(&mut self, reg: u32, value: u32) {
        self.registers(reg, [value]);
    }
    fn table(&mut self, table: &[(u32, u32)]) {
        for &(reg, value) in table {
            self.reg(reg, value);
        }
    }
    fn wait_for_idle(&mut self) {
        self.command(a6xx::CP_WAIT_FOR_IDLE, []);
    }
    fn event(&mut self, event: Event) {
        self.command(a6xx::CP_EVENT_WRITE, [event as u32]);
    }
    /// The event, and `value` written at `at` when it is done.
    fn event_value(&mut self, event: Event, at: u64, value: u32, timestamp: bool) {
        self.command(a6xx::CP_EVENT_WRITE, [event as u32 | when(timestamp, 1 << 30), lo(at), hi(at), value]);
    }
    fn wait_equal(&mut self, at: u64, value: u32) {
        self.command(a6xx::CP_WAIT_REG_MEM, [a6xx::WAIT_MEMORY_EQUAL, lo(at), hi(at), value, !0, a6xx::DELAY_CYCLES]);
    }
    fn wait_not_equal(&mut self, at: u64, value: u32) {
        self.command(a6xx::CP_WAIT_REG_MEM, [a6xx::WAIT_MEMORY_NOT_EQUAL, lo(at), hi(at), value, !0, a6xx::DELAY_CYCLES]);
    }
    fn wait_at_least(&mut self, at: u64, value: u32) {
        self.command(a6xx::CP_WAIT_MEM_GTE, [0, lo(at), hi(at), value]);
    }
}

impl<S: Sink> Common for S {}

impl Words<'_> {
    /// What `body` writes; where `conditional`, run only if the last `CP_REG_TEST` found its bit.
    pub(crate) fn behind(&mut self, conditional: bool, body: impl FnOnce(&mut Self)) {
        const PRED_TEST: u32 = 1 << 28;
        if conditional {
            self.command_around(a6xx::CP_COND_REG_EXEC, [PRED_TEST, 0], body);
        } else {
            body(self);
        }
    }
}
