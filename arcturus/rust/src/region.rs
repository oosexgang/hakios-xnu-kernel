//! A region of a texture and the rows a program has for it or wants of it, held against what the texture is.
//! `core/region.cpp` has the C++ and the sentence for each refusal.

use crate::layout;

/// The region and its texture (region.hpp: `State`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct State {
    pub bytes_per_row: u64,
    pub bytes_per_image: u64,
    pub is: u32,
    pub level: u32,
    pub levels: u32,
    pub slices: u32,
    pub width: u32,
    pub height: u32,
    pub x: u32,
    pub y: u32,
    pub z: u32,
    pub w: u32,
    pub h: u32,
    pub d: u32,
    pub block_w: u32,
    pub block_h: u32,
    pub bytes: u32,
    pub unused: u32,
}
const NOT_EMPTY: u32 = 1;
const SLICES: u32 = 2;
const PLACE: u32 = 4;
const IMAGES: u32 = 8;
const WHOLE_ROWS: u32 = 16;

/// Why it may not be (region.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum Refusal {
    Fine,
    Empty,
    Slices,
    Level,
    Outside,
    Blocks,
    Row,
    Image,
}

/// Whether `size` texels from `at` are within `all`, whether they are whole blocks (the last may be cut by the edge), and how many.
struct Side {
    inside: bool,
    whole: bool,
    blocks: u64,
}

fn side(at: u32, size: u32, all: u32, block: u32) -> Side {
    let end = u64::from(at) + u64::from(size);
    Side {
        inside: end <= u64::from(all),
        whole: at.is_multiple_of(block) && (size.is_multiple_of(block) || end == u64::from(all)),
        blocks: u64::from(size).div_ceil(u64::from(block)),
    }
}

impl State {
    fn asks(&self, what: u32) -> bool {
        self.is & what != 0
    }

    /// What of that which is asked of it is not so, the first found.
    pub fn check(&self) -> Refusal {
        if self.asks(NOT_EMPTY) && (self.w == 0 || self.h == 0 || self.d == 0) {
            return Refusal::Empty;
        }
        if self.asks(SLICES) && (self.d == 0 || u64::from(self.z) + u64::from(self.d) > u64::from(self.slices)) {
            return Refusal::Slices;
        }
        let across = side(self.x, self.w, self.width, self.block_w);
        let down = side(self.y, self.h, self.height, self.block_h);
        let row = across.blocks * u64::from(self.bytes);
        if self.asks(PLACE) {
            if self.level >= self.levels {
                return Refusal::Level;
            }
            if !across.inside || !down.inside {
                return Refusal::Outside;
            }
            if !across.whole || !down.whole {
                return Refusal::Blocks;
            }
            if down.blocks > 1 && self.bytes_per_row < row {
                return Refusal::Row;
            }
        }
        if self.asks(IMAGES) {
            let whole = self.asks(WHOLE_ROWS);
            let last = if whole { self.bytes_per_row } else { row };
            let short = match layout::reach(down.blocks, last, self.bytes_per_row, 1, 0) {
                Some(image) => self.d > 1 && self.bytes_per_image < image,
                None => self.d > 1 || !whole,
            };
            if short {
                return Refusal::Image;
            }
        }
        Refusal::Fine
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// All of an 8 x 6 level of 4 x 4 blocks, two slices of three.
    const ALL: State = State {
        bytes_per_row: 32,
        bytes_per_image: 64,
        is: NOT_EMPTY | SLICES | PLACE | IMAGES,
        level: 0,
        levels: 1,
        slices: 3,
        width: 8,
        height: 6,
        x: 0,
        y: 0,
        z: 1,
        w: 8,
        h: 6,
        d: 2,
        block_w: 4,
        block_h: 4,
        bytes: 16,
        unused: 0,
    };

    #[test]
    fn each_refusal_has_its_reason() {
        assert_eq!(ALL.check(), Refusal::Fine);
        assert_eq!(State { h: 0, ..ALL }.check(), Refusal::Empty);
        assert_eq!(State { z: 2, ..ALL }.check(), Refusal::Slices);
        assert_eq!(State { z: u32::MAX, ..ALL }.check(), Refusal::Slices);
        assert_eq!(State { level: 1, ..ALL }.check(), Refusal::Level);
        assert_eq!(State { x: 4, ..ALL }.check(), Refusal::Outside);
        assert_eq!(State { x: u32::MAX, ..ALL }.check(), Refusal::Outside);
        assert_eq!(State { h: 5, ..ALL }.check(), Refusal::Blocks);
        assert_eq!(State { bytes_per_row: 31, ..ALL }.check(), Refusal::Row);
        assert_eq!(State { bytes_per_image: 63, ..ALL }.check(), Refusal::Image);
        assert_eq!(State { bytes_per_row: u64::MAX, ..ALL }.check(), Refusal::Image);
    }

    #[test]
    fn one_row_and_one_image_need_no_distance() {
        assert_eq!(State { h: 4, bytes_per_row: 0, ..ALL }.check(), Refusal::Fine);
        assert_eq!(State { d: 1, bytes_per_image: 0, ..ALL }.check(), Refusal::Fine);
    }

    #[test]
    fn the_last_row_is_whole_where_that_is_asked() {
        let wide = State { bytes_per_row: 40, bytes_per_image: 72, ..ALL };
        assert_eq!(wide.check(), Refusal::Fine);
        assert_eq!(State { is: ALL.is | WHOLE_ROWS, ..wide }.check(), Refusal::Image);
    }
}
