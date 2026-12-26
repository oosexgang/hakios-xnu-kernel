//! Apple's LZFSE, decoding: the pieces of an encrypted archive are compressed with it. Written from the format: blocks,
//! each with a magic; "bvx2" is matches and literals under finite-state entropy codes read backwards, "bvxn" is LZVN.

type Result<T> = std::result::Result<T, &'static str>;
const SHORT: &str = "LZFSE: the data ends too soon";
const WRONG: &str = "LZFSE: the data is damaged";

const L_EXTRA: [u8; 20] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 5, 8];
const M_EXTRA: [u8; 20] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 5, 8, 11];
const L_STATES: usize = 64;
const M_STATES: usize = 64;
const D_STATES: usize = 256;
const LITERAL_STATES: usize = 1024;

fn u32_at(b: &[u8], at: usize) -> Result<u32> {
    Ok(u32::from_le_bytes(b.get(at..at + 4).ok_or(SHORT)?.try_into().unwrap()))
}
fn u64_at(b: &[u8], at: usize) -> Result<u64> {
    Ok(u64::from_le_bytes(b.get(at..at + 8).ok_or(SHORT)?.try_into().unwrap()))
}

/// The whole of `src` into `dst`, which must be exactly as long as what it holds.
pub fn decode(src: &[u8], dst: &mut [u8]) -> Result<()> {
    let (mut at, mut out) = (0, 0);
    loop {
        match &u32_at(src, at)?.to_le_bytes() {
            b"bvx$" => return if out == dst.len() { Ok(()) } else { Err(WRONG) },
            b"bvx-" => {
                let n = u32_at(src, at + 4)? as usize;
                let from = src.get(at + 8..at + 8 + n).ok_or(SHORT)?;
                dst.get_mut(out..out + n).ok_or(WRONG)?.copy_from_slice(from);
                at += 8 + n;
                out += n;
            }
            b"bvxn" => {
                let (raw, packed) = (u32_at(src, at + 4)? as usize, u32_at(src, at + 8)? as usize);
                let end = out.checked_add(raw).filter(|e| *e <= dst.len()).ok_or(WRONG)?;
                lzvn(src.get(at + 12..at + 12 + packed).ok_or(SHORT)?, &mut dst[..end], out)?;
                at += 12 + packed;
                out = end;
            }
            b"bvx2" => (at, out) = entropy_block(src, at, dst, out)?,
            _ => return Err(WRONG),
        }
    }
}

/// How long what `src` holds is, by its blocks' own headers.
pub fn length(src: &[u8]) -> Result<usize> {
    let (mut at, mut n) = (0usize, 0usize);
    loop {
        let raw = |at| u32_at(src, at).map(|v| v as usize);
        let magic = u32_at(src, at)?.to_le_bytes();
        if magic != *b"bvx$" {
            n = n.checked_add(raw(at + 4)?).filter(|n| *n <= 1 << 30).ok_or(WRONG)?;
        }
        at += match &magic {
            b"bvx$" => return Ok(n),
            b"bvx-" => 8 + raw(at + 4)?,
            b"bvxn" => 12 + raw(at + 8)?,
            b"bvx2" => {
                let (a, b) = (u64_at(src, at + 8)?, u64_at(src, at + 16)?);
                raw(at + 24)? + (a >> 20 & 0xfffff) as usize + (b >> 40 & 0xfffff) as usize
            }
            _ => return Err(WRONG),
        };
    }
}

/// `n` bytes from `distance` back, written on at `out`; they may overlap.
fn repeat(dst: &mut [u8], out: usize, distance: usize, n: usize) -> Result<()> {
    if distance == 0 || distance > out || n > dst.len() - out {
        return Err(WRONG);
    }
    if distance >= n {
        dst.copy_within(out - distance..out - distance + n, out);
    } else {
        for i in out..out + n {
            dst[i] = dst[i - distance];
        }
    }
    Ok(())
}

fn lzvn(src: &[u8], dst: &mut [u8], mut out: usize) -> Result<()> {
    let (mut at, mut distance) = (0, 0usize);
    let byte = |i: usize| src.get(i).map(|b| *b as usize).ok_or(SHORT);
    loop {
        let op = byte(at)?;
        let (literals, matched, length);
        match op {
            0x06 => return if out == dst.len() { Ok(()) } else { Err(WRONG) },
            0x0e | 0x16 => {
                at += 1;
                continue;
            }
            0x1e | 0x26 | 0x2e | 0x36 | 0x3e | 0x70..=0x7f | 0xd0..=0xdf => return Err(WRONG),
            0xe0 => (literals, matched, length) = (byte(at + 1)? + 16, 0, 2),
            0xe1..=0xef => (literals, matched, length) = (op & 15, 0, 1),
            0xf0 => (literals, matched, length) = (0, byte(at + 1)? + 16, 2),
            0xf1..=0xff => (literals, matched, length) = (0, op & 15, 1),
            0xa0..=0xbf => {
                let two = byte(at + 1)? | byte(at + 2)? << 8;
                (literals, matched, length) = (op >> 3 & 3, ((op & 7) << 2 | two & 3) + 3, 3);
                distance = two >> 2;
            }
            _ => {
                (literals, matched) = (op >> 6, (op >> 3 & 7) + 3);
                match op & 7 {
                    6 => length = 1,
                    7 => {
                        distance = byte(at + 1)? | byte(at + 2)? << 8;
                        length = 3;
                    }
                    high => {
                        distance = high << 8 | byte(at + 1)?;
                        length = 2;
                    }
                }
            }
        }
        at += length;
        if literals != 0 {
            let from = src.get(at..at + literals).ok_or(SHORT)?;
            dst.get_mut(out..out + literals).ok_or(WRONG)?.copy_from_slice(from);
            at += literals;
            out += literals;
        }
        if matched != 0 {
            repeat(dst, out, distance, matched)?;
            out += matched;
        }
    }
}

/// Bits read from the end of a stream towards its beginning.
struct Backwards<'a> {
    data: &'a [u8],
    at: usize,
    bits: u64,
    count: u32,
}

impl<'a> Backwards<'a> {
    /// `data`: all there is up to the stream's end. (A short stream is read eight bytes at a time as well, so from before
    /// its beginning; what is there is not used.) `spare`: how many of the last byte's bits are none, 0 to 7
    fn new(data: &'a [u8], spare: u32) -> Result<Self> {
        let mut s = Self { data, at: data.len(), bits: 0, count: 0 };
        let first = if spare != 0 { 8 } else { 7 };
        s.at = s.at.checked_sub(first).ok_or(SHORT)?;
        for i in (0..first).rev() {
            s.bits = s.bits << 8 | data[s.at + i] as u64;
        }
        s.count = first as u32 * 8 - spare;
        if s.count < 64 && s.bits >> s.count != 0 {
            return Err(WRONG);
        }
        Ok(s)
    }
    /// At least 56 bits had, or all there are.
    #[inline(always)]
    fn fill(&mut self) {
        while self.count <= 55 && self.at > 0 {
            self.at -= 1;
            self.bits = self.bits << 8 | self.data[self.at] as u64;
            self.count += 8;
        }
    }
    #[inline(always)]
    fn take(&mut self, n: u32) -> Result<u64> {
        if n > self.count {
            return Err(SHORT);
        }
        self.count -= n;
        let v = self.bits >> self.count;
        self.bits &= (1u64 << self.count) - 1;
        Ok(v)
    }
}

#[derive(Clone, Copy, Default)]
struct Step {
    total: u8,  // bits to take: the next state's and, under them, the value's own
    extra: u8,  // the value's own
    delta: i16, // the next state, before its bits
    base: u32,  // the symbol, or the value before its bits
}

fn steps(freq: &[u16], states: usize, value: impl Fn(usize) -> (u8, u32)) -> Result<Vec<Step>> {
    let mut table = Vec::with_capacity(states);
    for (symbol, &f) in freq.iter().enumerate() {
        let f = f as usize;
        if f == 0 {
            continue;
        }
        if table.len() + f > states {
            return Err(WRONG);
        }
        let k = (f as u32).leading_zeros() - (states as u32).leading_zeros();
        let first = ((2 * states) >> k) - f;
        let (extra, base) = value(symbol);
        for j in 0..f {
            let (bits, delta) =
                if j < first { (k, ((f + j) << k) as i32 - states as i32) } else { (k - 1, ((j - first) << (k - 1)) as i32) };
            table.push(Step { total: bits as u8 + extra, extra, delta: delta as i16, base });
        }
    }
    if table.len() == states { Ok(table) } else { Err(WRONG) }
}

#[inline(always)]
fn step(table: &[Step], state: &mut usize, bits: &mut Backwards) -> Result<u32> {
    let s = table[*state];
    let v = bits.take(s.total as u32)?;
    // (within the table: a state's bits and its delta lead nowhere else, by the way steps() makes them)
    *state = (s.delta as i64 + (v >> s.extra) as i64) as usize;
    Ok(s.base + (v & ((1 << s.extra) - 1)) as u32)
}

fn frequencies(src: &[u8]) -> Result<[u16; 360]> {
    let mut freq = [0u16; 360];
    let (mut bits, mut count, mut at) = (0u32, 0u32, 0);
    for f in &mut freq {
        while count <= 24 && at < src.len() {
            bits |= (src[at] as u32) << count;
            at += 1;
            count += 8;
        }
        let low = bits & 31;
        let (n, v) = match low & 15 {
            7 => (8, 8 + (bits >> 4 & 15)),
            15 => (14, 24 + (bits >> 4 & 0x3ff)),
            _ => match low & 3 {
                0 => (2, 0),
                2 => (2, 1),
                1 => (3, 2 + (low >> 2 & 1)),
                _ => (5, 4 + (low >> 3 & 3)),
            },
        };
        if n > count {
            return Err(SHORT);
        }
        *f = v as u16;
        bits >>= n;
        count -= n;
    }
    if at != src.len() || count >= 8 { Err(WRONG) } else { Ok(freq) }
}

fn entropy_block(src: &[u8], at: usize, dst: &mut [u8], mut out: usize) -> Result<(usize, usize)> {
    let raw = u32_at(src, at + 4)? as usize;
    let end = out.checked_add(raw).filter(|e| *e <= dst.len()).ok_or(WRONG)?;
    let v = [u64_at(src, at + 8)?, u64_at(src, at + 16)?, u64_at(src, at + 24)?];
    let field = |i: usize, shift: u32, n: u32| (v[i] >> shift & ((1 << n) - 1)) as usize;
    let (literals, literal_bytes, matches) = (field(0, 0, 20), field(0, 20, 20), field(0, 40, 20));
    let (literal_spare, lmd_bytes, lmd_spare) = (7 - field(0, 60, 3), field(1, 40, 20), 7 - field(1, 60, 3));
    let header = field(2, 0, 32);
    if header < 32 || literals % 4 != 0 {
        return Err(WRONG);
    }
    let freq = if header > 32 { frequencies(src.get(at + 32..at + header).ok_or(SHORT)?)? } else { [0; 360] };
    let mut from = at + header;

    // the literals: four interleaved streams of states over one of bits
    let mut held = vec![0u8; literals];
    if literals != 0 {
        let table = steps(&freq[104..], LITERAL_STATES, |s| (0, s as u32))?;
        let mut bits = Backwards::new(src.get(..from + literal_bytes).ok_or(SHORT)?, literal_spare as u32)?;
        let mut state = [field(1, 0, 10), field(1, 10, 10), field(1, 20, 10), field(1, 30, 10)];
        for four in held.chunks_exact_mut(4) {
            bits.fill();
            for (l, s) in four.iter_mut().zip(&mut state) {
                *l = step(&table, s, &mut bits)? as u8;
            }
        }
    }
    from += literal_bytes;

    // the matches: so many literals, then so many bytes from so far back
    let mut used = 0;
    if matches != 0 {
        let base = |extra: &'static [u8]| {
            move |s: usize| (extra[s], extra[..s].iter().map(|e| 1u32 << e).sum::<u32>())
        };
        let l_table = steps(&freq[..20], L_STATES, base(&L_EXTRA))?;
        let m_table = steps(&freq[20..40], M_STATES, base(&M_EXTRA))?;
        let d_table =
            steps(&freq[40..104], D_STATES, |s| ((s / 4) as u8, (((4 << (s / 4)) - 4) + ((s % 4) << (s / 4))) as u32))?;
        let (mut l, mut m, mut d) = (field(2, 32, 10), field(2, 42, 10), field(2, 52, 10));
        if l >= L_STATES || m >= M_STATES || d >= D_STATES {
            return Err(WRONG);
        }
        let mut bits = Backwards::new(src.get(..from + lmd_bytes).ok_or(SHORT)?, lmd_spare as u32)?;
        let mut distance = 0;
        for _ in 0..matches {
            bits.fill();
            let lit = step(&l_table, &mut l, &mut bits)? as usize;
            let len = step(&m_table, &mut m, &mut bits)? as usize;
            bits.fill();
            let far = step(&d_table, &mut d, &mut bits)? as usize;
            if far != 0 {
                distance = far;
            }
            dst[..end].get_mut(out..out + lit).ok_or(WRONG)?.copy_from_slice(held.get(used..used + lit).ok_or(WRONG)?);
            used += lit;
            out += lit;
            if len != 0 {
                repeat(&mut dst[..end], out, distance, len)?;
                out += len;
            }
        }
    }
    if out == end { Ok((from + lmd_bytes, out)) } else { Err(WRONG) }
}
