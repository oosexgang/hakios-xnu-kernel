//! A compiled stage held against what Adreno's packets can carry, a draw's two and a dispatch's one by the same rules.
//! `adreno/stage_state.cpp` has the C++ and the sentence for each refusal.

use crate::draw_packets::Prefetch;

const VERTEX_PARAMS: u64 = 1;
const KERNEL_PARAMS: u64 = 4;
/// The vec4 of constants a compute stage can have.
const KERNEL_CONSTANTS: u32 = 256;
/// The descriptors a dispatch's table holds (compute.hpp: `kMaxIbos`).
pub const MOST_STORED: u32 = 64;
/// Metal's buffer table (render.hpp: `kMaxVertexBuffers`).
pub const MOST_BUFFERS: u32 = 31;
/// The textures of a draw's stage and of a kernel (kernel.hpp: `kMaxDrawTextureSlots`, `kMaxTextureSlots`).
pub const DRAW_SLOTS: u32 = 16;
#[allow(missing_docs)]
pub const KERNEL_SLOTS: u32 = 32;
/// The colours a stage can write (render.hpp: `kMaxColorOutputs`).
pub const MOST_COLOURS: u32 = 8;

/// A stage (stage_state.hpp: `State`, which says what each is).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct State {
    pub r#as: u32,
    pub words: u32,
    pub units: u32,
    pub constants: u32,
    pub samplers: u32,
    pub stored: u32,
    pub buffers: u32,
    pub ubos: u32,
    pub slots: u32,
    pub sampler_mask: u32,
    pub sampled: u32,
    pub images: u32,
    pub immediates_at: u32,
    pub immediates: u32,
    pub params: i32,
    pub data_ubo: u32,
    pub data_at: u32,
    pub data_bytes: u32,
    pub colours: u32,
    pub has: u32,
    pub prefetches: u32,
    pub prefetch: [Prefetch; MOST_PREFETCHES],
}
/// ir3's most of them.
pub const MOST_PREFETCHES: usize = 4;
/// `TEX_PREFETCH_SAM`.
const SAMPLE: u8 = 1;
const FRAGMENT: u32 = 1;
const KERNEL: u32 = 2;

/// The private memory it wants, and the one that is bound (stage_state.hpp: `Private`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
#[allow(missing_docs)]
pub struct Private {
    pub at: u64,
    pub wants: u32,
    pub per_fiber: u32,
    pub wants_waves: u32,
    pub waves: u32,
}

/// Why it may not be (stage_state.hpp: `Refusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
#[allow(missing_docs)]
pub enum What {
    Nothing,
    Short,
    Constants,
    Samplers,
    Stored,
    StoredImages,
    Ubos,
    Image,
    Slots,
    Stray,
    NoParams,
    Params,
    Data,
    Immediates,
    Colours,
    Has,
    NoPrivate,
    Private,
    Prefetches,
    Bindless,
    NotASample,
    Prefetch,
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
    pub const NONE: Self = Self { what: What::Nothing, pad: 0, n: [0; 6] };
}

#[cold]
fn refuse<const N: usize>(what: What, numbers: [u32; N]) -> Result<(), Refusal> {
    let mut n = [0; 6];
    for (to, number) in n.iter_mut().zip(numbers) {
        *to = number.into();
    }
    Err(Refusal { what, pad: 0, n })
}

/// The bits of 32 from `n` on.
fn from(n: u32) -> u32 {
    u32::MAX.checked_shl(n).unwrap_or(0)
}

/// Whether the stage may be drawn or dispatched with.
pub fn check(s: &State) -> Result<(), Refusal> {
    let kernel = s.r#as == KERNEL;
    let (most, held) = if kernel { (255, KERNEL_SLOTS) } else { (31, DRAW_SLOTS) };
    if s.units == 0 || s.words / 32 < s.units {
        return refuse(What::Short, [s.words, s.units]);
    }
    if kernel && s.constants > KERNEL_CONSTANTS {
        return refuse(What::Constants, [s.constants]);
    }
    // (SP_CS_CONFIG.NTEX has 8 bits, SP_xS_CONFIG.NSAMP 5)
    if s.samplers > most {
        return refuse(What::Samplers, [s.samplers, most]);
    }
    // a device buffer is a slot by its index, an image one after them, and only a dispatch has those
    if kernel && s.stored > MOST_STORED {
        return refuse(What::Stored, [s.stored]);
    }
    if !kernel && (s.stored > s.buffers || s.buffers > MOST_BUFFERS) {
        return refuse(What::StoredImages, [s.stored, s.buffers]);
    }
    if s.ubos > MOST_BUFFERS {
        return refuse(What::Ubos, [s.ubos]);
    }
    if !kernel && s.images != 0 {
        return refuse(What::Image, [s.images.trailing_zeros()]);
    }
    if s.slots > held || s.sampler_mask & from(held) != 0 {
        return refuse(What::Slots, [held]);
    }
    let stray = s.sampled & from(s.slots);
    if stray != 0 {
        return refuse(What::Stray, [stray.trailing_zeros(), s.slots]);
    }
    let past = |at: u32, count: u64| u64::from(at) + count > s.constants.into();
    if let Ok(at) = u32::try_from(s.params) {
        if s.r#as == FRAGMENT {
            return refuse(What::NoParams, [at]);
        }
        if past(at, if kernel { KERNEL_PARAMS } else { VERTEX_PARAMS }) {
            return refuse(What::Params, [at, s.constants]);
        }
    }
    let unread = !kernel && s.data_ubo == 0;
    if s.data_bytes != 0 && (unread || u64::from(s.data_at) + u64::from(s.data_bytes) > 4 * u64::from(s.words)) {
        return refuse(What::Data, [s.data_bytes]);
    }
    if s.immediates != 0 && past(s.immediates_at, s.immediates.into()) {
        return refuse(What::Immediates, [s.immediates, s.immediates_at, s.constants]);
    }
    if s.colours > MOST_COLOURS {
        return refuse(What::Colours, [s.colours]);
    }
    if s.has != 0 {
        return refuse(What::Has, [1 << s.has.trailing_zeros()]);
    }
    let Some(prefetches) = s.prefetch.get(..s.prefetches as usize) else {
        return refuse(What::Prefetches, [s.prefetches]);
    };
    let named = |mask: u32, bit: u8| mask.checked_shr(bit.into()).unwrap_or(0) & 1 != 0;
    for (i, p) in (0..).zip(prefetches) {
        if p.bindless != 0 {
            return refuse(What::Bindless, [i]);
        }
        if p.command != SAMPLE {
            return refuse(What::NotASample, [i]);
        }
        if !named(s.sampled, p.texture) || !named(s.sampler_mask, p.sampler) {
            return refuse(What::Prefetch, [i, p.texture.into(), p.sampler.into()]);
        }
    }
    Ok(())
}

/// Whether the private memory bound does for the stage: one too small, or laid out the other way, has one fiber's spills land
/// in the next one's.
pub fn check_private(p: &Private) -> Result<(), Refusal> {
    if p.wants == 0 {
        return Ok(());
    }
    if p.at == 0 {
        return refuse(What::NoPrivate, [p.wants]);
    }
    if p.per_fiber < p.wants || p.waves != p.wants_waves || !p.at.is_multiple_of(32) {
        let n = [p.wants.into(), p.wants_waves.into(), p.per_fiber.into(), p.waves.into(), p.at, 0];
        return Err(Refusal { what: What::Private, pad: 0, n });
    }
    Ok(())
}
