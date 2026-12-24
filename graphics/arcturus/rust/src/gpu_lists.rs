//! The GPU's memory as lists: which of the buffers kept for a next time serves a request, which of them go when there are
//! too many, and what a submission tells the kernel it uses. Which memory it is, and the calls to the kernel, stay in
//! `src/gpu.cpp`.

/// A buffer kept for a next time (`include/arcturus-engine/gpu.hpp`: `PooledBo`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct Pooled {
    /// the kernel's name for it
    pub handle: u32,
    /// what it was asked for with
    pub flags: u32,
    /// its bytes
    pub size: u64,
    /// its address for the GPU
    pub iova: u64,
    /// its address here; only C++ goes there
    pub cpu: usize,
}

/// From this size on a buffer up to a quarter larger will do; below it only one of the very size.
const NEAR_ENOUGH: u64 = 65536;

/// The buffer of `pool` to take for `want` bytes with `flags`: one of the very size, the last put back first (its memory is
/// the likeliest to be in a cache still); else the smallest that is not much too large.
pub fn pick(pool: &[Pooled], want: u64, flags: u32) -> Option<usize> {
    let most = if want >= NEAR_ENOUGH { want.saturating_add(want >> 2) } else { want };
    let mut best: Option<(usize, u64)> = None;
    for (i, b) in pool.iter().enumerate().rev() {
        if b.flags != flags || b.size < want || b.size > most {
            continue;
        }
        if b.size == want {
            return Some(i);
        }
        if best.is_none_or(|(_, size)| b.size < size) {
            best = Some((i, b.size));
        }
    }
    best.map(|(i, _)| i)
}

/// How many of the oldest of `pool`, which holds `bytes`, go for it to be within `most_bytes` and `most` buffers.
pub fn surplus(pool: &[Pooled], mut bytes: u64, most_bytes: u64, most: usize) -> usize {
    let mut gone = 0;
    while let Some(b) = pool.get(gone) {
        if bytes <= most_bytes && pool.len() - gone <= most {
            break;
        }
        bytes = bytes.saturating_sub(b.size);
        gone += 1;
    }
    gone
}

/// A buffer a submission uses, as the kernel takes it (`struct drm_msm_gem_submit_bo`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct SubmitBo {
    /// read, written or both
    pub flags: u32,
    /// the kernel's name for it
    pub handle: u32,
    /// its address for the GPU
    pub presumed: u64,
}

/// `bos` with each buffer in it once, where it came first, with the flags of all its uses; the number that are left.
///
/// `table` is room to find them by: zeroes, a power of two of them and at least twice as many as there are buffers. With any
/// other the answer is the same and each buffer is looked for among all before it: a frame with hundreds of them spent
/// its time there.
pub fn merge(bos: &mut [SubmitBo], table: &mut [u32]) -> usize {
    let quick = table.len().is_power_of_two() && table.len() / 2 >= bos.len();
    let mut kept = 0;
    for i in 0..bos.len() {
        let bo = bos[i];
        let seen = if quick { look_up(&bos[..kept], table, bo.handle) } else { bos[..kept].iter().position(|b| b.handle == bo.handle) };
        match seen {
            Some(at) => bos[at].flags |= bo.flags,
            None => {
                bos[kept] = bo;
                kept += 1;
            }
        }
    }
    kept
}

/// Where in `kept` the buffer `handle` is. If it is not, `table` is told that it will be the next one.
fn look_up(kept: &[SubmitBo], table: &mut [u32], handle: u32) -> Option<usize> {
    let mask = table.len() - 1;
    // (handles are small numbers one after another: the multiplication spreads them, and the high half is the better)
    let mut slot = (u64::from(handle).wrapping_mul(0x9e37_79b9_7f4a_7c15) >> 32) as usize & mask;
    loop {
        match table[slot] {
            0 => {
                table[slot] = kept.len() as u32 + 1;
                return None;
            }
            n if kept.get(n as usize - 1).is_some_and(|b| b.handle == handle) => return Some(n as usize - 1),
            _ => slot = (slot + 1) & mask,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pooled(sizes: &[u64]) -> Vec<Pooled> {
        sizes.iter().enumerate().map(|(i, &size)| Pooled { handle: i as u32, flags: 1, size, iova: 0, cpu: 0 }).collect()
    }

    #[test]
    fn the_very_size_then_the_least_too_large() {
        let pool = pooled(&[100_000, 80_000, 90_000, 80_000, 16_384]);
        assert_eq!(pick(&pool, 80_000, 1), Some(3)); // (the last put back)
        assert_eq!(pick(&pool, 79_000, 1), Some(3));
        assert_eq!(pick(&pool, 85_000, 1), Some(2));
        assert_eq!(pick(&pool, 70_000, 1), Some(3));
        assert_eq!(pick(&pool, 100_001, 1), None);
        assert_eq!(pick(&pool, 16_000, 1), None); // (small ones: the very size alone)
        assert_eq!(pick(&pool, 80_000, 2), None);
        assert_eq!(pick(&[], 1, 0), None);
        assert_eq!(pick(&pooled(&[u64::MAX]), u64::MAX - 1, 1), Some(0));
    }

    #[test]
    fn the_oldest_go_first_and_no_more_than_have_to() {
        let pool = pooled(&[10, 20, 30, 40]);
        assert_eq!(surplus(&pool, 100, 100, 4), 0);
        assert_eq!(surplus(&pool, 100, 99, 4), 1);
        assert_eq!(surplus(&pool, 100, 70, 4), 2);
        assert_eq!(surplus(&pool, 100, 100, 1), 3);
        assert_eq!(surplus(&pool, 100, 0, 4), 4);
        assert_eq!(surplus(&[], 5, 0, 0), 0);
    }

    #[test]
    fn a_buffer_is_told_of_once() {
        let bo = |handle, flags| SubmitBo { flags, handle, presumed: u64::from(handle) << 12 };
        let given = [bo(7, 1), bo(3, 1), bo(7, 2), bo(0, 2), bo(3, 1), bo(u32::MAX, 1), bo(0, 1)];
        for room in [0, 7, 8, 16, 64] {
            let mut bos = given;
            let n = merge(&mut bos, &mut vec![0; room]);
            assert_eq!(bos[..n], [bo(7, 3), bo(3, 1), bo(0, 3), bo(u32::MAX, 1)], "a table of {room}");
        }
        assert_eq!(merge(&mut [], &mut []), 0);
    }
}
