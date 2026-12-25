//! Arcturus Engine's core, in Rust: the parts that have moved here from C++ so far.
//!
//! A part moves whole, behind the C++ interface it had, and the C++ it replaces stays until a phone has run the new
//! one: `make test RUST=1` gives both the same bytes and holds each answer to the other's.
//!
//! What is here has no `unsafe` but in [`ffi`], allocates nothing, and needs `core` alone.
//!
//! SPDX-License-Identifier: MIT
#![cfg_attr(not(test), no_std)]
#![deny(unsafe_code, unsafe_op_in_unsafe_fn, missing_docs)]

pub mod a6xx;
pub mod assemble;
pub mod attributes;
pub mod blend;
pub mod blit;
pub mod clears;
pub mod copy_state;
pub mod cover;
pub mod depth;
pub mod descriptors;
pub mod dispatch_packets;
pub mod dispatch_state;
pub mod draw_buffers;
pub mod draw_groups;
pub mod draw_packets;
pub mod draw_state;
pub mod exec;
pub mod ffi;
mod float;
pub mod gpu_lists;
pub mod groups;
pub mod layout;
pub mod link;
pub mod metallib;
pub mod packets;
pub mod pass_packets;
pub mod pass_state;
pub mod pixels;
pub mod pm4;
pub mod program;
pub mod pvrtc;
pub mod region;
pub mod registers;
pub mod rows;
pub mod sample;
pub mod target;
pub mod setup;
pub mod shader_packets;
pub mod spirv;
pub mod stage_state;
pub mod texture_state;
mod tile;
pub mod tile_choice;
pub mod tile_packets;
mod vertices;
pub mod tiles;
pub mod to_spirv;

/// A fault found by a check of Rust's own ends the process, as an `assert` of the C++ does.
#[cfg(not(test))]
#[panic_handler]
fn stop(_: &core::panic::PanicInfo) -> ! {
    ffi::stop()
}
