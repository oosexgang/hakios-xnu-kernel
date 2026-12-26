//! A dispatch, a run of its threadgroups at a time: which thread each lane is, the kernel over them, and the turns its batches
//! take at a barrier. `cpu/groups.cpp` has the C++, and the two leave the same bytes.

use crate::exec::LANES;
use crate::ffi::Team;
use crate::program::system;

/// What is dispatched (groups.hpp: `Dispatch`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Shape {
    /// the numbers of the pipeline the kernel reads, a bit each
    pub systems: u64,
    /// threadgroups: none is 0
    pub groups: [u32; 3],
    /// and the threads of one
    pub local: [u32; 3],
    /// a group's memory
    pub shared_bytes: u32,
    /// lanes that look at each other: a batch is one group's alone
    pub crosses: u32,
}
/// How it is cut up (groups.hpp: `Plan`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Plan {
    /// batches where they are `packed`, else groups
    pub work: u64,
    /// as many of those as are worth a worker's while
    pub share: u32,
    /// the batches of a group that wait for each other
    pub together: u32,
    /// the batches of a group
    pub per_group: u32,
    /// small groups that keep nothing of their own share a batch
    pub packed: bool,
}

/// A place in three sides, the first the quickest.
#[derive(Clone, Copy)]
struct Place([u32; 3]);
impl Place {
    fn of(n: u64, [x, y, _]: [u32; 3]) -> Self {
        let (x, y) = (u64::from(x), u64::from(y));
        Place([(n % x) as u32, (n / x % y) as u32, (n / x / y) as u32])
    }
    #[inline(always)]
    fn next(&mut self, [x, y, _]: [u32; 3]) {
        let p = &mut self.0;
        p[0] += 1;
        if p[0] == x {
            p[0] = 0;
            p[1] += 1;
            if p[1] == y {
                p[1] = 0;
                p[2] = p[2].wrapping_add(1);
            }
        }
    }
}

impl Shape {
    fn threads(&self) -> u32 {
        self.local[0] * self.local[1] * self.local[2]
    }
    /// The numbers of the pipeline that are the same for all of it.
    fn still(&self, s: &mut [[u32; LANES]]) {
        for a in 0..3 {
            s[system::GROUPS + a] = [self.groups[a]; LANES];
            s[system::SIZE + a] = [self.local[a]; LANES];
        }
        s[system::SUBGROUPS] = [self.threads().div_ceil(LANES as u32); LANES];
    }
    /// Those of `count` lanes: the threads from `first` of group `group` on, and of the groups after it. What the kernel does not
    /// read is left as it is.
    fn fill(&self, s: &mut [[u32; LANES]], group: u64, first: u32, count: usize) {
        let threads = self.threads();
        let reads = |n: usize| self.systems >> n & 1 != 0;
        let any = |n: usize| reads(n) || reads(n + 1) || reads(n + 2);
        if any(system::LOCAL) {
            let mut t = Place::of(first.into(), self.local);
            let [x, y, z, ..] = &mut s[system::LOCAL..] else { return };
            for ((x, y), z) in x.iter_mut().zip(y).zip(z).take(count) {
                [*x, *y, *z] = t.0;
                t.next(self.local);
                if t.0[2] == self.local[2] {
                    t = Place([0; 3]);
                }
            }
        }
        if any(system::GROUP) || reads(system::LOCAL_INDEX) {
            let (mut g, mut index) = (Place::of(group, self.groups), first);
            let [at, x, y, z, ..] = &mut s[system::LOCAL_INDEX..] else { return };
            for (((at, x), y), z) in at.iter_mut().zip(x).zip(y).zip(z).take(count) {
                ([*x, *y, *z], *at) = (g.0, index);
                index += 1;
                if index == threads {
                    index = 0;
                    g.next(self.groups);
                }
            }
        }
        s[system::SUBGROUP][..count].fill(first / LANES as u32);
    }
}

/// The groups (batches) from `first` up to `last` of the work of `plan`. `fresh`: `team` has not run for this dispatch.
pub(crate) fn run(d: &Shape, plan: &Plan, first: u64, last: u64, team: &mut Team, fresh: bool) {
    if fresh {
        (0..plan.together as usize).for_each(|b| team.begin(b, |s| d.still(s)));
    }
    let (threads, lanes) = (d.threads(), LANES as u32);
    if plan.packed {
        let all = d.groups.iter().fold(u64::from(threads), |all, n| all.wrapping_mul((*n).into()));
        for w in first..last {
            let from = w * u64::from(lanes);
            let count = (all - from).min(lanes.into()) as usize;
            d.fill(team.systems(0), from / u64::from(threads), (from % u64::from(threads)) as u32, count);
            team.start(0, count);
            team.run(0);
        }
        return;
    }
    // (a group of one batch goes on at its barriers: there is nobody to wait for)
    let turns = plan.together > 1;
    for w in first..last {
        team.clear_shared();
        for b in 0..plan.per_group {
            let from = b * lanes;
            let count = (threads - from).min(lanes) as usize;
            let mine = if turns { b as usize } else { 0 };
            d.fill(team.systems(mine), w, from, count);
            team.start(mine, count);
            while !turns && !team.run(mine) {}
        }
        // each as far as the barrier all wait at
        let mut waiting = if turns { u32::MAX >> (32 - plan.per_group.min(32)) } else { 0 };
        while waiting != 0 {
            let these = waiting;
            for b in (0..32).filter(|b| these >> b & 1 != 0) {
                if team.run(b) {
                    waiting &= !(1 << b);
                }
            }
        }
    }
}
