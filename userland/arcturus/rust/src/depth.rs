//! The depth and the stencil test of a block's 32 pixels at once: which pass, and what the stencil becomes. `cpu/depth.cpp`
//! has the C++, and the two agree to the bit.

use crate::ffi::bits_of;

/// Bits of [`Tests::is`]: which are done.
pub mod done {
    #![allow(missing_docs)] // (the header has them)
    pub const DEPTH: u32 = 1;
    pub const STENCIL: u32 = 2;
}

/// The stencil test of what faces one way (depth.hpp: `Face`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Face {
    /// MTLCompareFunction: the reference with what is there, both under `read_mask`
    pub compare: u32,
    /// MTLStencilOperations: the stencil fails, the depth fails, both pass
    pub operations: [u32; 3],
    /// the bits compared (the low eight, as of the next two)
    pub read_mask: u32,
    /// and those written
    pub write_mask: u32,
    /// what is compared, and may be written
    pub reference: u32,
}

/// What the encoder had set (depth.hpp: `Tests`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Tests {
    /// [`done`]
    pub is: u32,
    /// the depth's MTLCompareFunction: the pixel's with what is there
    pub compare: u32,
    /// of what faces the eye, and of what does not
    pub faces: [Face; 2],
}

/// The lanes where `a` compares so with `b`.
fn compare<T: Copy + PartialOrd>(function: u32, a: &[T; 32], b: &[T; 32]) -> u32 {
    let lanes = |of: fn(&T, &T) -> bool| -> u32 {
        // (a byte a lane, then a bit: the first is what the processor compares in, eight or sixteen at once)
        let mut are = [false; 32];
        are.iter_mut().zip(a).zip(b).for_each(|((is, a), b)| *is = of(a, b));
        bits_of(&are)
    };
    match function {
        0 => 0,
        1 => lanes(T::lt),
        2 => lanes(T::eq),
        3 => lanes(T::le),
        4 => lanes(T::gt),
        5 => lanes(T::ne),
        6 => lanes(T::ge),
        _ => !0,
    }
}

/// `operation` on the lanes of `mask`.
fn operate(operation: u32, f: &Face, mask: u32, stencil: &mut [u8; 32]) {
    if mask == 0 {
        return;
    }
    let made = match operation {
        1 => [0; 32],
        2 => [f.reference as u8; 32],
        3 => stencil.map(|s| s.saturating_add(1)),
        4 => stencil.map(|s| s.saturating_sub(1)),
        5 => stencil.map(|s| !s),
        6 => stencil.map(|s| s.wrapping_add(1)),
        7 => stencil.map(|s| s.wrapping_sub(1)),
        _ => return,
    };
    for (i, (s, made)) in stencil.iter_mut().zip(made).enumerate() {
        let writes = if mask >> i & 1 != 0 { f.write_mask as u8 } else { 0 };
        *s = *s & !writes | made & writes;
    }
}

/// Of the lanes of `mask` those that pass, `front` being those of triangles that face the eye. `z` is the lanes' depths and
/// `was` what the attachment holds; `stencil` what it holds, and what it is to (another lane's stays).
pub fn run(t: &Tests, mask: u32, front: u32, z: &[f32; 32], was: &[f32; 32], stencil: &mut [u8; 32]) -> u32 {
    let nearer = if t.is & done::DEPTH != 0 { compare(t.compare, z, was) } else { !0 };
    if t.is & done::STENCIL == 0 {
        return mask & nearer;
    }
    let mut pass = 0;
    for (f, side) in t.faces.iter().zip([front, !front]) {
        let mine = mask & side;
        if mine == 0 {
            continue;
        }
        let read = f.read_mask as u8;
        let through = mine & compare(f.compare, &[f.reference as u8 & read; 32], &stencil.map(|s| s & read));
        operate(f.operations[0], f, mine & !through, stencil);
        operate(f.operations[1], f, through & !nearer, stencil);
        operate(f.operations[2], f, through & nearer, stencil);
        pass |= through & nearer;
    }
    pass
}
