//! The processor's shader core: a program's instructions over 32 lanes at a time. `cpu/exec.cpp` has the C++, and the two
//! answer the same bits, but for which NaN a NaN is: what is multiplied and added in one step is [`fused`], and nothing else is.
//!
//! A program was verified before anybody runs it ([`crate::program`]), and what it names is there. Its slots and its own
//! words are looked up with their bounds all the same. What a texture is asked for is [`crate::sample`]'s.

use crate::ffi::{ceil, cosine, floor, fused, half_of, larger, nearest, of_half, root, sine, smaller, whole, Batch, Frame, Memory};
use crate::program::{Op, NONE};
use crate::sample;
use core::cell::Cell;
use core::sync::atomic::{AtomicU32, AtomicU8, Ordering::Relaxed};

/// How many lanes a batch has.
pub const LANES: usize = 32;
/// How many are worked out at once: few enough for registers, so that a slot may be written that is read too.
type Eight = [u32; 8];
/// A word a lane.
type Row = [u32; LANES];
pub(crate) const ALL: u32 = !0;
/// A loop past this is one that never ends: a GPU would be reset.
const MOST_TURNS: u32 = 1 << 24;

/// A slot: a word a lane.
#[derive(Debug)]
#[repr(transparent)]
pub struct Lanes([Cell<Eight>; LANES / 8]);

impl Lanes {
    /// Eight of them, the ones from 8 * `n` on.
    #[inline(always)]
    pub(crate) fn put(&self, n: usize, eight: Eight) {
        self.0[n].set(eight);
    }
    /// These.
    pub(crate) fn of(all: Row) -> Lanes {
        let mut eights = all.as_chunks::<8>().0.iter();
        Lanes(core::array::from_fn(|_| Cell::new(eights.next().copied().unwrap_or_default())))
    }
    #[inline(always)]
    pub(crate) fn lane(&self, i: usize) -> &Cell<u32> {
        let eight: &Cell<[u32]> = &self.0[i / 8 % 4];
        &eight.as_slice_of_cells()[i % 8]
    }
    #[inline(always)]
    pub(crate) fn fill(&self, v: u32) {
        self.0.iter().for_each(|d| d.set([v; 8]));
    }
    /// All of them, as they are.
    #[inline(always)]
    pub(crate) fn read(&self) -> [u32; LANES] {
        let mut all = [0; LANES];
        for (to, from) in all.as_chunks_mut::<8>().0.iter_mut().zip(&self.0) {
            *to = from.get();
        }
        all
    }
    #[inline(always)]
    pub(crate) fn write(&self, from: &[u32; LANES]) {
        self.0.iter().zip(from.as_chunks::<8>().0).for_each(|(to, from)| to.set(*from));
    }
    /// `from` in the lanes of `mask`, the others as they were.
    #[inline(always)]
    fn merge(&self, from: &Lanes, mask: u32) {
        if mask == ALL {
            return self.0.iter().zip(&from.0).for_each(|(to, from)| to.set(from.get()));
        }
        for (k, (to, from)) in self.0.iter().zip(&from.0).enumerate() {
            let (was, new) = (to.get(), from.get());
            let eight = mask >> (8 * k);
            to.set(core::array::from_fn(|i| if eight & 1 << i != 0 { new[i] } else { was[i] }));
        }
    }
    /// The lowest bit of each, one beside the other.
    #[inline(always)]
    fn bits(&self) -> u32 {
        let mut bits = 0;
        for (k, eight) in self.0.iter().enumerate() {
            let eight = eight.get();
            bits |= (0..8).fold(0, |b, i| b | (eight[i] & 1) << i) << (8 * k);
        }
        bits
    }
}

/// Why [`run`] came back.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Stop {
    /// the program is at its end
    End = 0,
    /// at a barrier: again, once the others of its group are at it
    Barrier = 1,
}

/// The places of the lanes in `mask`, from the first.
pub(crate) fn each(mask: u32) -> impl Iterator<Item = usize> {
    let mut rest = mask;
    core::iter::from_fn(move || {
        let i = rest.trailing_zeros();
        rest &= rest.wrapping_sub(1);
        (i < 32).then_some(i as usize)
    })
}

/// An instruction's first operands.
#[inline(always)]
pub(crate) fn first<const N: usize>(args: &[u32]) -> [u32; N] {
    *args.first_chunk().expect("a verified program")
}

/// The slots of a batch, and what every instruction of arithmetic is made of.
#[derive(Clone, Copy)]
pub(crate) struct Slots<'a>(&'a [Lanes]);

impl<'a> Slots<'a> {
    #[inline(always)]
    pub(crate) fn at(self, n: u32) -> &'a Lanes {
        &self.0[n as usize]
    }
    #[inline(always)]
    pub(crate) fn maybe(self, n: u32) -> Option<&'a Lanes> {
        (n != NONE).then(|| self.at(n))
    }
    #[inline(always)]
    fn one(self, args: &[u32], f: impl Fn(u32) -> u32) {
        let [d, a] = first(args);
        for (d, a) in self.at(d).0.iter().zip(&self.at(a).0) {
            d.set(a.get().map(&f));
        }
    }
    #[inline(always)]
    fn two(self, args: &[u32], f: impl Fn(u32, u32) -> u32) {
        let [d, a, c] = first(args);
        for ((d, a), c) in self.at(d).0.iter().zip(&self.at(a).0).zip(&self.at(c).0) {
            let (a, c) = (a.get(), c.get());
            d.set(core::array::from_fn(|i| f(a[i], c[i])));
        }
    }
    #[inline(always)]
    fn three(self, args: &[u32], f: impl Fn(u32, u32, u32) -> u32) {
        let [d, x, y, z] = first(args);
        let (x, y, z) = (self.at(x), self.at(y), self.at(z));
        for (k, d) in self.at(d).0.iter().enumerate() {
            let (x, y, z) = (x.0[k].get(), y.0[k].get(), z.0[k].get());
            d.set(core::array::from_fn(|i| f(x[i], y[i], z[i])));
        }
    }
    /// ...with a number beside the slot
    #[inline(always)]
    fn beside(self, args: &[u32], f: impl Fn(u32, u32) -> u32) {
        let [_, _, k] = first(args);
        self.one(args, |a| f(a, k));
    }
    #[inline(always)]
    fn float(self, args: &[u32], f: impl Fn(f32) -> f32) {
        self.one(args, |a| f(f32::from_bits(a)).to_bits());
    }
    #[inline(always)]
    fn floats(self, args: &[u32], f: impl Fn(f32, f32) -> f32) {
        self.two(args, |a, c| f(f32::from_bits(a), f32::from_bits(c)).to_bits());
    }
    #[inline(always)]
    fn fours(self, args: &[u32], f: impl Fn([f32; 4], [f32; 4]) -> [f32; 4]) {
        let [d, a, c] = first(args);
        for ((d, a), c) in self.at(d).0.iter().zip(&self.at(a).0).zip(&self.at(c).0) {
            let (mut a, c) = (a.get(), c.get());
            for (a, c) in a.as_chunks_mut::<4>().0.iter_mut().zip(c.as_chunks::<4>().0) {
                *a = f(a.map(f32::from_bits), c.map(f32::from_bits)).map(f32::to_bits);
            }
            d.set(a);
        }
    }
    #[inline(always)]
    fn asks(self, args: &[u32], f: impl Fn(f32, f32) -> bool) {
        self.two(args, |a, c| yes(f(f32::from_bits(a), f32::from_bits(c))));
    }
    #[inline(always)]
    fn signed(self, args: &[u32], f: impl Fn(i32, i32) -> i32) {
        self.two(args, |a, c| f(a as i32, c as i32) as u32);
    }
    /// sin (`quarter` 0) or cos (1)
    fn turn(self, args: &[u32], quarter: i32) {
        const FAR: u32 = 0x4600_0000;   // (a NaN is as far as any)
        let [_, a] = first(args);
        let far = self.at(a).0.iter().any(|a| a.get().iter().fold(false, |far, v| far | (v & 0x7fff_ffff >= FAR)));
        match (far, quarter) {
            (false, _) => self.float(args, |a| sine_near(a, quarter)),
            (true, 0) => self.float(args, sine),
            (true, _) => self.float(args, cosine),
        }
    }
}

/// All ones for yes.
#[inline(always)]
fn yes(is: bool) -> u32 {
    u32::from(is).wrapping_neg()
}

/// log2 of a positive normal float: the exponent, and 2 atanh of the mantissa about 1 (within 2 units of the last place).
#[inline(always)]
#[allow(clippy::excessive_precision)]
fn log2_near(x: f32) -> f32 {
    // a subnormal is scaled up first
    let tiny = x < f32::MIN_POSITIVE;
    let shifted = if tiny { x * 8388608.0 } else { x }.to_bits().wrapping_sub(0x3f35_04f3);   // the mantissa to [sqrt(1/2), sqrt(2))
    let e = (shifted as i32 >> 23) as f32 - if tiny { 23.0 } else { 0.0 };
    let m = f32::from_bits((shifted & 0x7f_ffff).wrapping_add(0x3f35_04f3));
    let s = (m - 1.0) / (m + 1.0);
    let z = s * s;
    let p = fused(z, fused(z, 0.320598897975324, 0.412198583111132), 0.577078016355585);
    let r = e + s * fused(z, fused(z, p, 0.961796693925976), 2.885390081777927);
    let r = if x == 0.0 { f32::NEG_INFINITY } else { r };
    let r = if x == f32::INFINITY { x } else { r };
    if x < 0.0 || x.is_nan() { f32::NAN } else { r }
}
#[inline(always)]
#[allow(clippy::excessive_precision)]
fn exp2(x: f32) -> f32 {
    let c = if x > -151.0 { x } else { -151.0 };
    let c = if c < 129.0 { c } else { 129.0 };
    let n = nearest(c);
    let f = c - n;
    let p = fused(f, fused(f, 0.000154035303933816, 0.00133335581464284), 0.00961812910762848);
    let p = fused(f, fused(f, fused(f, p, 0.0555041086648216), 0.240226506959101), core::f32::consts::LN_2);
    // 2^n in two halves, so that neither leaves a float's range
    let k = n as i32;
    let h = k >> 1;
    let two = |n: i32| f32::from_bits((n.wrapping_add(127) as u32) << 23);
    let r = fused(f, p, 1.0) * two(h) * two(k.wrapping_sub(h));
    if x.is_nan() { x } else { r }
}
/// sin of `x` (`quarter` 0) or cos of it (1), for a few thousand at most.
#[inline(always)]
#[allow(clippy::excessive_precision, clippy::approx_constant)]
fn sine_near(x: f32, quarter: i32) -> f32 {
    let q = nearest(x * 0.636619772367581);
    let r = fused(-q, 7.549789948768648e-8, fused(-q, 4.837512969970703125e-4, fused(-q, 1.5703125, x)));
    let z = r * r;
    let s = fused(r * z, fused(z, fused(z, -1.9515295891e-4, 8.3321608736e-3), -1.6666654611e-1), r);
    let c = fused(z, fused(z, 2.443315711809948e-5, -1.388731625493765e-3), 4.166664568298827e-2);
    let c = fused(z * z, c, fused(-0.5, z, 1.0));
    let k = (q as i32).wrapping_add(quarter);
    let v = if k & 1 != 0 { c } else { s };
    if k & 2 != 0 { -v } else { v }
}
/// What is past the whole number below, and below 1 always, as Metal says: a hair below a whole number is rounded up to it.
#[inline(always)]
fn fraction(a: f32) -> f32 {
    let f = a - floor(a);
    if f >= 1.0 { 1.0 - f32::EPSILON / 2.0 } else { f }
}
#[inline(always)]
fn remainder(a: i32, c: i32) -> i32 {
    if c == 0 { 0 } else { a.wrapping_rem(c) }
}

/// `op` on the word at `p` with `v`, as one step for whoever else is at it: what was there.
fn atomic(p: &AtomicU32, op: u32, v: u32, expected: u32) -> u32 {
    let float = |f: fn(f32, f32) -> f32| {
        let next = |was: u32| f(f32::from_bits(was), f32::from_bits(v)).to_bits();
        let mut was = p.load(Relaxed);
        while let Err(now) = p.compare_exchange_weak(was, next(was), Relaxed, Relaxed) {
            was = now;
        }
        was
    };
    let signed = |f: fn(i32, i32) -> i32| {
        let mut was = p.load(Relaxed);
        while let Err(now) = p.compare_exchange_weak(was, f(was as i32, v as i32) as u32, Relaxed, Relaxed) {
            was = now;
        }
        was
    };
    // (cpu.hpp: `Atomic`)
    match op {
        0 => p.fetch_add(v, Relaxed),
        1 => signed(i32::min),
        2 => p.fetch_min(v, Relaxed),
        3 => signed(i32::max),
        4 => p.fetch_max(v, Relaxed),
        5 => p.fetch_and(v, Relaxed),
        6 => p.fetch_or(v, Relaxed),
        7 => p.fetch_xor(v, Relaxed),
        8 => p.swap(v, Relaxed),
        9 => p.compare_exchange(expected, v, Relaxed, Relaxed).unwrap_or_else(|was| was),
        10 => float(|a, b| a + b),
        11 => float(|a, b| smaller([a; 4], [b; 4])[0]),
        _ => float(|a, b| larger([a; 4], [b; 4])[0]),
    }
}

/// Of a reduction (cpu.hpp: `ReduceOp`), what it begins with.
fn identity(op: u32) -> u32 {
    match op {
        1 => (-0.0f32).to_bits(),
        2 => 1,
        3 => 1.0f32.to_bits(),
        4 => i32::MAX as u32,
        5 => i32::MIN as u32,
        6 | 10 => ALL,
        8 => f32::INFINITY.to_bits(),
        9 => f32::NEG_INFINITY.to_bits(),
        _ => 0,
    }
}
/// And how two are made one.
fn reduced(op: u32, a: u32, b: u32) -> u32 {
    let float = |f: fn(f32, f32) -> f32| f(f32::from_bits(a), f32::from_bits(b)).to_bits();
    match op {
        0 => a.wrapping_add(b),
        1 => float(|a, b| a + b),
        2 => a.wrapping_mul(b),
        3 => float(|a, b| a * b),
        4 => (a as i32).min(b as i32) as u32,
        5 => (a as i32).max(b as i32) as u32,
        6 => a.min(b),
        7 => a.max(b),
        8 => float(|a, b| smaller([a; 4], [b; 4])[0]),
        9 => float(|a, b| larger([a; 4], [b; 4])[0]),
        10 => a & b,
        11 => a | b,
        _ => a ^ b,
    }
}
/// Over the lanes of `mask` in each `cluster` (0: all of them): one answer for all, or each lane's so far, itself in or not.
fn reduce(d: &Lanes, a: &Lanes, mask: u32, [kind, op, cluster]: [u32; 3]) {
    const WITH: u32 = 1;
    const WITHOUT: u32 = 2;
    let cluster = if cluster == 0 || cluster > 32 { 32 } else { cluster as usize };
    let mut from = 0;
    while from < LANES {
        let to = (from + cluster).min(LANES);
        let mut so = identity(op);
        for i in (from..to).filter(|i| mask >> i & 1 != 0) {
            let v = a.lane(i).get();
            if kind == WITHOUT {
                d.lane(i).set(so);
            }
            so = reduced(op, so, v);
            if kind == WITH {
                d.lane(i).set(so);
            }
        }
        if kind != WITH && kind != WITHOUT {
            (from..to).for_each(|i| d.lane(i).set(so));
        }
        from = to;
    }
}

/// Where a lane's own memory lies in that of all of them, which has so many bytes a lane; `None` for memory they share.
type Own = Option<u32>;
/// Where the lanes of `mask` read or write `width` bytes: their own places, `constant` past them; past any memory for one
/// outside its own, and 0 for the lanes that do neither. And whether each is a multiple of `width`.
#[inline(always)]
fn places(at: &Lanes, [constant, width]: [u32; 2], own: Own, mask: u32) -> ([u32; LANES], bool) {
    let mut at = at.read().map(|at| at.wrapping_add(constant));
    if let Some(each) = own {
        for (i, at) in at.iter_mut().enumerate() {
            let inside = each >= width && *at <= each.wrapping_sub(width);
            *at = if inside { (i as u32).wrapping_mul(each).wrapping_add(*at) } else { width.wrapping_neg() };
        }
    }
    if mask != ALL {
        at.iter_mut().enumerate().for_each(|(i, at)| *at = if mask & 1 << i != 0 { *at } else { 0 });
    }
    let odd = at.iter().fold(0, |odd, at| odd | at);
    (at, odd & width.wrapping_sub(1) == 0)
}
/// The bytes there, one by one, for what lies where no number of its width begins; none outside.
#[inline(never)]
fn bytes(m: Memory<'_>, at: usize, width: u32) -> &[AtomicU8] {
    m.singles().get(at..).and_then(|b| b.get(..width as usize)).unwrap_or_default()
}
fn load_bytes(m: Memory, at: usize, width: u32) -> u32 {
    bytes(m, at, width).iter().rev().fold(0, |all, v| all << 8 | u32::from(v.load(Relaxed)))
}
fn store_bytes(m: Memory, at: usize, width: u32, v: u32) {
    bytes(m, at, width).iter().zip(v.to_le_bytes()).for_each(|(to, v)| to.store(v, Relaxed));
}
/// `f` of each place, into the lanes of `mask`.
#[inline(always)]
fn gather(d: &Lanes, at: &[u32; LANES], mask: u32, f: impl Fn(usize) -> u32) {
    if mask == ALL {
        for (d, at) in d.0.iter().zip(at.as_chunks::<8>().0) {
            d.set(at.map(|at| f(at as usize)));
        }
    } else {
        each(mask).for_each(|i| d.lane(i).set(f(at[i] as usize)));
    }
}
/// The number in `m` at each lane's place; 0 outside it. The most lie where a number of their width does, and are read whole.
fn load(d: &Lanes, m: Memory, at: &Lanes, number: [u32; 2], own: Own, mask: u32) {
    let (at, whole) = places(at, number, own, mask);
    let (words, pairs) = (m.words(), m.pairs());
    match number[1] {
        4 if whole && !words.is_empty() => gather(d, &at, mask, |at| words.get(at / 4).map_or(0, |v| v.load(Relaxed))),
        2 if whole && !pairs.is_empty() => gather(d, &at, mask, |at| pairs.get(at / 2).map_or(0, |v| u32::from(v.load(Relaxed)))),
        _ if m.singles().is_empty() => gather(d, &at, mask, |_| 0),
        width => gather(d, &at, mask, |at| load_bytes(m, at, width)),
    }
}
/// `v` into them; nothing outside it.
fn store(m: Memory, at: &Lanes, number: [u32; 2], own: Own, v: &Lanes, mask: u32) {
    let (at, whole) = places(at, number, own, mask);
    let (words, v) = (m.words(), v.read());
    if number[1] == 4 && whole && !words.is_empty() {
        for i in each(mask) {
            if let Some(to) = words.get(at[i] as usize / 4) {
                to.store(v[i], Relaxed);
            }
        }
    } else if !m.singles().is_empty() {
        each(mask).for_each(|i| store_bytes(m, at[i] as usize, number[1], v[i]));
    }
}
/// `args`: where the answer goes, the kind; `rest`: the place, a number past it, the value, the one compared with.
fn atomics(s: Slots, m: Memory, d: u32, op: u32, [at, constant, v, expected]: [u32; 4], mask: u32) {
    let (d, at, v, expected) = (s.maybe(d), s.at(at), s.at(v), s.maybe(expected));
    for i in each(mask) {
        let word = m.words().get(at.lane(i).get().wrapping_add(constant) as usize / 4);
        let was = word.map_or(0, |p| atomic(p, op, v.lane(i).get(), expected.map_or(0, |e| e.lane(i).get())));
        if let Some(d) = d {
            d.lane(i).set(was);
        }
    }
}

const LINEAR: u32 = 1;
const FLAT: u32 = 2;

/// Varying `which` at the pixels of `mask`'s quads.
fn varying(b: &Batch, d: &Lanes, which: u32, how: u32, mask: u32) {
    if how == FLAT {
        for q in (0..8).filter(|q| mask >> (4 * q) & 15 != 0) {
            let v = b.flat(q, which).to_bits();
            (4 * q..4 * q + 4).for_each(|i| d.lane(i).set(v));
        }
        return;
    }
    let first = if how == LINEAR { 2 } else { 0 };
    let (b1, b2) = (b.share(first), b.share(first + 1));
    if b.one && mask == ALL {
        let [a0, a1, a2] = b.corners(0, which);
        let (d1, d2) = (a1 - a0, a2 - a0);
        for ((d, b1), b2) in d.0.iter().zip(b1.as_chunks::<8>().0).zip(b2.as_chunks::<8>().0) {
            d.set(core::array::from_fn(|i| fused(d2, b2[i], fused(d1, b1[i], a0)).to_bits()));
        }
        return;
    }
    for q in (0..8).filter(|q| mask >> (4 * q) & 15 != 0) {
        let [a0, a1, a2] = b.corners(q, which);
        let (d1, d2) = (a1 - a0, a2 - a0);
        for i in 4 * q..4 * q + 4 {
            d.lane(i).set(fused(d2, b2[i], fused(d1, b1[i], a0)).to_bits());
        }
    }
}
/// ...at an offset from the pixel's centre: along the plane the varying lies on.
fn varying_at(b: &Batch, s: Slots, [d, which, how, x, y]: [u32; 5], mask: u32) {
    if how == FLAT {
        return varying(b, s.at(d), which, how, mask);
    }
    let l = if how == LINEAR { 2 } else { 0 };
    let (x, y) = (s.at(x), s.at(y));
    for i in each(mask) {
        let (x, y) = (f32::from_bits(x.lane(i).get()), f32::from_bits(y.lane(i).get()));
        let share = |k: usize| fused(b.down(k)[i], y, fused(b.right(k)[i], x, b.share(k)[i]));
        let [a0, a1, a2] = b.corners(i / 4, which);
        s.at(d).lane(i).set(fused(a2 - a0, share(l + 1), fused(a1 - a0, share(l), a0)).to_bits());
    }
}

/// An instruction of memory. (By itself, as [`across`] is: [`run`] is short where it is entered, which is once a texture.)
#[inline(never)]
fn memory(b: &Batch, s: Slots, op: Op, args: &[u32], mask: u32) {
    match op {
        Op::LoadUbo | Op::LoadSsbo => {
            let [d, n, at, constant, width] = first(args);
            let m = if op == Op::LoadUbo { b.uniform(n) } else { b.storage(n) };
            load(s.at(d), m, s.at(at), [constant, width], None, mask);
        }
        Op::StoreSsbo => {
            let [n, at, constant, width, v] = first(args);
            let m = b.storage(n);
            store(m, s.at(at), [constant, width], None, s.at(v), mask & b.covered);
        }
        Op::LoadShared => {
            let [d, at, constant, width] = first(args);
            let m = b.shared();
            load(s.at(d), m, s.at(at), [constant, width], None, mask);
        }
        Op::StoreShared => {
            let [at, constant, width, v] = first(args);
            let m = b.shared();
            store(m, s.at(at), [constant, width], None, s.at(v), mask);
        }
        Op::LoadScratch => {
            let [d, at, constant, width] = first(args);
            let (m, each) = b.scratch();
            load(s.at(d), m, s.at(at), [constant, width], Some(each), mask);
        }
        Op::StoreScratch => {
            let [at, constant, width, v] = first(args);
            let (m, each) = b.scratch();
            store(m, s.at(at), [constant, width], Some(each), s.at(v), mask);
        }
        Op::LoadConstData => {
            let [d, at, constant, width] = first(args);
            let (words, bytes) = b.constants();
            let (at, whole) = places(s.at(at), [constant, width], None, mask);
            if width == 4 && whole {
                let words = words.get(..bytes as usize / 4).unwrap_or_default();
                return gather(s.at(d), &at, mask, |at| words.get(at / 4).copied().unwrap_or(0));
            }
            gather(s.at(d), &at, mask, |at| {
                let word = |n: usize| u64::from(words.get(n).copied().unwrap_or(0));
                let here = (word(at / 4) | word(at / 4 + 1) << 32) >> (8 * (at % 4));
                let inside = at as u64 + u64::from(width) <= u64::from(bytes);
                if inside { here as u32 & (ALL >> (32 - 8 * width)) } else { 0 }
            });
        }
        Op::SsboSize => {
            let [d, n] = first(args);
            s.at(d).fill(u32::try_from(b.storage(n).bytes()).unwrap_or(ALL));
        }
        Op::SsboAtomic => {
            let [d, op, n, at, constant, v, expected] = first(args);
            atomics(s, b.storage(n), d, op, [at, constant, v, expected], mask & b.covered);
        }
        Op::SharedAtomic => {
            let [d, op, at, constant, v, expected] = first(args);
            atomics(s, b.shared(), d, op, [at, constant, v, expected], mask);
        }
        _ => {}
    }
}
/// An instruction whose lanes look at one another's.
#[inline(never)]
fn across(s: Slots, op: Op, args: &[u32], mask: u32) {
    match op {
        Op::VoteAny | Op::VoteAll | Op::Ballot => {
            let [d, a] = first(args);
            let said = s.at(a).bits() & mask;
            s.at(d).fill(match op {
                Op::Ballot => said,
                Op::VoteAny => yes(said != 0),
                _ => yes(said == mask),
            });
        }
        Op::Elect => {
            let [d] = first(args);
            let first = if mask != 0 { mask.trailing_zeros() } else { 0 };
            s.at(d).fill(0);
            s.at(d).lane(first as usize).set(ALL);
        }
        Op::ReadFirst => {
            let [d, a] = first(args);
            let first = if mask != 0 { mask.trailing_zeros() } else { 0 };
            s.at(d).fill(s.at(a).lane(first as usize).get());
        }
        Op::Shuffle => {
            let [d, a, c] = first(args);
            let (a, c) = (s.at(a).read(), s.at(c).read());
            s.at(d).write(&c.map(|c| a[c as usize % LANES]));
        }
        Op::QuadSwap => {
            let [d, a, by] = first(args);
            let a = s.at(a).read();
            s.at(d).write(&core::array::from_fn(|i| a[(i ^ by as usize) % LANES]));
        }
        Op::QuadRead => {
            let [d, a, c] = first(args);
            let (a, c) = (s.at(a).read(), s.at(c).read());
            s.at(d).write(&core::array::from_fn(|i| a[(i & !3) | (c[i] as usize & 3)]));
        }
        Op::Reduce => {
            let [d, a, kind, how, cluster] = first(args);
            reduce(s.at(d), s.at(a), mask, [kind, how, cluster]);
        }
        _ => {}
    }
}

/// On from where `b` is, to the end of its program or what it has to wait for.
pub fn run(b: &mut Batch) -> Stop {
    let code = b.code();
    let s = Slots(b.slots());
    let (mut pc, mut mask, mut depth) = (b.pc, b.mask, b.depth as usize);
    loop {
        let (&head, args) = code[pc as usize..].split_first().expect("a verified program");
        let Some(op) = Op::numbered(head & 0xffff) else { return Stop::End };
        let next = pc + (head >> 16);
        // where a jump is taken to
        let mut to = next;
        match op {
            Op::Const => {
                let [d, v] = first(args);
                s.at(d).fill(v);
            }
            Op::Mov => s.one(args, |a| a),
            Op::Merge => {
                let [d, a] = first(args);
                s.at(d).merge(s.at(a), mask);
            }
            Op::Select => s.three(args, |c, x, y| (c & x) | (!c & y)),
            Op::Fadd => s.floats(args, |a, c| a + c),
            Op::Fsub => s.floats(args, |a, c| a - c),
            Op::Fmul => s.floats(args, |a, c| a * c),
            Op::Fdiv => s.floats(args, |a, c| a / c),
            Op::Ffma => s.three(args, |x, y, z| fused(f32::from_bits(x), f32::from_bits(y), f32::from_bits(z)).to_bits()),
            Op::Fneg => s.one(args, |a| a ^ 0x8000_0000),
            Op::Fabs => s.one(args, |a| a & 0x7fff_ffff),
            // (compared, for what is no number: 0)
            Op::Fsat => s.float(args, |a| if a > 0.0 { if a < 1.0 { a } else { 1.0 } } else { 0.0 }),
            Op::Fmin => s.fours(args, smaller),
            Op::Fmax => s.fours(args, larger),
            Op::Fsqrt => s.float(args, root),
            Op::Frsq => s.float(args, |a| 1.0 / root(a)),
            Op::Frcp => s.float(args, |a| 1.0 / a),
            Op::Ffloor => s.float(args, floor),
            Op::Fceil => s.float(args, ceil),
            Op::Ftrunc => s.float(args, whole),
            Op::Fround => s.float(args, nearest),
            Op::Ffract => s.float(args, fraction),
            Op::Fsign => s.float(args, |a| if a > 0.0 { 1.0 } else if a < 0.0 { -1.0 } else { 0.0 }),
            Op::Fexp2 => s.float(args, exp2),
            Op::Flog2 => s.float(args, log2_near),
            Op::Fsin => s.turn(args, 0),
            Op::Fcos => s.turn(args, 1),
            Op::Flt => s.asks(args, |a, c| a < c),
            Op::Fge => s.asks(args, |a, c| a >= c),
            Op::Feq => s.asks(args, |a, c| a == c),
            Op::Fneu => s.asks(args, |a, c| a != c),
            Op::Iadd => s.two(args, u32::wrapping_add),
            Op::Isub => s.two(args, u32::wrapping_sub),
            Op::Imul => s.two(args, u32::wrapping_mul),
            Op::Idiv => s.signed(args, |a, c| if c == 0 { 0 } else { a.wrapping_div(c) }),
            Op::Irem => s.signed(args, remainder),
            Op::Imod => s.signed(args, |a, c| match remainder(a, c) {
                r if r != 0 && (r ^ c) < 0 => r.wrapping_add(c),
                r => r,
            }),
            Op::Udiv => s.two(args, |a, c| a.checked_div(c).unwrap_or(0)),
            Op::Umod => s.two(args, |a, c| a.checked_rem(c).unwrap_or(0)),
            Op::Ineg => s.one(args, u32::wrapping_neg),
            Op::Iabs => s.one(args, |a| (a as i32).unsigned_abs()),
            Op::Imin => s.signed(args, i32::min),
            Op::Imax => s.signed(args, i32::max),
            Op::Umin => s.two(args, u32::min),
            Op::Umax => s.two(args, u32::max),
            Op::Ilt => s.two(args, |a, c| yes((a as i32) < c as i32)),
            Op::Ige => s.two(args, |a, c| yes(a as i32 >= c as i32)),
            Op::Ult => s.two(args, |a, c| yes(a < c)),
            Op::Uge => s.two(args, |a, c| yes(a >= c)),
            Op::Ieq => s.two(args, |a, c| yes(a == c)),
            Op::Ine => s.two(args, |a, c| yes(a != c)),
            Op::Iand => s.two(args, |a, c| a & c),
            Op::Ior => s.two(args, |a, c| a | c),
            Op::Ixor => s.two(args, |a, c| a ^ c),
            Op::Inot => s.one(args, |a| !a),
            Op::Ishl => s.two(args, u32::wrapping_shl),
            Op::Ishr => s.two(args, |a, c| (a as i32).wrapping_shr(c) as u32),
            Op::Ushr => s.two(args, u32::wrapping_shr),
            Op::ImulHigh => s.two(args, |a, c| (i64::from(a as i32).wrapping_mul(i64::from(c as i32)) >> 32) as u32),
            Op::UmulHigh => s.two(args, |a, c| (u64::from(a).wrapping_mul(u64::from(c)) >> 32) as u32),
            Op::BitCount => s.one(args, u32::count_ones),
            Op::BitReverse => s.one(args, u32::reverse_bits),
            // (31 less the zeros above it, and all ones for none)
            Op::UfindMsb => s.one(args, |a| 31u32.wrapping_sub(a.leading_zeros())),
            Op::IfindMsb => s.one(args, |a| 31u32.wrapping_sub((a ^ (a as i32 >> 31) as u32).leading_zeros())),
            Op::FindLsb => s.one(args, |a| if a == 0 { ALL } else { a.trailing_zeros() }),
            Op::IaddI => s.beside(args, u32::wrapping_add),
            Op::IandI => s.beside(args, |a, k| a & k),
            Op::IshlI => s.beside(args, u32::wrapping_shl),
            Op::UshrI => s.beside(args, u32::wrapping_shr),
            Op::IshrI => s.beside(args, |a, k| (a as i32).wrapping_shr(k) as u32),
            Op::F2i => s.one(args, |a| f32::from_bits(a) as i32 as u32),
            Op::F2u => s.one(args, |a| f32::from_bits(a) as u32),
            Op::I2f => s.one(args, |a| (a as i32 as f32).to_bits()),
            Op::U2f => s.one(args, |a| (a as f32).to_bits()),
            Op::F2h | Op::H2f => {
                let [d, a] = first(args);
                for (d, a) in s.at(d).0.iter().zip(&s.at(a).0) {
                    let mut eight = a.get();
                    for four in eight.as_chunks_mut::<4>().0 {
                        *four = if op == Op::F2h { half_of(four.map(f32::from_bits)) } else { of_half(*four).map(f32::to_bits) };
                    }
                    d.set(eight);
                }
            }
            Op::Sext8 => s.one(args, |a| i32::from(a as i8) as u32),
            Op::Sext16 => s.one(args, |a| i32::from(a as i16) as u32),

            // A branch keeps the lanes that take the other side and those that meet after it; a break or a continue takes
            // its lanes out of every branch between it and its loop, so that they do not come back at the branch's end
            Op::If => {
                let [c, other] = first(args);
                let taken = s.at(c).bits();
                b.frames[depth] = Frame { other: mask & !taken, joined: mask, turns: 0 };
                depth += 1;
                mask &= taken;
                if mask == 0 {
                    to = other;
                }
            }
            Op::Else => {
                let f = &mut b.frames[depth - 1];
                mask = core::mem::take(&mut f.other);
                if mask == 0 {
                    [to] = first(args);
                }
            }
            Op::EndIf => {
                depth -= 1;
                mask = b.frames[depth].joined;
                // nothing left of this side: on to the end of what it is in
                let [end] = first(args);
                if mask == 0 && end != pc {
                    to = end;
                }
            }
            Op::Loop => {
                b.frames[depth] = Frame { other: 0, joined: mask, turns: 1 };
                depth += 1;
            }
            Op::EndLoop => {
                let f = &mut b.frames[depth - 1];
                mask |= core::mem::take(&mut f.other);
                if mask != 0 {
                    b.turns += 1;
                }
                if mask != 0 && b.turns < MOST_TURNS {
                    [to] = first(args);
                } else {
                    mask = f.joined;
                    depth -= 1;
                }
            }
            Op::Break | Op::Continue => {
                for f in b.frames[..depth].iter_mut().rev() {
                    if f.turns != 0 {
                        f.other |= if op == Op::Continue { mask } else { 0 };
                        break;
                    }
                    f.other &= !mask;
                    f.joined &= !mask;
                }
                mask = 0;
            }
            Op::Barrier => {
                (b.pc, b.mask, b.depth) = (next, mask, depth as u32);
                return Stop::Barrier;
            }
            Op::Kill | Op::KillIf => {
                let gone = mask & if op == Op::KillIf { s.at(first::<1>(args)[0]).bits() } else { ALL };
                b.killed |= gone;
                b.covered &= !gone;
                if b.covered & b.active == 0 {
                    return Stop::End;   // every pixel of the batch is gone: nobody sees the rest
                }
            }
            Op::End => return Stop::End,

            Op::LoadUboConst => {
                let [d, n, at, width] = first(args);
                let m = b.uniform(n);
                let word = if width == 4 && at % 4 == 0 { m.words().get(at as usize / 4) } else { None };
                s.at(d).fill(word.map_or_else(|| load_bytes(m, at as usize, width), |v| v.load(Relaxed)));
            }
            Op::LoadUbo | Op::LoadSsbo | Op::StoreSsbo | Op::LoadShared | Op::StoreShared | Op::LoadScratch | Op::StoreScratch
            | Op::LoadConstData | Op::SsboSize | Op::SsboAtomic | Op::SharedAtomic => memory(b, s, op, args, mask),

            Op::System => {
                let [d, n] = first(args);
                s.at(d).write(b.system(n));
            }
            Op::Attribute => {
                let [d, n] = first(args);
                s.at(d).write(b.attribute(n));
            }
            Op::Target => {
                let [d, n, c] = first(args);
                s.at(d).write(b.target(4 * n + c));
            }
            Op::Varying => {
                let [d, which, how] = first(args);
                varying(b, s.at(d), which, how, mask);
            }
            Op::VaryingAt => varying_at(b, s, first(args), mask),
            Op::Output => {
                let [n, a] = first(args);
                b.output(n).merge(s.at(a), mask);
            }
            Op::Ddx | Op::Ddy => {
                let [d, a] = first(args);
                // the pixel to the right less the one to the left, of its own row; or the one below less the one above
                let by = if op == Op::Ddx { 1 } else { 2 };
                for (d, a) in s.at(d).0.iter().zip(&s.at(a).0) {
                    let a = a.get().map(f32::from_bits);
                    d.set(if by == 1 { core::array::from_fn(|i| (a[i | 1] - a[i & !1]).to_bits()) } else { core::array::from_fn(|i| (a[i | 2] - a[i & !2]).to_bits()) });
                }
            }

            Op::VoteAny | Op::VoteAll | Op::Ballot | Op::Elect | Op::ReadFirst | Op::Shuffle | Op::QuadSwap | Op::QuadRead
            | Op::Reduce => across(s, op, args, mask),

            Op::Tex | Op::TexSize | Op::TexLevels | Op::TexSamples | Op::TexLod | Op::ImageLoad | Op::ImageStore | Op::ImageSize => {
                sample::instruction(b, s, op, args, mask);
            }
        }
        pc = to;
    }
}
