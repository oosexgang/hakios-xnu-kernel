//! A program for the processor (`cpu/cpu.hpp`) taken apart and held to what whoever reads it takes as read: every slot,
//! jump and length inside its bounds, every branch and loop closed where it says. `cpu/exec.cpp` runs one; [`crate::spirv`]
//! writes one down for a Vulkan driver.

/// The header's words.
pub const HEADER: usize = 10;
/// No slot, where an operand may be left out.
pub const NONE: u32 = u32::MAX;
/// "ACPU".
const MAGIC: u32 = 0x5550_4341;
const VERSION: u32 = 2;
/// The branches and loops one inside another (`Batch::frames`).
pub const DEPTH: usize = 64;
/// The textures of a stage, its samplers, its vertex attributes, the locations between two stages and its colours.
pub const TEXTURES: u32 = 32;
/// The attributes of a vertex.
pub const ATTRIBUTES: u32 = 31;
/// The locations between a vertex stage and a fragment stage, four components each.
pub const VARYINGS: u32 = 32;
/// The colour attachments.
pub const COLORS: u32 = 8;
/// The numbers of the pipeline there are to ask for.
pub const SYSTEMS: u32 = 38;
/// Which each is (cpu.hpp: `System`); of three sides, the first.
pub mod system {
    #![allow(missing_docs)] // (the header has them)
    pub const VERTEX: usize = 0;
    pub const INSTANCE: usize = 1;
    pub const BASE_VERTEX: usize = 2;
    pub const FIRST_VERTEX: usize = 3;
    pub const BASE_INSTANCE: usize = 4;
    pub const X: usize = 6;
    pub const Y: usize = 7;
    pub const Z: usize = 8;
    pub const W: usize = 9;
    pub const FRONT: usize = 10;
    pub const SAMPLE: usize = 11;
    pub const MASK_IN: usize = 12;
    pub const POINT_X: usize = 13;
    pub const POINT_Y: usize = 14;
    pub const PRIMITIVE: usize = 15;
    pub const HELPER: usize = 16;
    pub const BARY_X: usize = 17;
    pub const BARY_Y: usize = 18;
    pub const BARY_Z: usize = 19;
    pub const LOCAL: usize = 20;
    pub const LOCAL_INDEX: usize = 23;
    pub const GROUP: usize = 24;
    pub const GROUPS: usize = 27;
    pub const SIZE: usize = 30;
    pub const SUBGROUP: usize = 33;
    pub const SUBGROUPS: usize = 34;
    pub const LANE: usize = 35;
    pub const LANES: usize = 37;
}
/// A stage's device buffers, and its constant ones.
pub const BUFFERS: u32 = 32;
/// Where a vertex stage's outputs are: `kOutput`'s numbers.
pub mod out {
    /// the point's size, after the four of the position
    pub const POINT_SIZE: u32 = 4;
    /// the layer drawn into
    pub const LAYER: u32 = 5;
    /// the viewport
    pub const VIEWPORT: u32 = 6;
    /// eight clip distances
    pub const CLIP: u32 = 8;
    /// the varyings, four a location
    pub const VARYINGS: u32 = 16;
    /// a fragment stage's: the second source's four, after the colours
    pub const DUAL: u32 = 32;
    /// the depth
    pub const DEPTH: u32 = 36;
    /// the stencil's reference
    pub const STENCIL: u32 = 37;
    /// the samples covered
    pub const SAMPLE_MASK: u32 = 38;
    /// all a vertex stage has
    pub const ALL: u32 = VARYINGS + 4 * super::VARYINGS;
}

macro_rules! instructions {
    ($($name:ident = $signature:literal,)*) => {
        /// An instruction's kind, in `cpu.hpp`'s order (`ARCTURUS_CPU_OPS`).
        #[allow(missing_docs)]
        #[derive(Clone, Copy, Debug, PartialEq, Eq)]
        #[repr(u16)]
        pub enum Op { $($name,)* }
        const OPS: &[(Op, &str)] = &[$((Op::$name, $signature),)*];
    };
}
instructions! {
    Const = "di", Mov = "ds", Merge = "ds", Select = "dsss", Fadd = "dss", Fsub = "dss", Fmul = "dss", Fdiv = "dss",
    Ffma = "dsss", Fneg = "ds", Fabs = "ds", Fsat = "ds", Fmin = "dss", Fmax = "dss", Fsqrt = "ds", Frsq = "ds",
    Frcp = "ds", Ffloor = "ds", Fceil = "ds", Ftrunc = "ds", Fround = "ds", Ffract = "ds", Fsign = "ds", Fexp2 = "ds",
    Flog2 = "ds", Fsin = "ds", Fcos = "ds", Flt = "dss", Fge = "dss", Feq = "dss", Fneu = "dss", Iadd = "dss",
    Isub = "dss", Imul = "dss", Idiv = "dss", Irem = "dss", Imod = "dss", Udiv = "dss", Umod = "dss", Ineg = "ds",
    Iabs = "ds", Imin = "dss", Imax = "dss", Umin = "dss", Umax = "dss", Ilt = "dss", Ige = "dss", Ult = "dss",
    Uge = "dss", Ieq = "dss", Ine = "dss", Iand = "dss", Ior = "dss", Ixor = "dss", Inot = "ds", Ishl = "dss",
    Ishr = "dss", Ushr = "dss", ImulHigh = "dss", UmulHigh = "dss", BitCount = "ds", BitReverse = "ds",
    UfindMsb = "ds", IfindMsb = "ds", FindLsb = "ds", IaddI = "dsi", IandI = "dsi", IshlI = "dsi", UshrI = "dsi",
    IshrI = "dsi", F2i = "ds", F2u = "ds", I2f = "ds", U2f = "ds", F2h = "ds", H2f = "ds", Sext8 = "ds",
    Sext16 = "ds", If = "sj", Else = "j", EndIf = "j", Loop = "", EndLoop = "j", Break = "", Continue = "",
    Barrier = "", Kill = "", KillIf = "s", End = "", LoadUboConst = "diii", LoadUbo = "disii", LoadSsbo = "disii",
    StoreSsbo = "isiis", LoadShared = "dsii", StoreShared = "siis", LoadScratch = "dsii", StoreScratch = "siis",
    LoadConstData = "dsii", SsboSize = "di", SsboAtomic = "eiisiso", SharedAtomic = "eisiso", System = "di",
    Attribute = "di", Varying = "dii", VaryingAt = "diiss", Output = "is", Target = "dii", Ddx = "ds", Ddy = "ds",
    VoteAny = "ds", VoteAll = "ds", Ballot = "ds", Elect = "d", ReadFirst = "ds", Shuffle = "dss", Reduce = "dsiii",
    QuadSwap = "dsi", QuadRead = "dss",
    Tex = "eeeeiiioooooooooooooooo", TexSize = "eeeio", TexLevels = "di", TexSamples = "di", TexLod = "eeiiiooo",
    ImageLoad = "eeeeioooo", ImageStore = "iooooooo", ImageSize = "eeei",}

impl Op {
    /// The one numbered `n`.
    pub fn numbered(n: u32) -> Option<Op> {
        const ALL: [Op; KINDS] = {
            let mut all = [Op::Const; KINDS];
            let mut n = 0;
            while n < KINDS {
                all[n] = OPS[n].0;
                n += 1;
            }
            all
        };
        ALL.get(n as usize).copied()
    }
    /// A letter an operand: `d` a slot written, `s` a slot read, `o` a slot read or none, `e` a slot written or none,
    /// `i` a number, `j` a place to go on from.
    pub fn signature(self) -> &'static [u8] {
        OPS[self as usize].1.as_bytes()
    }
}
/// How many kinds there are.
pub const KINDS: usize = OPS.len();

/// What a program is not (`verify` in `cpu/exec.cpp`, whose words C++ says it in).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Fault {
    /// It does not begin with a header.
    Header = 1,
    /// It is of another version.
    Version,
    /// Its sizes.
    Sizes,
    /// Its constant data lies outside it.
    Constants,
    /// The part run for every batch does not start at an instruction.
    Start,
    /// No instruction, or one of another length.
    Instruction,
    /// The part before its start does not end.
    NoEndBefore,
    /// It ends inside a branch.
    EndInside,
    /// A slot past the last.
    Slot,
    /// A jump to where no instruction is.
    Jump,
    /// The numbers of an instruction.
    Numbers,
    /// It does not end.
    NoEnd,
}
/// A [`Fault`], and where: a word of the program.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Refusal {
    /// what
    pub fault: Fault,
    /// where
    pub at: u32,
}

/// An instruction.
#[derive(Clone, Copy, Debug)]
pub struct Instruction<'a> {
    /// its kind
    pub op: Op,
    /// its place in the program, in words
    pub at: u32,
    /// its operands, as many as [`Op::signature`] has letters
    pub args: &'a [u32],
}

/// A program that has been verified.
#[derive(Clone, Copy, Debug)]
pub struct Program<'a> {
    words: &'a [u32],
    /// the slots it has
    pub slots: u32,
    /// where the part run for every batch starts
    pub main_at: u32,
    constant_at: u32,
    /// the bytes of its constant data
    pub constant_bytes: u32,
    /// the private memory of a lane, in bytes
    pub scratch_bytes: u32,
    /// `kHas...`
    pub flags: u32,
}

/// `flags`: a fragment is run once a sample.
pub const PER_SAMPLE: u32 = 64;
/// `flags`: its tests come before it.
pub const EARLY_TESTS: u32 = 128;

/// One side of a branch, or a loop's body, not yet closed. Every jump out of it goes to one place, its end.
#[derive(Clone, Copy)]
struct Side {
    kind: Kind,
    body: u32,
    goes_on: u32,
}
#[derive(Clone, Copy, PartialEq)]
enum Kind {
    Then,
    Otherwise,
    Turn,
}
const NOWHERE: u32 = 0;   // (the header is there)

impl Side {
    /// The jump to `to` noted: false when another went elsewhere.
    fn goes(&mut self, to: u32) -> bool {
        let same = self.goes_on == NOWHERE || self.goes_on == to;
        self.goes_on = to;
        same
    }
    fn closes(&self, at: u32) -> bool {
        self.goes_on == NOWHERE || self.goes_on == at
    }
}

fn width(bytes: u32) -> bool {
    matches!(bytes, 1 | 2 | 4)
}
/// Where a texture is read: one coordinate at least, and a direction whole.
fn placed(flags: u32, xyz: &[u32]) -> bool {
    const CUBE: u32 = 4;
    xyz[0] != NONE && (flags >> 4 & 7 != CUBE || (xyz[1] != NONE && xyz[2] != NONE))
}

/// Whether the numbers of an instruction that is no branch are ones it may have.
fn numbers(op: Op, a: &[u32]) -> bool {
    const LAST_ATOMIC: u32 = 12;
    const LAST_REDUCTION: u32 = 12;
    const LAST_SCAN: u32 = 2;
    const FLAT: u32 = 2;
    match op {
        Op::LoadUboConst => a[1] < BUFFERS && width(a[3]),
        Op::LoadUbo | Op::LoadSsbo => a[1] < BUFFERS && width(a[4]),
        Op::StoreSsbo => a[0] < BUFFERS && width(a[3]),
        Op::LoadShared | Op::LoadScratch | Op::LoadConstData => width(a[3]),
        Op::StoreShared | Op::StoreScratch => width(a[2]),
        Op::SsboSize => a[1] < BUFFERS,
        Op::SsboAtomic => a[1] <= LAST_ATOMIC && a[2] < BUFFERS,
        Op::SharedAtomic => a[1] <= LAST_ATOMIC,
        Op::System => a[1] < SYSTEMS,
        Op::Attribute => a[1] < ATTRIBUTES * 4,
        Op::Varying | Op::VaryingAt => a[1] < VARYINGS * 4 && a[2] <= FLAT,
        Op::Output => a[0] < out::ALL,
        Op::Target => a[1] < COLORS && a[2] < 4,
        Op::QuadSwap => (1..=3).contains(&a[2]),
        Op::Reduce => a[2] <= LAST_SCAN && a[3] <= LAST_REDUCTION,
        Op::Tex => a[4] < TEXTURES && a[5] < TEXTURES && placed(a[6], &a[7..]),
        Op::TexSize => a[3] < TEXTURES,
        Op::TexLod => a[2] < TEXTURES && a[3] < TEXTURES && placed(a[4], &a[5..]),
        Op::TexLevels | Op::TexSamples => a[1] < TEXTURES,
        Op::ImageLoad => a[4] < TEXTURES && a[5] != NONE,
        Op::ImageStore => a[0] < TEXTURES && a[1] != NONE,
        Op::ImageSize => a[3] < TEXTURES,
        _ => true,
    }
}

impl<'a> Program<'a> {
    /// The program `words` start with, verified: whatever they are, a file's or another program's.
    pub fn open(words: &'a [u32]) -> Result<Program<'a>, Refusal> {
        let bad = |fault, at| Err(Refusal { fault, at });
        let Some(&[magic, version, all, slots, main_at, constant_at, constant_bytes, scratch_bytes, flags, _]) =
            words.first_chunk::<HEADER>()
        else {
            return bad(Fault::Header, 0);
        };
        if magic != MAGIC {
            return bad(Fault::Header, 0);
        }
        if version != VERSION {
            return bad(Fault::Version, version);
        }
        if all as usize > words.len() || slots == 0 || slots > 1 << 16 || scratch_bytes > 1 << 20 {
            return bad(Fault::Sizes, 0);
        }
        if (constant_at as usize) < HEADER || constant_at > all || constant_bytes.div_ceil(4) > all - constant_at {
            return bad(Fault::Constants, 0);
        }
        if main_at as usize <= HEADER || main_at >= constant_at {
            return bad(Fault::Start, 0);
        }
        let words = &words[..all as usize];
        let program = Program { words, slots, main_at, constant_at, constant_bytes, scratch_bytes, flags };
        program.verified()
    }

    fn verified(self) -> Result<Program<'a>, Refusal> {
        let bad = |fault, at| Err(Refusal { fault, at });
        let mut sides = [Side { kind: Kind::Then, body: 0, goes_on: NOWHERE }; DEPTH];
        let (mut depth, mut ended, mut started) = (0usize, false, false);
        let mut at = HEADER as u32;
        while at < self.constant_at {
            let Some(i) = self.instruction(at) else {
                return bad(Fault::Instruction, at);
            };
            let (a, next) = (i.args, at + 1 + i.args.len() as u32);
            if at == self.main_at {
                started = true;
                if !ended || depth != 0 {
                    return bad(Fault::NoEndBefore, at);
                }
            }
            ended = i.op == Op::End;
            if ended && depth != 0 {
                return bad(Fault::EndInside, at);
            }
            for (&v, &letter) in a.iter().zip(i.op.signature()) {
                let slot = matches!(letter, b'd' | b's') || (matches!(letter, b'o' | b'e') && v != NONE);
                if slot && v >= self.slots {
                    return bad(Fault::Slot, at);
                }
                // (that it is an instruction's own place comes with the side it closes)
                if letter == b'j' && (v >= self.constant_at || (v as usize) < HEADER) {
                    return bad(Fault::Jump, at);
                }
            }
            let ok = match i.op {
                Op::If | Op::Loop if depth == DEPTH => false,
                Op::If => {
                    sides[depth] = Side { kind: Kind::Then, body: next, goes_on: a[1] };
                    depth += 1;
                    true
                }
                Op::Loop => {
                    sides[depth] = Side { kind: Kind::Turn, body: next, goes_on: NOWHERE };
                    depth += 1;
                    true
                }
                Op::Else => match sides[..depth].last_mut() {
                    Some(s) if s.kind == Kind::Then && s.closes(at) => {
                        *s = Side { kind: Kind::Otherwise, body: next, goes_on: a[0] };
                        true
                    }
                    _ => false,
                },
                Op::EndIf => match sides[..depth].split_last_mut() {
                    Some((s, outer)) if s.kind != Kind::Turn && s.closes(at) => {
                        depth -= 1;
                        // (its own place, which is no jump, or the end of what the whole branch is in)
                        a[0] == at || outer.last_mut().is_some_and(|o| o.goes(a[0]))
                    }
                    _ => false,
                },
                Op::EndLoop => match sides[..depth].last() {
                    Some(s) if s.kind == Kind::Turn && s.closes(at) && a[0] == s.body => {
                        depth -= 1;
                        true
                    }
                    _ => false,
                },
                Op::Break | Op::Continue => sides[..depth].iter().any(|s| s.kind == Kind::Turn),
                op => numbers(op, a),
            };
            if !ok {
                return bad(Fault::Numbers, at);
            }
            at = next;
        }
        if !started {
            return bad(Fault::Start, 0);
        }
        if ended { Ok(self) } else { bad(Fault::NoEnd, 0) }
    }

    /// The instruction at `at`; none past the last, or where there is no whole one.
    fn instruction(&self, at: u32) -> Option<Instruction<'a>> {
        let code = &self.words[..self.constant_at as usize];
        let &first = code.get(at as usize)?;
        let op = Op::numbered(first & 0xffff)?;
        let n = op.signature().len();
        let args = code.get(at as usize + 1..)?.get(..n)?;
        (first >> 16 == n as u32 + 1).then_some(Instruction { op, at, args })
    }

    /// The instructions, in order.
    pub fn instructions(&self) -> impl Iterator<Item = Instruction<'a>> + 'a {
        let (program, mut at) = (*self, HEADER as u32);
        core::iter::from_fn(move || {
            let i = program.instruction(at)?;
            at += 1 + i.args.len() as u32;
            Some(i)
        })
    }
    /// Whether an `Else` is at `at`: where an `If` goes on when it is not taken.
    pub fn is_else(&self, at: u32) -> bool {
        self.instruction(at).is_some_and(|i| i.op == Op::Else)
    }
    /// The constant data, the last word filled with zeros.
    pub fn constants(&self) -> &'a [u32] {
        &self.words[self.constant_at as usize..][..self.constant_bytes.div_ceil(4) as usize]
    }
    /// The words it is made of, header and all.
    pub fn words(&self) -> &'a [u32] {
        self.words
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// A program of `before` (its end is added) and `main`, an instruction a tuple. A jump is written as the number of
    /// main's instruction it goes to.
    pub(crate) fn program(before: &[(Op, &[u32])], main: &[(Op, &[u32])], slots: u32, constants: &[u32]) -> Vec<u32> {
        let mut w = vec![0u32; HEADER];
        let put = |w: &mut Vec<u32>, op: Op, a: &[u32]| {
            w.push(op as u32 | (a.len() as u32 + 1) << 16);
            w.extend(a);
        };
        for &(op, a) in before {
            put(&mut w, op, a);
        }
        put(&mut w, Op::End, &[]);
        let main_at = w.len() as u32;
        let mut places = vec![];
        let mut at = main_at;
        for (_, a) in main {
            places.push(at);
            at += 1 + a.len() as u32;
        }
        for &(op, a) in main {
            let a: Vec<u32> =
                a.iter().zip(op.signature()).map(|(&v, &s)| if s == b'j' { places[v as usize] } else { v }).collect();
            put(&mut w, op, &a);
        }
        let constant_at = w.len() as u32;
        w.extend(constants);
        let words = w.len() as u32;
        w[..HEADER].copy_from_slice(&[MAGIC, VERSION, words, slots, main_at, constant_at, 4 * constants.len() as u32, 0, 0, 0]);
        w
    }

    #[test]
    fn a_program_is_read_back() {
        let w = program(&[(Op::Const, &[0, 7])], &[(Op::Mov, &[1, 0]), (Op::End, &[])], 2, &[1, 2]);
        let p = Program::open(&w).unwrap();
        let ops: Vec<Op> = p.instructions().map(|i| i.op).collect();
        assert_eq!(ops, [Op::Const, Op::End, Op::Mov, Op::End]);
        assert_eq!(p.constants(), [1, 2]);
    }

    #[test]
    fn branches_close_where_they_say() {
        let main: &[(Op, &[u32])] = &[
            (Op::Loop, &[]),
            (Op::If, &[0, 3]),
            (Op::Break, &[]),
            (Op::EndIf, &[4]),
            (Op::EndLoop, &[1]),
            (Op::End, &[]),
        ];
        let w = program(&[], main, 1, &[]);
        assert!(Program::open(&w).is_ok());
        // the loop's end going anywhere but to its first instruction
        let mut other = main.to_vec();
        other[4] = (Op::EndLoop, &[0]);
        let refusal = Program::open(&program(&[], &other, 1, &[])).unwrap_err();
        assert_eq!(refusal.fault, Fault::Numbers);
    }

    #[test]
    fn what_is_cut_short_is_refused() {
        let w = program(&[(Op::Const, &[0, 7])], &[(Op::Mov, &[1, 0]), (Op::End, &[])], 2, &[]);
        for n in 0..w.len() {
            assert!(Program::open(&w[..n]).is_err(), "{n} words");
        }
        let mut late = w.clone();
        let at = w.len() - 3;
        late[at] = 2;   // (a slot past the last)
        assert_eq!(Program::open(&late).unwrap_err().fault, Fault::Slot);
    }
}
