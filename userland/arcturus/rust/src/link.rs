//! What a vertex stage writes joined to what a fragment stage reads, as Mesa's `ir3_link_shaders` does it: which register
//! goes to which location of the varyings' memory (the VPC). `compiler/link.cpp` says which register each number ends in and
//! where this is stricter than Mesa.

/// The entries of a link and the most outputs of a stage (render.hpp: `kMaxStageOutputs`).
pub const ENTRIES: usize = 32;
/// The VPC's locations, a component each.
const LOCATIONS: u32 = 128;
/// No register (a6xx.hpp: `kRegidNone`).
pub const NO_REGISTER: u32 = 0xfc;
/// The slots of a position, a point's size and `[[point_coord]]` (Mesa's `gl_varying_slot`).
const POSITION: u8 = 0;
const POINT_SIZE: u8 = 12;
const POINT_COORD: u8 = 25;
/// How a component is interpolated: from one vertex, or not at all but 0 or 1 (`a6xx_varying_interp_mode`).
const FLAT: u32 = 1;
const ZERO: u32 = 2;
const ONE: u32 = 3;
/// What of a point sprite replaces a component (`a6xx_varying_ps_repl_mode`).
const SPRITE_S: u32 = 1;
const SPRITE_T: u32 = 2;

/// An input of a stage (render.hpp: `StageInput`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Input {
    /// which varying
    pub slot: u8,
    /// the register it comes in
    pub register: u8,
    /// the components read
    pub components: u8,
    /// the location of the first
    pub location: u8,
    /// not 0: the system's, not a varying
    pub system: u8,
    /// not 0: a varying, read by interpolation
    pub varying: u8,
    /// not 0: not interpolated
    pub flat: u8,
    /// not 0: in a half register
    pub half: u8,
}

/// An output of a stage (render.hpp: `StageOutput`).
#[derive(Clone, Copy, Debug)]
#[repr(C)]
pub struct Output {
    /// which varying
    pub slot: u8,
    /// the register it is left in
    pub register: u8,
    /// not 0: a half register
    pub half: u8,
    /// its type's class
    pub element: u8,
}

/// An entry of a link.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Entry {
    /// which varying
    pub slot: u8,
    /// the vertex stage's register
    pub register: u8,
    /// the components taken
    pub components: u8,
    /// the location of the first
    pub location: u8,
}

/// The link (render.hpp: `Linkage`).
#[derive(Clone, Debug, PartialEq, Eq)]
#[repr(C)]
pub struct Linkage {
    /// what the vertex stage's registers go to
    pub entries: [Entry; ENTRIES],
    /// how many there are
    pub count: u32,
    /// the locations a vertex takes
    pub locations: u32,
    /// a bit for each location the fragment stage reads
    pub read: [u32; 4],
    /// the position's first location
    pub position: u32,
    /// two bits a location: how it is interpolated
    pub interpolation: [u32; 8],
    /// two bits a location: what of a point sprite replaces it
    pub sprite: [u32; 8],
    /// four bits for each colour target written
    pub colors: u32,
    /// the point size's location, 0xff where there is none
    pub point_size: u32,
}

/// What a link is made of, of the two stages.
#[derive(Clone, Copy, Debug)]
pub struct Stages<'a> {
    /// the vertex stage's
    pub outputs: &'a [Output],
    /// the register of its position, [`NO_REGISTER`] for none, more than 0xff for a half one
    pub position: u32,
    /// and of its point size
    pub point_size: u32,
    /// the fragment stage's
    pub inputs: &'a [Input],
    /// the locations it reads, one from which on is none of its
    pub total_in: u32,
    /// the registers of its colours
    pub colors: &'a [u32],
}

/// Why two stages do not link (link.hpp: `LinkRefusal`, with the same numbers).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refusal {
    /// A varying past the VPC's locations.
    Outside {
        /// which
        slot: u8,
        /// where
        at: u8,
    },
    /// A varying the vertex stage has no output for.
    NotWritten {
        /// which
        slot: u8,
    },
    /// More varyings than the link has entries.
    Full,
    /// The vertex stage writes no position.
    NoPosition,
    /// Or in a half register.
    HalfPosition,
    /// The varyings end too near the last location for the position, and the point size where there is one.
    NoLocations {
        /// where they end
        at: u32,
    },
    /// Every entry is a varying's: none for the position.
    FullForPosition,
    /// Or none for the point size.
    FullForPointSize,
}

impl Refusal {
    /// Its number in link.hpp, the slot and the location.
    pub const fn numbers(self) -> [u32; 3] {
        match self {
            Refusal::Outside { slot, at } => [1, slot as u32, at as u32],
            Refusal::NotWritten { slot } => [2, slot as u32, 0],
            Refusal::Full => [3, 0, 0],
            Refusal::NoPosition => [4, 0, 0],
            Refusal::HalfPosition => [5, 0, 0],
            Refusal::NoLocations { at } => [6, 0, at],
            Refusal::FullForPosition => [7, 0, 0],
            Refusal::FullForPointSize => [8, 0, 0],
        }
    }
}

/// The components a mask reaches over, from the first.
const fn span(components: u8) -> u32 {
    u8::BITS - components.leading_zeros()
}

/// Two bits of `modes` for `location`.
fn set(modes: &mut [u32; 8], location: u32, mode: u32) {
    modes[(location / 16) as usize] |= mode << (location % 16 * 2);
}

impl Linkage {
    /// A link of nothing.
    pub const fn new() -> Linkage {
        let none = Entry { slot: 0, register: 0, components: 0, location: 0 };
        Linkage {
            entries: [none; ENTRIES],
            count: 0,
            locations: 0,
            read: [0; 4],
            position: 0,
            interpolation: [0; 8],
            sprite: [0; 8],
            colors: 0,
            point_size: 0xff,
        }
    }

    /// The locations up to the end of `entry`'s, and the entry itself where there is a register for it. False: no room.
    fn add(&mut self, entry: Entry) -> bool {
        self.locations = self.locations.max(u32::from(entry.location) + span(entry.components));
        if u32::from(entry.register) != NO_REGISTER {
            let Some(free) = self.entries.get_mut(self.count as usize) else { return false };
            *free = entry;
            self.count += 1;
        }
        true
    }

    /// The vertex stage's `register` after everything else. The locations are not the fragment stage's: `read` is without.
    fn append(&mut self, slot: u8, register: u32, components: u8) -> Option<u32> {
        let at = self.locations;
        self.add(Entry { slot, register: register as u8, components, location: at as u8 }).then_some(at)
    }

    /// One varying of the fragment stage.
    fn varying(&mut self, input: &Input, outputs: &[Output]) -> Result<(), Refusal> {
        let (slot, components, location) = (input.slot, input.components, u32::from(input.location));
        let end = location + span(components);
        if end > LOCATIONS {
            return Err(Refusal::Outside { slot, at: input.location });
        }
        let register =
            if slot == POINT_COORD { NO_REGISTER as u8 } else { outputs.iter().find(|o| o.slot == slot).ok_or(Refusal::NotWritten { slot })?.register };
        for l in location..end {
            self.read[(l / 32) as usize] |= 1 << (l % 32);
        }
        if !self.add(Entry { slot, register, components, location: input.location }) {
            return Err(Refusal::Full);
        }
        let read = (0..u8::BITS).filter(|c| components >> c & 1 != 0);
        if slot == POINT_COORD {
            // no vertex writes it: S and T of the sprite, then 0 and 1, one location after another
            for (l, c) in (location..).zip(read.take_while(|c| *c < 4)) {
                match c {
                    0 => set(&mut self.sprite, l, SPRITE_S),
                    1 => set(&mut self.sprite, l, SPRITE_T),
                    2 => set(&mut self.interpolation, l, ZERO),
                    _ => set(&mut self.interpolation, l, ONE),
                }
            }
        } else if input.flat != 0 {
            read.for_each(|c| set(&mut self.interpolation, location + c, FLAT));
        }
        Ok(())
    }
}

impl Default for Linkage {
    fn default() -> Self {
        Self::new()
    }
}

impl Stages<'_> {
    /// The two joined: the fragment stage's varyings where it reads them, then the position, then the point size.
    pub fn link(&self) -> Result<Linkage, Refusal> {
        let mut l = Linkage::new();
        // (an input past TOTAL_IN is a varying Mesa made room for and then found unread)
        for input in self.inputs.iter().filter(|i| i.components != 0 && i.varying != 0 && u32::from(i.location) < self.total_in) {
            l.varying(input, self.outputs)?;
        }
        if self.position == NO_REGISTER {
            return Err(Refusal::NoPosition);
        }
        if self.position > 0xff {
            return Err(Refusal::HalfPosition);
        }
        let sized = self.point_size != NO_REGISTER;
        if l.locations + 4 + u32::from(sized) > LOCATIONS {
            return Err(Refusal::NoLocations { at: l.locations });
        }
        l.position = l.append(POSITION, self.position, 0xf).ok_or(Refusal::FullForPosition)?;
        if sized {
            l.point_size = l.append(POINT_SIZE, self.point_size, 1).ok_or(Refusal::FullForPointSize)?;
        }
        for (target, _) in self.colors.iter().take(8).enumerate().filter(|(_, r)| **r != NO_REGISTER) {
            l.colors |= 0xf << (target * 4);
        }
        Ok(l)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const fn input(slot: u8, components: u8, location: u8, flat: u8) -> Input {
        Input { slot, register: 0xfc, components, location, system: 0, varying: 1, flat, half: 0 }
    }
    const fn output(slot: u8, register: u8) -> Output {
        Output { slot, register, half: 0, element: 0 }
    }
    const NONE: Stages = Stages { outputs: &[], position: 5, point_size: NO_REGISTER, inputs: &[], total_in: 0, colors: &[] };

    #[test]
    fn position_and_point_size_come_after_the_varyings() {
        let outputs = [output(0, 5), output(33, 20), output(32, 16)];
        let inputs = [input(32, 0xf, 0, 0), input(33, 0x7, 4, 1)];
        let l = Stages { outputs: &outputs, inputs: &inputs, total_in: 7, point_size: 9, colors: &[0, NO_REGISTER, 8], ..NONE }.link().unwrap();
        let entry = |slot, register, components, location| Entry { slot, register, components, location };
        assert_eq!(l.entries[..4], [entry(32, 16, 0xf, 0), entry(33, 20, 7, 4), entry(0, 5, 0xf, 7), entry(12, 9, 1, 11)]);
        assert_eq!((l.count, l.locations, l.position, l.point_size), (4, 12, 7, 11));
        assert_eq!((l.read[0], l.interpolation[0], l.colors), (0x7f, 0b01_0101 << 8, 0xf0f));
    }

    #[test]
    fn a_point_coordinate_has_no_register() {
        let l = Stages { inputs: &[input(POINT_COORD, 0xf, 14, 0)], total_in: 18, ..NONE }.link().unwrap();
        assert_eq!((l.count, l.position), (1, 18));
        assert_eq!((l.sprite[0], l.interpolation[1]), (SPRITE_S << 28 | SPRITE_T << 30, ZERO | ONE << 2));
    }

    #[test]
    fn refusals() {
        let one = [input(32, 0xf, 0, 0)];
        assert_eq!(Stages { inputs: &one, total_in: 4, ..NONE }.link(), Err(Refusal::NotWritten { slot: 32 }));
        assert_eq!(Stages { inputs: &one, total_in: 0, ..NONE }.link().map(|l| l.count), Ok(1));
        assert_eq!(Stages { position: NO_REGISTER, ..NONE }.link(), Err(Refusal::NoPosition));
        assert_eq!(Stages { position: 0x105, ..NONE }.link(), Err(Refusal::HalfPosition));
        let (outputs, far) = ([output(32, 1)], |at| [input(32, 0xf, at, 0)]);
        let at = |at| Stages { outputs: &outputs, inputs: &far(at), total_in: 200, ..NONE }.link().map(|l| l.locations);
        assert_eq!((at(120), at(121), at(124)), (Ok(128), Err(Refusal::NoLocations { at: 125 }), Err(Refusal::NoLocations { at: 128 })));
        assert_eq!(at(125), Err(Refusal::Outside { slot: 32, at: 125 }));
        let many: [Input; 33] = core::array::from_fn(|i| input(32, 1, i as u8, 0));
        let of = |n| Stages { outputs: &outputs, inputs: &many[..n], total_in: 40, point_size: 9, ..NONE }.link().map(|l| l.count);
        assert_eq!((of(30), of(31), of(32), of(33)), (Ok(32), Err(Refusal::FullForPointSize), Err(Refusal::FullForPosition), Err(Refusal::Full)));
    }
}
