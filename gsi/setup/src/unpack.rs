//! What is written in C and used as it is: the kernel's decompressors (unpack.c) and pacstrip (tools/arm64/pacstrip.c).

use crate::{Error, Result};
use std::ffi::{CString, c_char, c_int};

unsafe extern "C" {
    fn setup_unpack(kind: c_int, input: *const u8, n: usize, out: *mut u8, room: usize, got: *mut usize) -> c_int;
    fn pacstrip_main(argc: c_int, argv: *mut *mut c_char) -> c_int;
}

fn call(kind: c_int, input: &[u8], out: &mut [u8]) -> Result<usize> {
    let mut got = 0;
    // SAFETY: both are given with their lengths, which setup_unpack keeps to
    match unsafe { setup_unpack(kind, input.as_ptr(), input.len(), out.as_mut_ptr(), out.len(), &mut got) } {
        0 => Ok(got),
        _ => Err(Error(format!("a compressed piece of {} bytes does not open", input.len()))),
    }
}

/// A raw deflate stream of exactly `size` bytes.
pub fn inflate(input: &[u8], size: usize) -> Result<Vec<u8>> {
    let mut out = vec![0; size];
    if call(0, input, &mut out)? != size { Err(Error("a deflate stream of another length".into())) } else { Ok(out) }
}

/// The file of `size` bytes whose resource fork is `fork`: 64 KB pieces, zlib (type 4) or LZBITMAP (type 14).
pub fn fork(kind: u64, fork: &[u8], size: usize) -> Result<Vec<u8>> {
    let bad = || Error("a compressed file's table of pieces is damaged".into());
    let le = |at: usize| fork.get(at..at + 4).map(|b| u32::from_le_bytes(b.try_into().unwrap()) as usize).ok_or_else(bad);
    let mut out = vec![0; size];
    let base = if kind == 4 {
        let at = fork.get(..4).map(|b| u32::from_be_bytes(b.try_into().unwrap()) as usize + 4).ok_or_else(bad)?;
        if le(at)? != size.div_ceil(65536) {
            return Err(bad());
        }
        at
    } else {
        0
    };
    for (i, piece) in out.chunks_mut(65536).enumerate() {
        let (from, to) = if kind == 4 {
            let from = base + le(base + 4 + 8 * i)?;
            (from, from + le(base + 8 + 8 * i)?)
        } else {
            (le(4 * i)?, le(4 * i + 4)?)
        };
        if call(kind as c_int, fork.get(from..to).ok_or_else(bad)?, piece)? != piece.len() {
            return Err(bad());
        }
    }
    Ok(out)
}

/// pacstrip, as its command line has it. (It keeps what it counts in globals and ends the process when something is wrong:
/// for a process of its own.)
pub fn pacstrip(args: &[String]) -> i32 {
    let held: Vec<CString> = args.iter().map(|a| CString::new(a.as_str()).unwrap_or_default()).collect();
    let mut argv: Vec<*mut c_char> = held.iter().map(|a| a.as_ptr().cast_mut()).collect();
    argv.push(std::ptr::null_mut());
    // SAFETY: a main() like any other: so many strings and a null, which outlive the call
    unsafe { pacstrip_main(held.len() as c_int, argv.as_mut_ptr()) }
}

#[unsafe(no_mangle)]
extern "C" fn pacstrip_sha256(data: *const u8, n: u64, out: *mut u8) {
    // SAFETY: pacstrip gives a page of the file it has mapped and room for a digest
    unsafe { out.copy_from(crate::sha::sha256(std::slice::from_raw_parts(data, n as usize)).as_ptr(), 32) }
}

#[unsafe(no_mangle)]
extern "C" fn pacstrip_sha1(data: *const u8, n: u64, out: *mut u8) {
    // SAFETY: as above
    unsafe { out.copy_from(crate::sha::sha1(std::slice::from_raw_parts(data, n as usize)).as_ptr(), 20) }
}
