//! The Adreno command processor's packets (PM4) as the A6xx reads them: headers written and read back, and a stream
//! cut into what one `CP_INDIRECT_BUFFER` takes. `include/arcturus-engine/pm4.hpp` says where the forms come from.
//!
//! The C++ `Stream` still writes the packets: a draw is some two hundred of them, and a call from C++ into here for
//! each would cost more than the packet. It moves with the encoders that use it.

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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn headers_are_mesas() {
        // (pm4_pkt4_hdr and pm4_pkt7_hdr of Mesa's freedreno_pm4.h, as validation/pm4_test.cpp has them)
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
