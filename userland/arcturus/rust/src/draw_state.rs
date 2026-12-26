//! A draw's own state held against what Metal lets it be, for every way a draw is carried out. `core/draw_state.cpp` has the
//! C++ and the sentence for each refusal.

use crate::draw_packets::Viewport;

/// A rectangle of pixels (render.hpp: `Scissor`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Scissor {
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
}

/// A draw (draw_state.hpp: `State`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct State {
    pub viewport: Viewport,
    pub scissor: Scissor,
    pub bias: [f32; 3],
    pub primitive: u32,
    pub indices_at: u64,
    pub indices_length: u64,
    pub arguments_at: u64,
    pub arguments_length: u64,
    pub counted_at: u64,
    pub counted_length: u64,
    pub width: u32,
    pub height: u32,
    pub count: u32,
    pub instances: u32,
    pub index_type: u32,
    pub counting: u32,
    pub compare: u32,
    pub cull: u32,
    pub winding: u32,
    pub is: u32,
    pub faces: [[u32; 4]; 2],
}
const INDEXED: u32 = 1;
const INDIRECT: u32 = 2;
const COUNTER: u32 = 4;
const STENCIL: u32 = 8;
const HAS_STENCIL: u32 = 16;

/// What it draws into and from (draw_state.hpp: `Window`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Window {
    pub scissor: Scissor,
    pub drawn: Scissor,
    pub index_size: u32,
    pub max_indices: u32,
}

/// A colour's blend, in Metal's numbers (render.hpp: `ColorBlend`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Blend {
    pub enabled: bool,
    pub rgb_op: u32,
    pub alpha_op: u32,
    pub factors: [u32; 4],
    pub write_mask: u32,
}

/// Why it may not be (draw_state.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum What {
    Nothing,
    Compare,
    NoStencil,
    Face,
    Primitive,
    Arguments,
    NoVertices,
    NoInstances,
    Counting,
    NoCounter,
    Counter,
    IndexType,
    IndexOffset,
    FewIndices,
    Cull,
    Bias,
    NotFinite,
    Sides,
    Outside,
    NoHeight,
    PastTarget,
    WriteMask,
    WholeNumbers,
    Factor,
    Operation,
    NoSecond,
    Other,
}
/// It with its numbers.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Refusal {
    pub what: What,
    pub pad: u32,
    pub n: [u64; 6],
}
impl Refusal {
    /// None.
    pub const NONE: Self = Refusal { what: What::Nothing, pad: 0, n: [0; 6] };
}

#[cold]
fn no<const N: usize>(what: What, numbers: [u64; N]) -> Result<(), Refusal> {
    let mut r = Refusal { what, ..Refusal::NONE };
    for (to, from) in r.n.iter_mut().zip(numbers) {
        *to = from;
    }
    Err(r)
}

/// Whether `bytes` at `at`, a multiple of `each`, are inside `length`.
fn inside(at: u64, each: u64, bytes: u64, length: u64) -> bool {
    at.is_multiple_of(each) && length.checked_sub(at).is_some_and(|left| bytes <= left)
}

/// The pixels a viewport's `length` from `from` touches of a scissor's `size` at `at`, in a target of `most`: where, how many.
fn part(from: f64, length: f64, at: u32, size: u32, most: u32) -> (u32, u32) {
    let far = (from + length).min(most.into());
    // (up to a whole one; neither is below 0, and a cast rounds down)
    let whole = far as u32;
    let end = (at + size).min(whole + u32::from(f64::from(whole) < far));
    let start = at.max(from as u32);
    (start, end.saturating_sub(start))
}

/// Whether the draw may be; `window` is written only where it may.
pub fn check(s: &State, window: &mut Window) -> Result<(), Refusal> {
    if s.compare > 7 {
        return no(What::Compare, [s.compare.into()]);
    }
    if s.is & STENCIL != 0 {
        if s.is & HAS_STENCIL == 0 {
            return no(What::NoStencil, []);
        }
        if let Some(f) = s.faces.iter().find(|f| f.iter().any(|&n| n > 7)) {
            return no(What::Face, f.map(u64::from));
        }
    }
    if s.primitive > 4 {
        return no(What::Primitive, [s.primitive.into()]);
    }
    let (indexed, indirect) = (s.is & INDEXED != 0, s.is & INDIRECT != 0);
    if indirect {
        let words = if indexed { 5 } else { 4 };
        if !inside(s.arguments_at, 4, 4 * words, s.arguments_length) {
            return no(What::Arguments, [s.arguments_at, s.arguments_length, words]);
        }
    } else if s.count == 0 {
        return no(What::NoVertices, []);
    } else if s.instances == 0 {
        return no(What::NoInstances, []);
    }
    if s.counting > 2 {
        return no(What::Counting, [s.counting.into()]);
    }
    if s.counting != 0 {
        if s.is & COUNTER == 0 {
            return no(What::NoCounter, []);
        }
        if !inside(s.counted_at, 8, 8, s.counted_length) {
            return no(What::Counter, [s.counted_at, s.counted_length]);
        }
    }
    let (mut size, mut held) = (0, 0);
    if indexed {
        if s.index_type > 1 {
            return no(What::IndexType, [s.index_type.into()]);
        }
        size = 2 << s.index_type;
        if !inside(s.indices_at, size, 0, s.indices_length) {
            return no(What::IndexOffset, [s.indices_at, size]);
        }
        held = (s.indices_length - s.indices_at) / size;
        if !indirect && u64::from(s.count) > held {
            return no(What::FewIndices, [s.count.into(), held]);
        }
    }
    if s.cull > 2 || s.winding > 1 {
        return no(What::Cull, [s.cull.into(), s.winding.into()]);
    }
    if !s.bias.iter().all(|f| f.is_finite()) {
        return no(What::Bias, []);
    }
    let v = &s.viewport;
    if ![v.x, v.y, v.width, v.height, v.near, v.far].iter().all(|f| f.is_finite()) {
        return no(What::NotFinite, []);
    }
    if v.width <= 0.0 || v.height <= 0.0 {
        return no(What::Sides, [v.width.to_bits(), v.height.to_bits()]);
    }
    if v.x >= s.width.into() || v.y >= s.height.into() || v.x + v.width <= 0.0 || v.y + v.height <= 0.0 {
        let [x, y, width, height] = [v.x, v.y, v.width, v.height].map(f64::to_bits);
        return no(What::Outside, [x, y, width, height, s.width.into(), s.height.into()]);
    }
    let mut to = s.scissor;
    if to.width == 0 {
        to = Scissor { x: 0, y: 0, width: s.width, height: s.height };
    } else if to.height == 0 {
        return no(What::NoHeight, [to.width.into()]);
    } else if u64::from(to.x) + u64::from(to.width) > s.width.into() || u64::from(to.y) + u64::from(to.height) > s.height.into() {
        return no(What::PastTarget, [to.x, to.y, to.width, to.height, s.width, s.height].map(u64::from));
    }
    let (x, width) = part(v.x, v.width, to.x, to.width, s.width);
    let (y, height) = part(v.y, v.height, to.y, to.height, s.height);
    *window = Window { scissor: to, drawn: Scissor { x, y, width, height }, index_size: size as u32, max_indices: held.min(u32::MAX.into()) as u32 };
    Ok(())
}

/// Whether a colour may be blended so: into `floats`, by a stage that gives a `second` colour.
pub fn blend(b: &Blend, floats: bool, given: bool, second: bool) -> Result<(), Refusal> {
    if floats != given {
        return no(What::Other, [given.into()]);
    }
    if b.write_mask > 0xf {
        return no(What::WriteMask, [b.write_mask.into()]);
    }
    if !b.enabled {
        return Ok(());
    }
    if !floats {
        return no(What::WholeNumbers, []);
    }
    for (i, &factor) in (0..).zip(&b.factors) {
        match factor {
            0..=14 => {}
            // (Source1Color and on)
            15..=18 if second => {}
            15..=18 => return no(What::NoSecond, [i, factor.into()]),
            _ => return no(What::Factor, [i, factor.into()]),
        }
    }
    [b.rgb_op, b.alpha_op].into_iter().find(|&op| op > 4).map_or(Ok(()), |op| no(What::Operation, [op.into()]))
}

#[cfg(test)]
mod tests {
    use super::*;

    const WHOLE: Viewport = Viewport { x: 0.0, y: 0.0, width: 64.0, height: 32.0, near: 0.0, far: 1.0 };
    const DRAW: State = State {
        viewport: WHOLE,
        scissor: Scissor { x: 0, y: 0, width: 0, height: 0 },
        bias: [0.0; 3],
        primitive: 3,
        indices_at: 0,
        indices_length: 0,
        arguments_at: 0,
        arguments_length: 0,
        counted_at: 0,
        counted_length: 0,
        width: 64,
        height: 32,
        count: 3,
        instances: 1,
        index_type: 0,
        counting: 0,
        compare: 7,
        cull: 0,
        winding: 0,
        is: 0,
        faces: [[0; 4]; 2],
    };
    fn window(s: State) -> Result<Window, What> {
        let mut w = Window::default();
        check(&s, &mut w).map(|()| w).map_err(|r| r.what)
    }

    #[test]
    fn what_is_drawn_is_in_the_scissor_and_the_viewport() {
        let all = Scissor { x: 0, y: 0, width: 64, height: 32 };
        assert_eq!(window(DRAW), Ok(Window { scissor: all, drawn: all, ..Window::default() }));
        let part = Viewport { x: 10.5, y: -3.0, width: 20.2, height: 8.0, ..WHOLE };
        assert_eq!(window(State { viewport: part, ..DRAW }).map(|w| w.drawn), Ok(Scissor { x: 10, y: 0, width: 21, height: 5 }));
        // (apart from each other: nothing, and not all there is)
        let scissor = Scissor { x: 0, y: 0, width: 5, height: 5 };
        assert_eq!(window(State { viewport: part, scissor, ..DRAW }).map(|w| w.drawn.width), Ok(0));
        assert_eq!(window(State { viewport: Viewport { x: -64.0, ..WHOLE }, ..DRAW }), Err(What::Outside));
    }

    #[test]
    fn indices_are_in_their_buffer() {
        let indexed = State { is: INDEXED, indices_length: 9, indices_at: 2, ..DRAW };
        assert_eq!(window(indexed).map(|w| (w.index_size, w.max_indices)), Ok((2, 3)));
        assert_eq!(window(State { count: 4, ..indexed }), Err(What::FewIndices));
        assert_eq!(window(State { count: 4, is: INDEXED | INDIRECT, arguments_length: 20, ..indexed }).map(|w| w.max_indices), Ok(3));
        assert_eq!(window(State { indices_at: u64::MAX - 1, ..indexed }), Err(What::IndexOffset));
        assert_eq!(window(State { index_type: 1, ..indexed }), Err(What::IndexOffset));
    }

    #[test]
    fn a_second_colour_is_to_be_there() {
        let b = Blend { enabled: true, rgb_op: 0, alpha_op: 4, factors: [1, 15, 0, 14], write_mask: 15 };
        assert_eq!(blend(&b, true, true, true), Ok(()));
        assert_eq!(blend(&b, true, true, false).unwrap_err().n[..2], [1, 15]);
        assert_eq!(blend(&b, false, false, true).unwrap_err().what, What::WholeNumbers);
        assert_eq!(blend(&Blend { enabled: false, ..b }, false, false, false), Ok(()));
        assert_eq!(blend(&b, false, true, false).unwrap_err().what, What::Other);
    }
}
