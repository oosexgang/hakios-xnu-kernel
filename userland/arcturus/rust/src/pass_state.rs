//! A render pass's attachments held against what Metal lets them be, for every way a pass is carried out.
//! `core/pass_state.cpp` has the C++ and the sentence for each refusal.

use crate::ffi::Span;

/// One attachment (pass_state.hpp: `Attachment`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Attachment {
    pub at: u32,
    pub r#type: u32,
    pub usage: u32,
    pub width: u32,
    pub height: u32,
    pub slices: u32,
    pub levels: u32,
    pub samples: u32,
    pub level: u32,
    pub slice: u32,
    pub load: u32,
    pub store: u32,
    pub is: u32,
}
const DEPTH: u32 = 1;
const HAS_STENCIL: u32 = 2;
const PAST_REGISTERS: u32 = 4;
/// Where the depth attachment is, after eight colours.
const DEPTH_AT: u32 = 8;
/// `MTLTextureUsageRenderTarget`.
const TARGET: u32 = 4;
/// What may be drawn into, a bit for each `MTLTextureType`: all but those of one dimension.
const TYPES: u32 = 0b1111_1100;
/// `MTLLoadActionClear` and `MTLStoreActionStore`, the last of each that is served.
const CLEAR: u32 = 2;
const STORE: u32 = 1;

/// A pass's attachments, the colours in order and then the depth (pass_state.hpp: `State`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct State<'a> {
    pub attachments: Span<'a, Attachment>,
    pub is: u32,
    pub stencil_load: u32,
    pub stencil_store: u32,
    pub width: u32,
    pub height: u32,
    pub pad: u32,
}
const STENCIL: u32 = 1;
const APART: u32 = 2;

/// What is drawn into (pass_state.hpp: `Window`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Window {
    pub width: u32,
    pub height: u32,
    pub samples: u32,
}

/// Why it may not be (pass_state.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum What {
    Fine,
    Nothing,
    Format,
    Usage,
    Type,
    Level,
    Slice,
    Registers,
    Load,
    Store,
    Samples,
    Apart,
    StencilLevel,
    StencilLoad,
    StencilStore,
}

/// What refused it, and the attachment it is of.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Refusal {
    pub what: What,
    pub at: u32,
}

impl Refusal {
    /// Nothing did.
    pub const NONE: Self = Self { what: What::Fine, at: 0 };
}

/// What is wrong with one attachment of a pass whose first has so many `samples`.
fn fault(a: &Attachment, samples: u32) -> Option<What> {
    let is = |bit: u32| a.is & bit != 0;
    if is(DEPTH) != (a.at == DEPTH_AT) {
        Some(What::Format)
    } else if a.usage & TARGET == 0 {
        Some(What::Usage)
    } else if TYPES.checked_shr(a.r#type).unwrap_or(0) & 1 == 0 {
        Some(What::Type)
    } else if a.level >= a.levels {
        Some(What::Level)
    } else if a.slice >= a.slices {
        Some(What::Slice)
    } else if is(PAST_REGISTERS) {
        Some(What::Registers)
    } else if a.load > CLEAR {
        Some(What::Load)
    } else if a.store > STORE {
        Some(What::Store)
    } else if a.samples != samples {
        Some(What::Samples)
    } else {
        None
    }
}

/// The window of the pass, the smallest of its attachments and of what it says itself, or why it may not be.
pub fn check(s: &State) -> Result<Window, Refusal> {
    let attachments = s.attachments.get();
    let (Some(first), Some(last)) = (attachments.first(), attachments.last()) else {
        return Err(Refusal { what: What::Nothing, at: 0 });
    };
    let given = |size: u32| if size == 0 { u32::MAX } else { size };
    let mut window = Window { width: given(s.width), height: given(s.height), samples: first.samples };
    for a in attachments {
        if let Some(what) = fault(a, first.samples) {
            return Err(Refusal { what, at: a.at });
        }
        window.width = window.width.min(a.width);
        window.height = window.height.min(a.height);
    }
    let stencil = match s.is & STENCIL {
        0 => None,
        _ if s.is & APART != 0 || last.is & HAS_STENCIL == 0 => Some(What::Apart),
        _ if last.level != 0 => Some(What::StencilLevel),
        _ if s.stencil_load > CLEAR => Some(What::StencilLoad),
        _ if s.stencil_store > STORE => Some(What::StencilStore),
        _ => None,
    };
    stencil.map_or(Ok(window), |what| Err(Refusal { what, at: DEPTH_AT }))
}
