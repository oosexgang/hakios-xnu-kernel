//! A copy between two textures, texel for texel, scaled, turned or a resolve, held against what the two are, for every way it is
//! carried out. `core/copy_state.cpp` has the C++ and the sentence for each refusal.

/// A rectangle of a slice (render.hpp: `BlitRect`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Rectangle {
    pub x: u32,
    pub y: u32,
    pub w: u32,
    pub h: u32,
    pub slice: u32,
}

/// One of the two (copy_state.hpp: `Side`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Side {
    pub format: u32,
    pub order: u32,
    pub bytes: u32,
    pub samples: u32,
    pub level: u32,
    pub levels: u32,
    pub slices: u32,
    pub width: u32,
    pub height: u32,
    pub is: u32,
    pub at: Rectangle,
}
const DEPTH: u32 = 1;
const PLANES: u32 = 2;
const BLOCKS: u32 = 4;
const COMPRESSED: u32 = 8;
const WHOLE: u32 = 16;
const FAR_AWAY: u32 = 32;

/// A copy (copy_state.hpp: `State`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct State {
    pub from: Side,
    pub to: Side,
    pub turn: u32,
    pub is: u32,
}
const LINEAR: u32 = 1;
const SAME: u32 = 2;
const HERE: u32 = 4;
const TILED_DEPTH: u32 = 8;

/// Why it may not be (copy_state.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum Refusal {
    Fine,
    Planes,
    Depth,
    Formats,
    Levels,
    Slices,
    Outside,
    Turn,
    Compressed,
    TurnedMore,
    IntoSamples,
    ScaledResolve,
    FilteredWhole,
    ScaledBlocks,
    Overlap,
    Unmapped,
}

impl Side {
    fn holds(&self) -> bool {
        let within = |at: u32, length: u32, of: u32| length != 0 && at.checked_add(length).is_some_and(|end| end <= of);
        within(self.at.x, self.at.w, self.width) && within(self.at.y, self.at.h, self.height)
    }
}

/// Whether two stretches, each inside a level, have a place in common.
fn meet(a: (u32, u32), b: (u32, u32)) -> bool {
    a.0 < b.0 + b.1 && b.0 < a.0 + a.1
}

/// What refuses the copy, [`Refusal::Fine`] where nothing does.
#[must_use]
pub fn check(s: &State) -> Refusal {
    let (a, b) = (&s.from, &s.to);
    let is = |bit: u32| s.is & bit != 0;
    let either = |bit: u32| (a.is | b.is) & bit != 0;
    if either(PLANES) {
        return Refusal::Planes;
    }
    if either(DEPTH) && is(TILED_DEPTH) {
        return Refusal::Depth;
    }
    if (a.format, a.order, a.bytes, a.is & DEPTH) != (b.format, b.order, b.bytes, b.is & DEPTH) {
        return Refusal::Formats;
    }
    if a.level >= a.levels || b.level >= b.levels {
        return Refusal::Levels;
    }
    if a.at.slice >= a.slices || b.at.slice >= b.slices {
        return Refusal::Slices;
    }
    if !a.holds() || !b.holds() {
        return Refusal::Outside;
    }
    // (a quarter turn lays a rectangle down on its side: that is the copy's own size, not a scale)
    let laid = match s.turn {
        0 | 2 | 4 | 5 => (a.at.w, a.at.h),
        1 | 3 => (a.at.h, a.at.w),
        _ => return Refusal::Turn,
    };
    let (scaled, turned) = (laid != (b.at.w, b.at.h), s.turn != 0);
    if either(COMPRESSED) && (a.level != 0 || b.level != 0 || is(LINEAR) || turned || scaled) {
        return Refusal::Compressed;
    }
    if turned && (scaled || is(LINEAR) || a.samples != 1) {
        return Refusal::TurnedMore;
    }
    if b.samples != 1 {
        return Refusal::IntoSamples;
    }
    if a.samples != 1 && scaled {
        return Refusal::ScaledResolve;
    }
    if is(LINEAR) && scaled && a.is & WHOLE != 0 {
        return Refusal::FilteredWhole;
    }
    if (scaled || turned) && a.is & BLOCKS != 0 {
        return Refusal::ScaledBlocks;
    }
    if is(SAME) && meet((a.at.x, a.at.w), (b.at.x, b.at.w)) && meet((a.at.y, a.at.h), (b.at.y, b.at.h)) {
        return Refusal::Overlap;
    }
    if is(HERE) && either(FAR_AWAY) {
        return Refusal::Unmapped;
    }
    Refusal::Fine
}
