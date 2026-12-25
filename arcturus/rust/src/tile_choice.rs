//! Whether a pass is drawn in tiles or straight into memory: from what it weighs, what its like weighed and what the GPU
//! took for that. `core/tile_choice.hpp` says what each of these is for, `core/tile_choice.cpp` has the C++ and the
//! measurements behind the numbers.

/// What a draw that reads its attachments weighs beyond one that does not.
const READING_WEIGHT: u32 = 8;
/// A target with both sides of this many pixels is a large one.
const LARGE_SIDE: u32 = 512;
/// The fewest draws for the times alone to put a pass in tiles.
const FEWEST: u32 = 4;
/// How many times below its peak a pass's like may be before the peak is let go.
const PEAK_HELD: u32 = 24;
/// The microseconds from which a pass in memory is a heavy one.
const HEAVY_US: f64 = 2000.0;
/// A heavy pass never seen in tiles is tried there once in as many times,
const PROBE_EVERY: u32 = 8;
/// and one that has been seen both ways goes the dearer way once in as many.
const RETRY_EVERY: u32 = 32;

/// A pass as it opens (tile_choice.hpp: `Pass`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Pass {
    pub bar: u32,
    pub tiles: u32,
    pub samples: u32,
    pub width: u32,
    pub height: u32,
    pub peak: u32,
    pub last: u32,
    pub is: u32,
}
const BOTH_ALWAYS: u32 = 1;
const PROMOTED: u32 = 2;

/// How it is recorded (tile_choice.hpp: `Way`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum Way {
    Light,
    Held,
    Tiles,
    Both,
}

/// The GPU's times of a pass's like, in memory and in tiles (tile_choice.hpp: `Times`).
#[derive(Clone, Copy, Debug, Default, PartialEq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Times {
    pub us: [f64; 2],
    pub runs: [u32; 2],
    pub asked: u32,
    pub pad: u32,
}

/// The most a pass's like weighed of late (tile_choice.hpp: `Peak`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Peak {
    pub weight: u32,
    pub below: u32,
}

/// What a pass of `draws` weighs, `reading` of them reading its attachments.
pub fn weight(draws: u32, reading: u32, bar: u32) -> u32 {
    if reading == 0 {
        return draws;
    }
    draws.wrapping_add(READING_WEIGHT.wrapping_mul(reading)).max(bar)
}

impl Pass {
    fn large(&self) -> bool {
        self.width.min(self.height) >= LARGE_SIDE && self.is & BOTH_ALWAYS == 0
    }

    /// The weight from which this pass is worth its tiles.
    pub fn own_bar(&self) -> u32 {
        match self.tiles {
            0..=16 if self.large() => self.bar.min(10),
            17..=64 if self.large() => self.bar.min(12),
            _ => self.bar,
        }
    }

    /// Whether the times of its like may put it in tiles below the bar.
    pub fn may_promote(&self) -> bool {
        let least = self.bar.min(FEWEST);
        self.samples <= 1 && self.last >= least && (self.peak == 0 || self.peak >= least)
    }

    /// How it is recorded, its draws not known yet.
    pub fn way(&self) -> Way {
        if self.is & PROMOTED != 0 {
            return Way::Tiles;
        }
        let (bar, large, seen) = (self.own_bar(), self.large(), self.peak != 0);
        if seen && (if large { self.peak <= 1 } else { self.peak < bar / 2 }) {
            Way::Light
        } else if self.is & BOTH_ALWAYS != 0 {
            Way::Both
        } else if self.last >= bar {
            Way::Tiles
        } else if seen && self.peak < bar && !large {
            Way::Held
        } else {
            Way::Both
        }
    }

    /// Whether one recorded both ways goes in tiles, `weight` known as it closes.
    pub fn tiles(&self, weight: u32) -> bool {
        weight >= self.own_bar() || self.samples > 1 || self.is & PROMOTED != 0
    }
}

/// The key of the times of a pass's like.
pub fn like_key(kind: u64, ordinal: u32, weight: u32) -> u64 {
    let tier = match weight {
        0..=2 => 0,
        3..=11 => 1,
        12..=35 => 2,
        _ => 3,
    };
    (kind.wrapping_mul(0x100_0000_01b3) ^ (u64::from(ordinal) << 10 | tier << 8 | 0xa5)) | 1
}

impl Times {
    /// Whether the times say tiles, whatever the pass weighs.
    pub fn verdict(&mut self) -> bool {
        if self.runs[0] < 2 {
            return false;
        }
        self.asked = self.asked.wrapping_add(1);
        let heavy = self.us[0] >= HEAVY_US;
        if self.runs[1] == 0 {
            return heavy && self.asked % PROBE_EVERY == 1;
        }
        let better = self.us[1] < if heavy { 0.95 } else { 0.85 } * self.us[0];
        if self.asked.is_multiple_of(RETRY_EVERY) {
            !better && heavy
        } else {
            better
        }
    }

    /// The same with no bar to go by, the times alone.
    pub fn prefers_tiles(&mut self) -> bool {
        self.asked = self.asked.wrapping_add(1);
        if self.runs[0] == 0 || self.runs[1] == 0 {
            return self.runs[0] != 0;
        }
        let [memory, tiles] = self.us;
        let better = tiles < memory;
        let ratio = if better { memory / tiles } else { tiles / memory };
        better != self.asked.is_multiple_of(if ratio > 1.5 { 64 } else { 16 })
    }

    /// One more time, `us` microseconds.
    pub fn timed(&mut self, tiles: bool, us: f64) {
        // (not a number is no time either)
        if us.is_nan() || us <= 0.0 {
            return;
        }
        let (average, runs) = (&mut self.us[usize::from(tiles)], &mut self.runs[usize::from(tiles)]);
        *average = if *runs == 0 || us < 0.5 * *average { us } else { 0.75 * *average + 0.25 * us };
        *runs = runs.wrapping_add(1);
    }
}

impl Peak {
    /// One more pass, of `weight`.
    pub fn weighed(&mut self, weight: u32) {
        self.below += 1;
        if weight >= self.weight || self.below >= PEAK_HELD {
            *self = Self { weight, below: 0 };
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const SCREEN: Pass = Pass { bar: 32, tiles: 38, samples: 1, width: 828, height: 1792, peak: 0, last: 0, is: 0 };

    #[test]
    fn a_pass_nothing_is_known_of_is_recorded_both_ways() {
        assert_eq!(SCREEN.way(), Way::Both);
        assert!(SCREEN.tiles(22) && !SCREEN.tiles(11));
    }

    #[test]
    fn a_large_target_grows_from_a_few_draws_without_being_held_in_memory() {
        assert_eq!(Pass { peak: 3, last: 3, ..SCREEN }.way(), Way::Both);
        assert_eq!(Pass { peak: 25, last: 25, ..SCREEN }.way(), Way::Tiles);
        let small = Pass { width: 200, height: 200, ..SCREEN };
        assert_eq!(Pass { peak: 3, last: 3, ..small }.way(), Way::Light);
        assert_eq!(Pass { peak: 25, last: 25, ..small }.way(), Way::Held);
        assert_eq!(Pass { peak: 40, last: 32, ..small }.way(), Way::Tiles);
    }

    #[test]
    fn a_draw_that_reads_its_target_puts_the_pass_in_tiles() {
        assert_eq!(weight(1, 0, 32), 1);
        assert!(SCREEN.tiles(weight(1, 1, 32)));
        assert_eq!(weight(20, 3, 32), 44);
    }

    #[test]
    fn the_peak_lasts_through_a_pause() {
        let mut p = Peak::default();
        p.weighed(90);
        (1..PEAK_HELD).for_each(|_| p.weighed(5));
        assert_eq!(p.weight, 90);
        p.weighed(5);
        assert_eq!(p, Peak { weight: 5, below: 0 });
    }

    #[test]
    fn a_heavy_pass_is_tried_in_tiles_and_stays_where_it_is_cheaper() {
        let mut t = Times::default();
        assert!(!t.verdict());
        t.timed(false, 9000.0);
        t.timed(false, 9000.0);
        assert!(t.verdict());
        assert!(!t.verdict());
        t.timed(true, 4000.0);
        assert!(t.verdict());
        t.timed(true, f64::NAN);
        assert_eq!(t.runs, [2, 1]);
    }
}
