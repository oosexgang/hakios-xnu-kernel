//! PVRTC1 to RGBA8, to the bit what an Apple GPU reads out of the same blocks. `src/pvrtc.cpp` says how that is known.
//!
//! The blocks come from any program, and a size that is no power of two has them where no encoder puts any: one that is
//! past what was given is refused before a texel is written.

const BLOCK_H: i32 = 4;

/// A block's place in PVRTC1's order: the bits of its x and y interleaved, y's lower, for as many bits as the smaller of the
/// two counts has; the larger coordinate's remaining bits above them.
fn twiddle(x: u32, y: u32, (wb, hb): (u32, u32)) -> usize {
    let bits = wb.min(hb).next_power_of_two().trailing_zeros();
    let mut at = 0;
    for bit in 0..bits {
        at |= (y >> bit & 1) << (2 * bit) | (x >> bit & 1) << (2 * bit + 1);
    }
    (at | ((if wb > hb { x } else { y }) >> bits) << (2 * bits)) as usize
}

/// Two colours, each red, green, blue and alpha.
#[derive(Clone, Copy)]
struct Pair {
    a: [i32; 4],
    b: [i32; 4],
}

impl Pair {
    /// Colour A (the word's low half) and B (its high half), as 5-bit red, green, blue and 4-bit alpha: an opaque colour
    /// (the top bit set) is RGB 554 for A, 555 for B; a translucent one ARGB 3443 for A, 3444 for B, widened the same way.
    fn of(c: u32) -> Pair {
        let bits = |from: u32, mask: u32| (c >> from & mask) as i32;
        let a = if c & 0x8000 != 0 {
            [bits(10, 0x1f), bits(5, 0x1f), bits(0, 0x1e) | bits(4, 1), 0xf]
        } else {
            [bits(7, 0x1e) | bits(11, 1), bits(3, 0x1e) | bits(7, 1), (c << 1 & 0x1c) as i32 | bits(2, 3), bits(11, 0xe)]
        };
        let b = if c & 0x8000_0000 != 0 {
            [bits(26, 0x1f), bits(21, 0x1f), bits(16, 0x1f), 0xf]
        } else {
            [bits(23, 0x1e) | bits(27, 1), bits(19, 0x1e) | bits(23, 1), bits(15, 0x1e) | bits(19, 1), bits(27, 0xe)]
        };
        Pair { a, b }
    }

    /// `self` with the weight `n` and `other` with `m`.
    fn mix(self, n: i32, other: Pair, m: i32) -> Pair {
        let each = |p: [i32; 4], q: [i32; 4]| core::array::from_fn(|c| p[c] * n + q[c] * m);
        Pair { a: each(self.a, other.a), b: each(self.b, other.b) }
    }
}

/// A level's blocks, which wrap at its edges.
struct Level<'a> {
    blocks: &'a [[u8; 8]],
    /// a block's texels across: 4, or 8 at 2 bits a texel
    bw: i32,
    /// the blocks the level's texels lie in
    across: i32,
    down: i32,
    /// the blocks it is stored as: never fewer than two either way
    stored_as: (u32, u32),
}

impl<'a> Level<'a> {
    fn new(blocks: &'a [[u8; 8]], w: u32, h: u32, bpp: u32) -> Level<'a> {
        let bw = if bpp == 2 { 8 } else { 4 };
        let (across, down) = (w.div_ceil(bw), h.div_ceil(BLOCK_H as u32));
        Level { blocks, bw: bw as i32, across: across as i32, down: down as i32, stored_as: (across.max(2), down.max(2)) }
    }

    /// Block (`x`, `y`)'s two words, its modulation and its colours; each from -1 to one past the last.
    fn block(&self, x: i32, y: i32) -> (u32, u32) {
        let wrapped = |v: i32, n: i32| {
            (if v < 0 {
                n - 1
            } else if v == n {
                0
            } else {
                v
            }) as u32
        };
        let both = u64::from_le_bytes(self.blocks[twiddle(wrapped(x, self.across), wrapped(y, self.down), self.stored_as)]);
        (both as u32, (both >> 32) as u32)
    }

    /// How much of B texel (`x`, `y`) has, in eighths, in a block of 2 bits a texel: one bit says 0 or 8 (its colours' bit 0
    /// clear); else every other texel, as on a chessboard, has two bits at its own place and the next. `None`: one between.
    fn stored(&self, x: i32, y: i32) -> Option<i32> {
        let (m, colours) = self.block(x >> 3, y >> 2);
        let i = ((y & 3) * 8 + (x & 7)) as u32;
        if colours & 1 == 0 {
            return Some(if m >> i & 1 != 0 { 8 } else { 0 });
        }
        if (x ^ y) & 1 != 0 {
            return None;
        }
        let v = m >> (i & !1) & 3;
        // two of the stored have given their low bit away -- the first, to say that the block goes one way (`between`), and
        // then the one in the middle, to say which -- and have their high bit twice
        let v = if i == 0 || (i == 20 && m & 1 != 0) { v & 2 | v >> 1 } else { v };
        Some([0, 3, 5, 8][v as usize])
    }

    /// The same for a texel that has none of its own: the mean of its neighbours', which all have.
    fn between(&self, x: i32, y: i32) -> i32 {
        let (m, _) = self.block(x >> 3, y >> 2);
        let at = |x, y| self.stored(x, y).unwrap_or(0);
        let beside = || at(x - 1, y) + at(x + 1, y);
        let over = || at(x, y - 1) + at(x, y + 1);
        match (m & 1 != 0, m >> 20 & 1 != 0) {
            (false, _) => (beside() + over() + 2) / 4,
            (true, false) => (beside() + 1) / 2,
            (true, true) => (over() + 1) / 2,
        }
    }
}

/// How many blocks from the first a `w` x `h` level reaches; `bpp` is 2, or else 4.
pub fn blocks_reached(w: u32, h: u32, bpp: u32) -> usize {
    if w == 0 || h == 0 {
        return 0;
    }
    // (the order rises with either coordinate, so the last of both is the furthest)
    let (wb, hb) = Level::new(&[], w, h, bpp).stored_as;
    twiddle(wb - 1, hb - 1, (wb, hb)) + 1
}

/// `blocks` as the `w` x `h` texels of `rgba`, row after row. False, and nothing written, where either is too short.
///
/// Each texel's two colours are its four nearest blocks' A and B, weighted by where it lies between their centres, and its
/// own block says how much of each: at 4 bits a texel 0, 3, 5 or 8 eighths of B, or, in a block whose colours' bit 0 is set
/// (punch-through), 0, 4, 4 with no alpha, or 8.
pub fn decode(blocks: &[[u8; 8]], w: u32, h: u32, bpp: u32, rgba: &mut [[u8; 4]]) -> bool {
    if w > 1 << 24 || h > 1 << 24 || blocks.len() < blocks_reached(w, h, bpp) || (rgba.len() as u64) < u64::from(w) * u64::from(h) {
        return false;
    }
    if w == 0 {
        return true;
    }
    let level = Level::new(blocks, w, h, bpp);
    let bw = level.bw;
    // (the weights add up to 16, and to 32 at 2 bits: 5 bits and then 4 widened to 8 out of that many parts)
    let more = i32::from(bw == 8);
    let widened = |c: usize, v: i32| if c < 3 { (v >> (6 + more)) + (v >> (1 + more)) } else { (v >> (4 + more)) + (v >> more) };
    for (y, row) in (0..h as i32).zip(rgba.chunks_exact_mut(w as usize)) {
        let (by, down) = ((y - BLOCK_H / 2).div_euclid(BLOCK_H), (y - BLOCK_H / 2).rem_euclid(BLOCK_H));
        // the colours on the line through the centres of the blocks in a column, at this row
        let column = |bx: i32| Pair::of(level.block(bx, by).1).mix(BLOCK_H - down, Pair::of(level.block(bx, by + 1).1), down);
        let mut bx = -1;
        let (mut left, mut right) = (column(bx), column(bx + 1));
        for (x, out) in (0i32..).zip(row) {
            if x - bw / 2 == (bx + 1) * bw {
                bx += 1;
                (left, right) = (right, column(bx + 1));
            }
            let along = x - bw / 2 - bx * bw;
            let p = left.mix(bw - along, right, along);
            let (eighths, clear) = if bpp == 2 {
                (level.stored(x, y).unwrap_or_else(|| level.between(x, y)), false)
            } else {
                let (m, colours) = level.block(x >> 2, y >> 2);
                match (m >> (2 * ((y & 3) * 4 + (x & 3))) & 3, colours & 1 != 0) {
                    (0, _) => (0, false),
                    (1, false) => (3, false),
                    (2, false) => (5, false),
                    (1, true) => (4, false),
                    (2, true) => (4, true),
                    _ => (8, false),
                }
            };
            *out = core::array::from_fn(|c| ((widened(c, p.a[c]) * (8 - eighths) + widened(c, p.b[c]) * eighths) / 8) as u8);
            if clear {
                out[3] = 0;
            }
        }
    }
    true
}

#[cfg(test)]
mod tests {
    use super::*;

    /// validation/pvrtc_blocks.hpp's, and the sums an M1 Pro's GPU gave them (validation/metal/pvrtc.mm --sums)
    #[test]
    fn what_an_apple_gpu_reads() {
        for (bpp, count, sum) in [(4u32, 256, 0xa255_1596_b996_01acu64), (2, 128, 0xc44a_28cd_1cff_329c)] {
            let mut x = 0x9e37_79b9_7f4a_7c15u64 + u64::from(bpp);
            let mut byte = || {
                x ^= x << 13;
                x ^= x >> 7;
                x ^= x << 17;
                (x >> 24) as u8
            };
            let blocks: Vec<[u8; 8]> = (0..count).map(|_| core::array::from_fn(|_| byte())).collect();
            let mut rgba = vec![[0; 4]; 64 * 64];
            assert!(decode(&blocks, 64, 64, bpp, &mut rgba));
            let got = rgba.as_flattened().iter().fold(0xcbf2_9ce4_8422_2325u64, |h, &b| (h ^ u64::from(b)).wrapping_mul(0x100_0000_01b3));
            assert_eq!(got, sum, "{bpp} bits a texel");
        }
    }

    #[test]
    fn every_size_reads_the_blocks_it_says_and_no_more() {
        for bpp in [2, 4] {
            for w in (1..40).chain([64, 100]) {
                for h in (1..40).chain([64, 100]) {
                    let n = blocks_reached(w, h, bpp);
                    // (one read past them would end the test)
                    let blocks = vec![[0xff; 8]; n];
                    let mut rgba = vec![[0; 4]; (w * h) as usize];
                    assert!(decode(&blocks, w, h, bpp, &mut rgba));
                    assert!(!decode(&blocks[1..], w, h, bpp, &mut rgba));
                    assert!(!decode(&blocks, w, h, bpp, &mut rgba[1..]));
                }
            }
            assert!(decode(&[], 0, 5, bpp, &mut []) && decode(&[], 5, 0, bpp, &mut []));
            assert!(!decode(&[], u32::MAX, u32::MAX, bpp, &mut []));
        }
        assert_eq!(blocks_reached(64, 64, 4), 256);
        assert_eq!(blocks_reached(1, 1, 4), 4);
    }
}
