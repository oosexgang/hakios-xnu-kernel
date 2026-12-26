//! The Adreno command processor's packets (PM4) as the A6xx reads them: headers written and read back, and a stream
//! cut into what one `CP_INDIRECT_BUFFER` takes. `adreno/pm4.hpp` says where the forms come from.
//!
//! [`Words`] writes packets for the encoders that are here; C++'s `Stream` for those that are not yet.

/// The most registers one type-4 packet writes: its count has 7 bits, and Mesa keeps it below 0x7f.
pub const MAX_TYPE4_COUNT: u32 = 0x7e;
/// The most words after a type-7 header: its count has 14 bits.
pub const MAX_TYPE7_COUNT: u32 = 0x3fff;
/// The most words of one indirect buffer: `IB_SIZE` has 20 bits, and a longer one's size is taken modulo 2^20.
pub const MAX_IB_WORDS: u32 = 0xf_ffff;

/// Odd parity of a field: the bit that makes its count of ones odd. The command processor stops on a wrong one.
pub const fn odd_parity(v: u32) -> u32 {
    (v.count_ones() & 1) ^ 1
}

/// The header "write `count` registers from `reg` on".
pub const fn type4(reg: u32, count: u32) -> u32 {
    4 << 28 | count | odd_parity(count) << 7 | (reg & 0x3_ffff) << 8 | odd_parity(reg) << 27
}

/// The header "run `opcode` with `count` words".
pub const fn type7(opcode: u32, count: u32) -> u32 {
    7 << 28 | count | odd_parity(count) << 15 | (opcode & 0x7f) << 16 | odd_parity(opcode) << 23
}

/// What a header says.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Header {
    /// Type 4: `count` words for the registers from `reg` on.
    Registers {
        /// the first register
        reg: u32,
        /// the words after the header
        count: u32,
    },
    /// Type 7: `opcode` with `count` words.
    Command {
        /// the packet's opcode
        opcode: u32,
        /// the words after the header
        count: u32,
    },
}

/// The header `word` is, or `None` where the command processor would stop: another type, or a wrong parity bit.
pub const fn decode(word: u32) -> Option<Header> {
    match word >> 28 {
        4 => {
            let (reg, count) = ((word >> 8) & 0x3_ffff, word & 0x7f);
            if (word >> 7) & 1 == odd_parity(count) && (word >> 27) & 1 == odd_parity(reg) {
                return Some(Header::Registers { reg, count });
            }
            None
        }
        7 => {
            let (opcode, count) = ((word >> 16) & 0x7f, word & 0x3fff);
            if (word >> 15) & 1 == odd_parity(count) && (word >> 23) & 1 == odd_parity(opcode) {
                return Some(Header::Command { opcode, count });
            }
            None
        }
        _ => None,
    }
}

/// The words after the header `word`, its parity not looked at: for a stream this driver wrote itself.
const fn own_count(word: u32) -> usize {
    match word >> 28 {
        4 => (word & 0x7f) as usize,
        7 => (word & 0x3fff) as usize,
        _ => 0,
    }
}

/// A packet of a stream this driver wrote.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Packet<'a> {
    /// Type 4.
    Registers {
        /// the first register
        reg: u32,
        /// what it and those after it are given
        values: &'a [u32],
    },
    /// Type 7.
    Command {
        /// the packet's opcode
        opcode: u32,
        /// the words after the header
        words: &'a [u32],
        /// and with it
        whole: &'a [u32],
    },
}

/// The packets of a stream this driver wrote itself, one after another: the parity is right by construction and not
/// looked at. One that is cut short is the last.
#[derive(Clone, Copy, Debug)]
pub struct Packets<'a>(&'a [u32]);

impl<'a> Packets<'a> {
    /// Those of `words`.
    pub fn new(words: &'a [u32]) -> Self {
        Packets(words)
    }
}

impl<'a> Iterator for Packets<'a> {
    type Item = Packet<'a>;
    #[inline]
    fn next(&mut self) -> Option<Packet<'a>> {
        let &header = self.0.first()?;
        let (whole, rest) = self.0.split_at_checked(1 + own_count(header))?;
        self.0 = rest;
        let words = &whole[1..];
        Some(match header >> 28 {
            4 => Packet::Registers { reg: header >> 8 & 0x3_ffff, values: words },
            _ => Packet::Command { opcode: header >> 16 & 0x7f, words, whole },
        })
    }
}

/// Where the run of whole packets that starts at `start` ends: at most `max` words on, or the end of `words`.
///
/// A packet longer than `max` is a run of its own, so that a walk by this always comes to the end. The driver has none:
/// a packet is at most `1 + MAX_TYPE7_COUNT` words, and `max` is [`MAX_IB_WORDS`].
pub fn run_end(words: &[u32], start: usize, max: usize) -> usize {
    let mut at = start;
    while let Some(&header) = words.get(at) {
        let next = at + 1 + own_count(header);
        if next - start > max && at != start {
            return at;
        }
        at = next;
    }
    words.len()
}

/// Where an encoder's packets go: memory ([`Words`]), or one that looks at them first.
pub trait Sink {
    /// `values` into the registers from `reg` on, at least one and no more than [`MAX_TYPE4_COUNT`].
    fn registers<const N: usize>(&mut self, reg: u32, values: [u32; N]);
    /// The same for as many `values` as there are: none is no packet, and more than one header can count are several, each
    /// from where the one before stopped.
    fn registers_all(&mut self, reg: u32, values: &[u32]);
    /// `opcode` with `words` after it.
    fn command<const N: usize>(&mut self, opcode: u32, words: [u32; N]);
    /// `opcode` with `words` and `data` after it, and `zeros` more words.
    fn command_with<const N: usize>(&mut self, opcode: u32, words: [u32; N], data: &[u32], zeros: usize);
}

impl Sink for Words<'_> {
    #[inline]
    fn registers<const N: usize>(&mut self, reg: u32, values: [u32; N]) {
        Words::registers(self, reg, values);
    }
    #[inline]
    fn registers_all(&mut self, reg: u32, values: &[u32]) {
        Words::registers_all(self, reg, values);
    }
    #[inline]
    fn command<const N: usize>(&mut self, opcode: u32, words: [u32; N]) {
        Words::command(self, opcode, words);
    }
    #[inline]
    fn command_with<const N: usize>(&mut self, opcode: u32, words: [u32; N], data: &[u32], zeros: usize) {
        Words::command_with(self, opcode, words, data, zeros);
    }
}

/// Packets written into memory of the caller's. What there is no room for is counted and not written, so that
/// [`Words::len`] past the end says it was too little.
#[derive(Debug)]
pub struct Words<'a> {
    to: &'a mut [u32],
    len: usize,
}

/// A packet of registers that may go on: [`Words::registers_on`].
#[derive(Debug, Default)]
pub struct Run {
    header: usize,
    reg: u32,
    count: u32,
}

impl<'a> Words<'a> {
    /// No packet yet.
    pub fn new(to: &'a mut [u32]) -> Self {
        Words { to, len: 0 }
    }
    /// The words of the packets so far.
    pub fn len(&self) -> usize {
        self.len
    }
    /// Whether there is none.
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }
    /// The words so far, or none where there was too little room.
    pub fn written(&self) -> &[u32] {
        self.to.get(..self.len).unwrap_or(&[])
    }
    /// None again.
    pub fn clear(&mut self) {
        self.len = 0;
    }
    /// The words there is still room for.
    pub fn room(&self) -> usize {
        self.to.len().saturating_sub(self.len)
    }
    fn packet<const N: usize>(&mut self, header: u32, words: [u32; N]) {
        if let Some([first, rest @ ..]) = self.to.get_mut(self.len..self.len + 1 + N) {
            *first = header;
            rest.copy_from_slice(&words);
        }
        self.len += 1 + N;
    }
    /// `values` into the registers from `reg` on.
    pub fn registers<const N: usize>(&mut self, reg: u32, values: [u32; N]) {
        const { assert!(N > 0 && N <= MAX_TYPE4_COUNT as usize) };
        self.packet(type4(reg, N as u32), values);
    }
    /// The same for as many `values` as there are: none is no packet, and more than one header can count are several, each
    /// from where the one before stopped.
    pub fn registers_all(&mut self, reg: u32, values: &[u32]) {
        for (n, values) in (0u32..).zip(values.chunks(MAX_TYPE4_COUNT as usize)) {
            let from = reg.wrapping_add(n * MAX_TYPE4_COUNT);
            self.append(&[type4(from, values.len() as u32)]);
            self.append(values);
        }
    }
    /// `values` into the registers from `reg` on, behind those of `run` where they go on from there.
    pub fn registers_on(&mut self, run: &mut Run, mut reg: u32, mut values: &[u32]) {
        while !values.is_empty() {
            if run.count == 0 || run.count == MAX_TYPE4_COUNT || run.reg + run.count != reg {
                *run = Run { header: self.len, reg, count: 0 };
                self.append(&[0]);
            }
            let (now, rest) = values.split_at(values.len().min((MAX_TYPE4_COUNT - run.count) as usize));
            self.append(now);
            run.count += now.len() as u32;
            reg += now.len() as u32;
            values = rest;
            if let Some(header) = self.to.get_mut(run.header) {
                *header = type4(run.reg, run.count);
            }
        }
    }
    /// `opcode` with `words` and `data` after it, and `zeros` more words.
    pub fn command_with<const N: usize>(&mut self, opcode: u32, words: [u32; N], data: &[u32], zeros: usize) {
        self.append(&[type7(opcode, (N + data.len() + zeros) as u32)]);
        self.append(&words);
        self.append(data);
        if let Some(rest) = self.to.get_mut(self.len..self.len + zeros) {
            rest.fill(0);
        }
        self.len += zeros;
    }
    /// `opcode` with `words`, the last of which is how many words `body` writes after it; nothing where it writes none.
    pub fn command_around<const N: usize>(&mut self, opcode: u32, words: [u32; N], body: impl FnOnce(&mut Self)) {
        let start = self.len;
        self.command(opcode, words);
        let first = self.len;
        body(self);
        if self.len == first {
            self.len = start;
        } else if let Some(count) = self.to.get_mut(first - 1) {
            *count = (self.len - first) as u32;
        }
    }
    /// `whole` packets as they are.
    pub fn packets(&mut self, whole: &[u32]) {
        self.append(whole);
    }
    fn append(&mut self, words: &[u32]) {
        if let Some(to) = self.to.get_mut(self.len..self.len + words.len()) {
            to.copy_from_slice(words);
        }
        self.len += words.len();
    }
    /// `opcode` with `words` after it.
    pub fn command<const N: usize>(&mut self, opcode: u32, words: [u32; N]) {
        const { assert!(N <= MAX_TYPE7_COUNT as usize) };
        self.packet(type7(opcode, N as u32), words);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn headers_are_mesas() {
        // (pm4_pkt4_hdr and pm4_pkt7_hdr of Mesa's freedreno_pm4.h, as tests/pm4_test.cpp has them)
        assert_eq!(odd_parity(0), 1);
        assert_eq!(odd_parity(1), 0);
        assert_eq!(odd_parity(3), 1);
        assert_eq!(odd_parity(0x8000_0000), 0);
        assert_eq!(type7(0x26, 0), 0x7026_8000);
        assert_eq!(type7(0x10, 0), 0x7010_8000);
    }

    #[test]
    fn a_header_reads_back_and_a_turned_bit_does_not() {
        for reg in (0..0x4_0000).step_by(37) {
            for count in [0, 1, 2, 3, 0x40, MAX_TYPE4_COUNT] {
                assert_eq!(decode(type4(reg, count)), Some(Header::Registers { reg, count }));
            }
        }
        for opcode in 0..0x80 {
            for count in [0, 1, 2, 3, 0x2000, MAX_TYPE7_COUNT] {
                let word = type7(opcode, count);
                assert_eq!(decode(word), Some(Header::Command { opcode, count }));
                // (bits 14 and 24 to 27 are in no field, and no parity covers them)
                for bit in (0..14).chain(15..24) {
                    assert_eq!(decode(word ^ 1 << bit), None, "bit {bit} of {word:#x}");
                }
            }
        }
        assert_eq!(decode(0), None);
    }

    #[test]
    fn a_packet_without_room_is_counted_and_not_written() {
        let mut memory = [9; 5];
        let mut w = Words::new(&mut memory);
        w.registers(0x8c17, [1, 2]);
        assert_eq!((w.len(), w.room()), (3, 2));
        w.command(0x26, [3, 4]);
        assert_eq!((w.len(), w.room()), (6, 0));
        assert_eq!(memory, [type4(0x8c17, 2), 1, 2, 9, 9]);
    }

    #[test]
    fn runs_end_between_packets() {
        let mut words = Vec::new();
        for n in 0..200u32 {
            words.push(type7(0x10, n % 7));
            words.extend(core::iter::repeat_n(0, (n % 7) as usize));
        }
        for max in 1..60 {
            let mut start = 0;
            while start < words.len() {
                let end = run_end(&words, start, max);
                assert!(end > start);
                assert!(end - start <= max || end - start == 1 + own_count(words[start]));
                assert!(end == words.len() || decode(words[end]).is_some());
                start = end;
            }
        }
        assert_eq!(run_end(&[], 0, 8), 0);
        // (a last packet that says more words than there are ends with the stream)
        assert_eq!(run_end(&[type7(0x10, 9), 0], 0, 100), 2);
    }
}
