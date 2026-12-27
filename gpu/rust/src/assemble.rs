//! From what a draw names to what is shaded and set up: its indices, each vertex once, the primitives they make; and the
//! vertices' outputs put where the setup reads them. `cpu/assemble.cpp` has the C++, and the two agree to the word.

use crate::ffi::turned;

const NONE: u32 = !0;

/// The indices `from`, 0 for those that are not there, and the least and the most of them that are not `restart`, the largest
/// of their type. The least is more than the most where there is none.
pub fn read<const N: usize>(from: &[[u8; N]], restart: u32, value: impl Fn([u8; N]) -> u32, out: &mut [u32]) -> [u32; 2] {
    let (there, missing) = out.split_at_mut(from.len().min(out.len()));
    let (mut low, mut high) = (NONE, 0);
    for (out, from) in there.iter_mut().zip(from) {
        let v = value(*from);
        *out = v;
        low = low.min(v);
        high = high.max(if v == restart { 0 } else { v });
    }
    if !missing.is_empty() {
        missing.fill(0);
        low = 0;
    }
    // (a restart is never the least but where there is nothing else)
    if low == restart { [NONE, 0] } else { [low, high] }
}

/// Each of `index` becomes its place among `vertices`, where each is once; how many those are. `places` is a word for each number
/// from the least to the most of `range`, or a table of a power of two, larger than there are indices.
pub fn once(index: &mut [u32], restart: u32, range: [u32; 2], places: &mut [u32], vertices: &mut [u32]) -> usize {
    places.fill(NONE);
    let direct = places.len() as u64 > u64::from(range[1].wrapping_sub(range[0]));
    let last = places.len().wrapping_sub(1);
    let mut n = 0;
    for index in index.iter_mut().filter(|index| **index != restart) {
        let v = *index;
        let mut at = v.wrapping_sub(range[0]) as usize;
        if !direct {
            at = v.wrapping_mul(0x9e37_79b1) as usize & last;
            while places[at] != NONE && vertices[places[at] as usize] != v {
                at = (at + 1) & last;
            }
        }
        if places[at] == NONE {
            places[at] = n as u32;
            vertices[n] = v;
            n += 1;
        }
        *index = places[at];
    }
    n
}

/// What `N` vertices each make, one after another, into the front of `out`: how many words.
fn each<const N: usize>(from: impl Iterator<Item = [u32; N]>, out: &mut [u32]) -> usize {
    let mut n = 0;
    for (to, v) in out.as_chunks_mut::<N>().0.iter_mut().zip(from) {
        *to = v;
        n += N;
    }
    n
}
/// The vertices of each primitive, the one that provokes first, the strip's odd triangles turned back round: how many words of
/// `out` they are. `kind` is an MTLPrimitiveType.
pub fn primitives(kind: u32, index: &[u32], restart: u32, out: &mut [u32]) -> usize {
    let mut n = 0;
    // (what a restart leaves of a primitive is none)
    for run in index.split(|v| *v == restart) {
        let out = &mut out[n..];
        n += match kind {
            0 => each(run.iter().map(|v| [*v]), out),
            1 => each(run.as_chunks::<2>().0.iter().copied(), out),
            2 => each(run.array_windows::<2>().copied(), out),
            3 => each(run.as_chunks::<3>().0.iter().copied(), out),
            _ => each(run.array_windows::<3>().enumerate().map(|(i, &[a, b, c])| if i & 1 == 0 { [a, b, c] } else { [a, c, b] }), out),
        };
    }
    n
}

/// The lanes of `from`, each a row of `to`: as many as `to` has room for.
pub fn keep(from: &[[u32; 32]], to: &mut [u32]) {
    let channels = from.len();
    if channels == 0 {
        return;
    }
    let count = (to.len() / channels).min(32);
    let (fours, rest) = from.as_chunks::<4>();
    for (k, four) in fours.iter().enumerate() {
        for i in (0..count).step_by(4) {
            let lanes = turned([0, 1, 2, 3].map(|c| [four[c][i], four[c][i + 1], four[c][i + 2], four[c][i + 3]]));
            for (j, lane) in lanes.iter().enumerate().take(count - i) {
                to[(i + j) * channels + 4 * k..][..4].copy_from_slice(lane);
            }
        }
    }
    for (c, row) in rest.iter().enumerate() {
        for (to, v) in to.chunks_exact_mut(channels).zip(row) {
            to[4 * fours.len() + c] = *v;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{keep, once, primitives, read};

    #[test]
    fn a_strip_begins_again_at_a_restart() {
        let index = [5, 6, 7, 8, 0xffff, 7, 6, 0xffff, 1, 2, 3];
        let mut out = [0; 33];
        assert_eq!(primitives(4, &index, 0xffff, &mut out), 9);
        assert_eq!(out[..9], [5, 6, 7, 6, 8, 7, 1, 2, 3]);
        assert_eq!(primitives(2, &index, 0xffff, &mut out), 12);
        assert_eq!(out[..12], [5, 6, 6, 7, 7, 8, 7, 6, 1, 2, 2, 3]);
        assert_eq!(primitives(3, &index, 0xffff, &mut out), 6);
        assert_eq!(primitives(1, &index, 0xffff, &mut out), 8);
        assert_eq!(primitives(0, &index, 0xffff, &mut out), 9);
    }

    #[test]
    fn a_vertex_is_shaded_once() {
        let raw = [[9, 0], [7, 0], [255, 255], [9, 0]];
        let mut index = [1; 5];
        assert_eq!(read(&raw, 0xffff, |b| u32::from(u16::from_le_bytes(b)), &mut index), [0, 9]);
        assert_eq!(index, [9, 7, 0xffff, 9, 0]);
        for room in [10, 8] {
            let (mut now, mut places, mut vertices) = (index, [0; 10], [0; 5]);
            assert_eq!(once(&mut now, 0xffff, [0, 9], &mut places[..room], &mut vertices), 3);
            assert_eq!((now, &vertices[..3]), ([0, 1, 0xffff, 0, 2], &[9, 7, 0][..]));
        }
        assert_eq!(read(&[[255, 255]; 2], 0xffff, |b| u32::from(u16::from_le_bytes(b)), &mut index[..2]), [!0, 0]);
    }

    #[test]
    fn lanes_become_rows() {
        let from: [[u32; 32]; 6] = core::array::from_fn(|c| core::array::from_fn(|i| (100 * c + i) as u32));
        let mut to = [7; 31];
        keep(&from, &mut to[..30]);
        assert_eq!(to[..12], [0, 100, 200, 300, 400, 500, 1, 101, 201, 301, 401, 501]);
        assert_eq!(to[24..], [4, 104, 204, 304, 404, 504, 7]);
    }
}
