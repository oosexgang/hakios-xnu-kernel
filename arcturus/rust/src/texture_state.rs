//! A texture held against what a stage asks of the slot it is bound at, for every way a draw or a dispatch is carried out.
//! `core/texture_state.cpp` has the C++ and the sentence for each refusal.

/// What a stage's instructions make of a slot (kernel.hpp: `KernelTexture`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Asked {
    pub kind: u8,
    pub dimension: u8,
    pub array: u8,
    pub element: u8,
    pub bits: u8,
    pub read: u8,
    pub write: u8,
    pub null: u8,
    pub target: u8,
    pub level_of: u8,
    pub level: u8,
}
const IMAGE: u8 = 2;

/// What is bound there (texture_state.hpp: `Bound`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Bound {
    pub r#type: u32,
    pub element: u32,
    pub usage: u32,
    pub is: u32,
}
const THERE: u32 = 1;
const COMPRESSED: u32 = 2;
const FLAT_IMAGES: u32 = 4;
const FAR_AWAY: u32 = 8;
/// `MTLTextureUsageShaderWrite`.
const WRITTEN: u32 = 2;

const D1: u8 = 1;
const D2: u8 = 2;
const D3: u8 = 3;
const CUBE: u8 = 4;
const SAMPLES: u8 = 5;
/// `MTLTextureType`'s: the dimension, whether an array, whether every executor stores into it.
const SHAPES: [(u8, bool, bool); 8] = [
    (D1, false, true),
    (D1, true, true),
    (D2, false, true),
    (D2, true, true),
    (SAMPLES, false, false),
    (CUBE, false, false),
    (CUBE, true, false),
    (D3, false, true),
];
/// `MTLTextureType2D`.
const PLAIN: u32 = 2;

/// Why it will not do (texture_state.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum What {
    Fine,
    Nothing,
    Shape,
    Element,
    Rows,
    ReadOnly,
    Unmapped,
    Samples,
}

/// What refused it, and the numbers its sentence is made of.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Refusal {
    pub what: What,
    pub pad: u32,
    pub n: [u64; 6],
}

impl Refusal {
    /// Nothing did.
    pub const NONE: Self = Self { what: What::Fine, pad: 0, n: [0; 6] };
}

#[cold]
fn refuse<const N: usize>(what: What, at: u32, numbers: [u32; N]) -> Result<(), Refusal> {
    let mut n = [0; 6];
    n[0] = at.into();
    for (to, number) in n[1..].iter_mut().zip(numbers) {
        *to = number.into();
    }
    Err(Refusal { what, pad: 0, n })
}

/// Whether what is bound at index `at` is what is asked for there.
pub fn check(asked: &Asked, at: u32, b: &Bound) -> Result<(), Refusal> {
    let is = |bit: u32| b.is & bit != 0;
    if !is(THERE) {
        return refuse(What::Nothing, at, []);
    }
    let image = asked.kind == IMAGE;
    let shaped = SHAPES.get(b.r#type as usize).is_some_and(|&(dimension, array, flat)| {
        let same = asked.dimension == dimension && ((asked.array != 0) == array || dimension == D3);
        let flat = if asked.level_of != 0 { b.r#type == PLAIN } else { flat };
        same && (flat || !image || !is(FLAT_IMAGES))
    });
    if !shaped {
        return refuse(What::Shape, at, [b.r#type, asked.dimension.into(), asked.array.into(), image.into()]);
    }
    if u32::from(asked.element) != b.element {
        return refuse(What::Element, at, [b.element, asked.element.into(), image.into()]);
    }
    if image && is(COMPRESSED) {
        return refuse(What::Rows, at, []);
    }
    // (what is read is not held to the usage: Apple's driver does not)
    if image && asked.write != 0 && b.usage & WRITTEN == 0 {
        return refuse(What::ReadOnly, at, []);
    }
    if is(FAR_AWAY) {
        return refuse(What::Unmapped, at, []);
    }
    Ok(())
}

/// Whether a stage that reads what it draws over was made for a target of `samples`; of none (0) it reads zeros.
pub fn check_target(asked: &Asked, samples: u32) -> Result<(), Refusal> {
    let several = asked.dimension == SAMPLES;
    if samples != 0 && several != (samples > 1) {
        return refuse(What::Samples, u32::from(asked.target).wrapping_sub(1), [samples, several.into()]);
    }
    Ok(())
}
