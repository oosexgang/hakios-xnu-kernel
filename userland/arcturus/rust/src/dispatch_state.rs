//! A dispatch's grid and threadgroup held against what Metal lets them be, for every way a dispatch is carried out.
//! `core/dispatch_state.cpp` has the C++ and the sentence for each refusal.

/// The most threads of a threadgroup, and of a side of one (compute.hpp: `kMaxLocalThreads`).
pub const MOST_THREADS: u32 = 1024;
/// The most bytes of its memory (compute.hpp: `kMaxSharedBytes`).
pub const MOST_SHARED: u32 = 32 * 1024;

/// A dispatch (dispatch_state.hpp: `State`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct State {
    pub groups: [u32; 3],
    pub local: [u32; 3],
    pub fixed: [u32; 3],
    pub shared: u32,
    pub is: u32,
}
const INDIRECT: u32 = 1;
const FIXED: u32 = 2;

/// Why it may not be (dispatch_state.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum What {
    Nothing,
    NoGroups,
    Side,
    Grid,
    Threads,
    FixedSize,
    Shared,
}

/// What refused it, and the numbers its sentence is made of.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Refusal {
    pub what: What,
    pub pad: u32,
    pub n: [u64; 6],
}

impl Refusal {
    /// Nothing did.
    pub const NONE: Self = Self { what: What::Nothing, pad: 0, n: [0; 6] };

    #[cold]
    fn new<const N: usize>(what: What, numbers: [u64; N]) -> Self {
        let mut n = [0; 6];
        n[..N].copy_from_slice(&numbers);
        Self { what, pad: 0, n }
    }
}

/// Whether the dispatch may be.
pub fn check(s: &State) -> Result<(), Refusal> {
    let direct = s.is & INDIRECT == 0;
    for (axis, (&groups, &local)) in (0..).zip(s.groups.iter().zip(&s.local)) {
        if direct && groups == 0 {
            return Err(Refusal::new(What::NoGroups, [axis]));
        }
        if !(1..=MOST_THREADS).contains(&local) {
            return Err(Refusal::new(What::Side, [local.into(), axis]));
        }
        let along = u64::from(groups) * u64::from(local);
        if direct && along > u32::MAX.into() {
            return Err(Refusal::new(What::Grid, [along, axis]));
        }
    }
    // (each is 1024 at most by now)
    let threads: u32 = s.local.iter().product();
    if threads > MOST_THREADS {
        return Err(Refusal::new(What::Threads, [threads.into()]));
    }
    if s.is & FIXED != 0 && s.fixed != s.local {
        let ([a, b, c], [x, y, z]) = (s.fixed.map(u64::from), s.local.map(u64::from));
        return Err(Refusal::new(What::FixedSize, [a, b, c, x, y, z]));
    }
    if s.shared > MOST_SHARED {
        return Err(Refusal::new(What::Shared, [s.shared.into()]));
    }
    Ok(())
}
