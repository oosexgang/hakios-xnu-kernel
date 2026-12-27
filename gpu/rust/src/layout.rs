//! Where a texture's bytes lie: the pitch, the levels, the planes and the whole of it, and how much of a program's memory a
//! copy reaches. `core/layout.cpp` says where each rule comes from: fdl6_layout for what the texture unit is told of, this
//! driver's own for the rest.
//!
//! No size overflows here: one that is more than 64 bits hold is `u64::MAX`, for which there is no memory.

/// What the layout asks of a format (texture.hpp: `FormatInfo`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Format {
    /// a pixel's bytes, or a block's
    pub bytes: u32,
    /// a block's texels across, 1 for a format without blocks
    pub block_w: u32,
    /// and down
    pub block_h: u32,
    /// not 0: a depth format, tiled
    pub depth: u32,
    /// not 0: with a stencil plane
    pub stencil: u32,
}

/// One mip level of a linear texture, or of a depth texture.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Level {
    /// its first byte in the texture
    pub offset: u64,
    /// a row's bytes
    pub pitch: u64,
    /// its texels across
    pub width: u32,
    /// and down
    pub height: u32,
}

/// A depth or a stencil plane: a row's bytes and all of its.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Plane {
    /// a row's bytes
    pub pitch: u64,
    /// the plane's
    pub bytes: u64,
}

const PAGE: u64 = 4096;

/// The first multiple of `to` that `v` does not exceed.
fn up(v: u64, to: u64) -> u64 {
    v.div_ceil(to).saturating_mul(to)
}

/// `v` texels of a texture as its level `level` has them.
fn minified(v: u32, level: u32) -> u32 {
    v.checked_shr(level).unwrap_or(0).max(1)
}

/// The levels of a texture there can be: they are all of one texel from the 32nd on.
const LEVELS: u32 = 32;

impl Format {
    fn blocks_down(&self, height: u32) -> u64 {
        height.div_ceil(self.block_h).into()
    }

    /// A row's bytes in a texture `width` texels across: whole 64s of pixels, or of blocks.
    pub fn pitch(&self, width: u32) -> u64 {
        let bytes = u64::from(self.bytes);
        up(u64::from(width.div_ceil(self.block_w)) * bytes, 64 * bytes)
    }

    /// Level `level` of the `levels` of a linear texture: the pitch the first one's halved and aligned again, the rows the
    /// level's own, but the last level's to a multiple of 4.
    pub fn level(&self, width: u32, height: u32, levels: u32, level: u32) -> Level {
        let pitch0 = self.pitch(width);
        let at = |l: u32| (up((pitch0 >> l).max(1), 64 * u64::from(self.bytes)), minified(height, l));
        let last = level.min(LEVELS - 1);
        let offset = (0..last).fold(0u64, |offset, l| {
            let (pitch, h) = at(l);
            let down = self.blocks_down(h);
            let rows = if l + 1 == levels { up(down, 4) } else { down };
            offset.saturating_add(rows.saturating_mul(pitch))
        });
        let (pitch, height) = at(last);
        Level { offset, pitch, width: minified(width, last), height }
    }

    /// Level `level` of a depth texture: each a tiled plane of its own, one after another.
    pub fn depth_level(&self, width: u32, height: u32, level: u32) -> Level {
        let last = level.min(LEVELS - 1);
        let plane = |l| depth_plane(self.bytes, minified(width, l), minified(height, l), 1);
        let offset = (0..last).fold(0u64, |offset, l| offset.saturating_add(plane(l).bytes));
        Level { offset, pitch: plane(last).pitch, width: minified(width, last), height: minified(height, last) }
    }

    /// All of a texture's bytes, whole pages: its levels, and after a depth format's the first level's stencil plane.
    pub fn texture(&self, width: u32, height: u32, levels: u32) -> u64 {
        let levels = levels.max(1);
        if self.depth != 0 || self.stencil != 0 {
            let last = self.depth_level(width, height, levels - 1);
            let stencil = if self.stencil != 0 { stencil_plane(width, height, 1).bytes } else { 0 };
            last.offset.saturating_add(depth_plane(self.bytes, last.width, last.height, 1).bytes).saturating_add(stencil)
        } else {
            let last = self.level(width, height, levels, levels - 1);
            up(last.offset.saturating_add(up(self.blocks_down(last.height), 4).saturating_mul(last.pitch)), PAGE)
        }
    }
}

/// A depth plane of `samples` samples a pixel, side by side: the pitch in whole 64s of pixels, the rows of 16, whole pages.
pub fn depth_plane(bytes: u32, width: u32, height: u32, samples: u32) -> Plane {
    let cpp = u64::from(bytes) * u64::from(samples);
    let pitch = up(u64::from(width).saturating_mul(cpp), cpp.saturating_mul(64));
    Plane { pitch, bytes: up(up(height.into(), 16).saturating_mul(pitch), PAGE) }
}

/// A stencil plane, a byte a sample.
pub fn stencil_plane(width: u32, height: u32, samples: u32) -> Plane {
    let (across, down) = if samples > 1 { (256, 16) } else { (128, 32) };
    let pitch = up(u64::from(width) * u64::from(samples), across);
    Plane { pitch, bytes: up(up(height.into(), down).saturating_mul(pitch), PAGE) }
}

/// The bytes from the first of `images` images `bytes_per_image` apart, each `rows` rows `bytes_per_row` apart, to the last
/// row's end, `row` bytes long. `None`: more than 64 bits hold.
pub fn reach(rows: u64, row: u64, bytes_per_row: u64, images: u64, bytes_per_image: u64) -> Option<u64> {
    if rows == 0 || images == 0 {
        return Some(0);
    }
    let before = (images - 1).checked_mul(bytes_per_image)?;
    before.checked_add((rows - 1).checked_mul(bytes_per_row)?)?.checked_add(row)
}

#[cfg(test)]
mod tests {
    use super::*;

    const RGBA8: Format = Format { bytes: 4, block_w: 1, block_h: 1, depth: 0, stencil: 0 };
    const ASTC_8X6: Format = Format { bytes: 16, block_w: 8, block_h: 6, depth: 0, stencil: 0 };
    const DEPTH_STENCIL: Format = Format { bytes: 4, block_w: 1, block_h: 1, depth: 1, stencil: 1 };

    #[test]
    fn known_layouts() {
        assert_eq!(RGBA8.pitch(100), 512);
        assert_eq!((RGBA8.texture(1, 1, 1), RGBA8.texture(64, 64, 1), RGBA8.texture(64, 64, 7)), (4096, 16384, 36864));
        assert_eq!(ASTC_8X6.pitch(100), 1024);
        // 128 x 32 of depth, and 128 x 32 of stencil
        assert_eq!(DEPTH_STENCIL.texture(100, 20, 1), 128 * 4 * 32 + 4096);
    }

    /// Every level lies past the one before it and inside the texture, whatever the size and the format.
    #[test]
    fn levels_lie_apart_and_inside() {
        for f in [RGBA8, ASTC_8X6, DEPTH_STENCIL] {
            for (w, h) in [(1, 1), (5, 3), (100, 30), (256, 256), (1179, 2556), (16384, 1), (1, 16384), (16384, 16384)] {
                let levels = u32::max(w, h).ilog2() + 1;
                let all = f.texture(w, h, levels);
                let mut end = 0;
                for l in 0..levels {
                    let at = if f.depth != 0 { f.depth_level(w, h, l) } else { f.level(w, h, levels, l) };
                    let row = u64::from(at.width.div_ceil(f.block_w)) * u64::from(f.bytes);
                    assert!(at.offset >= end && at.pitch >= row, "{f:?} {w} x {h} level {l}");
                    end = at.offset + (f.blocks_down(at.height) - 1) * at.pitch + row;
                }
                assert!(end <= all && all.is_multiple_of(PAGE));
            }
        }
    }

    #[test]
    fn no_size_ends_the_program() {
        for v in [0, 1, u32::MAX - 1, u32::MAX] {
            for f in [RGBA8, ASTC_8X6, DEPTH_STENCIL, Format { bytes: 16, ..RGBA8 }] {
                for levels in [0, 1, 15, 33, u32::MAX] {
                    f.texture(v, u32::MAX, levels);
                    f.level(u32::MAX, v, levels, levels);
                    f.depth_level(v, v, levels);
                }
                depth_plane(f.bytes, v, u32::MAX, u32::MAX);
                stencil_plane(u32::MAX, v, u32::MAX);
            }
        }
        assert_eq!(Format { bytes: 16, ..RGBA8 }.texture(u32::MAX, u32::MAX, 1), u64::MAX);
    }

    #[test]
    fn what_a_copy_reaches() {
        assert_eq!(reach(4, 10, 100, 1, 0), Some(310));
        assert_eq!(reach(4, 10, 100, 3, 1000), Some(2310));
        assert_eq!((reach(0, 10, 100, 3, 1000), reach(4, 10, 100, 0, 1000)), (Some(0), Some(0)));
        assert_eq!(reach(5, 1 << 62, 1 << 62, 1, 0), None);
        assert_eq!(reach(2, u64::MAX, 1, 1, 0), None);
        assert_eq!(reach(1, 1, u64::MAX, 3, u64::MAX), None);
    }
}
