//! A `.metallib` taken apart: its functions, and where each one's module (LLVM bitcode, "AIR") is.
//! `include/arcturus-engine/metallib.hpp` has the format.
//!
//! The bytes are not trusted: a program hands the device what it likes. Every read here is of a slice that was cut to
//! its length first, so a file that does not hold together is a [`Refusal`] and never a read outside it.

/// Why a file is no library, or where it stops being one.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(i32)]
pub enum Refusal {
    /// The AIR64 slice of a universal file is not inside it.
    SliceOutside = 1,
    /// A universal file with code for Apple's own GPUs alone.
    NoAirSlice,
    /// No `MTLB` at the start, or shorter than the header.
    NotALibrary,
    /// The function list is not inside the file.
    ListOutside,
    /// The modules are not inside the file.
    ModulesOutside,
    /// Fewer functions than the list's count.
    ListShort,
    /// A function's entry runs out of the list.
    EntryOutside,
    /// A tag runs out of its entry.
    TagOutside,
    /// A tag's value runs out of its entry.
    ValueOutside,
    /// A function without a name, a place or a size.
    TagMissing,
    /// A function's module is not inside the modules.
    ModuleOutside,
}

impl Refusal {
    /// Every one of them, in the order of their numbers.
    pub const ALL: [Refusal; 11] = [
        Refusal::SliceOutside,
        Refusal::NoAirSlice,
        Refusal::NotALibrary,
        Refusal::ListOutside,
        Refusal::ModulesOutside,
        Refusal::ListShort,
        Refusal::EntryOutside,
        Refusal::TagOutside,
        Refusal::ValueOutside,
        Refusal::TagMissing,
        Refusal::ModuleOutside,
    ];

    /// The reason in words: the same as the C++ reader's.
    pub const fn why(self) -> &'static core::ffi::CStr {
        match self {
            Refusal::SliceOutside => c"a universal metallib whose AIR64 slice is not inside it",
            Refusal::NoAirSlice => c"a universal metallib with no AIR64 slice (only code for Apple's own GPUs)",
            Refusal::NotALibrary => c"not a metallib (no MTLB at the start, or shorter than its header)",
            Refusal::ListOutside => c"the function list is not inside the file",
            Refusal::ModulesOutside => c"the modules are not inside the file",
            Refusal::ListShort => c"the function list ends before its count of functions",
            Refusal::EntryOutside => c"a function's entry is not inside the function list",
            Refusal::TagOutside => c"a tag runs past the end of its function's entry",
            Refusal::ValueOutside => c"a tag's value runs past the end of its function's entry",
            Refusal::TagMissing => c"a function has no NAME, OFFT or MDSZ",
            Refusal::ModuleOutside => c"a function's module is not inside the modules",
        }
    }
}

const HEADER: usize = 0x58;
const FAT: u32 = 0xcafe_babe;
const AIR64: u32 = 0x0100_0017;
/// The slices of a universal file that are looked at; none has more than a few.
const MOST_SLICES: u32 = 64;
/// The wrapper LLVM puts round a module's bitcode.
const WRAPPER: u32 = 0x0b17_c0de;

/// `N` bytes of `data` at `at`, if they are there.
fn bytes<const N: usize>(data: &[u8], at: usize) -> Option<[u8; N]> {
    data.get(at..)?.first_chunk().copied()
}
fn le16(data: &[u8], at: usize) -> Option<u16> {
    bytes(data, at).map(u16::from_le_bytes)
}
fn le32(data: &[u8], at: usize) -> Option<u32> {
    bytes(data, at).map(u32::from_le_bytes)
}
fn le64(data: &[u8], at: usize) -> Option<u64> {
    bytes(data, at).map(u64::from_le_bytes)
}
fn be32(data: &[u8], at: usize) -> Option<u32> {
    bytes(data, at).map(u32::from_be_bytes)
}
/// `length` bytes of `data` from `offset` on, both as a file says them.
fn part(data: &[u8], offset: u64, length: u64) -> Option<&[u8]> {
    data.get(usize::try_from(offset).ok()?..)?.get(..usize::try_from(length).ok()?)
}

/// The AIR64 slice of a universal file; of any other, all of it. With it, where in `data` it starts.
pub fn thin(data: &[u8]) -> Result<(usize, &[u8]), Refusal> {
    if data.len() < 8 || be32(data, 0) != Some(FAT) {
        return Ok((0, data));
    }
    let slices = data[8..].as_chunks::<20>().0.iter().take(be32(data, 4).unwrap_or(0).min(MOST_SLICES) as usize);
    for slice in slices {
        if be32(slice, 0) == Some(AIR64) {
            let (offset, length) = (be32(slice, 8).unwrap_or(0), be32(slice, 12).unwrap_or(0));
            let inside = part(data, offset.into(), length.into()).ok_or(Refusal::SliceOutside)?;
            return Ok((offset as usize, inside));
        }
    }
    Err(Refusal::NoAirSlice)
}

/// A library's header, and how far its functions have been read. It holds no reference to the file, so that C++ can
/// keep it between two calls: [`next`](Library::next) is given the same bytes as [`open`](Library::open).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct Library {
    /// The next function's entry, and the end of the list, from the file's start.
    entry: u64,
    list_end: u64,
    /// Where the modules start, and their bytes.
    modules: u64,
    modules_size: u64,
    /// Functions not read yet.
    left: u32,
    /// The container's version.
    pub version: [u16; 2],
}

/// One function of a library.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Function<'a> {
    /// Its name, as it is in the file without the zeroes at its end.
    pub name: &'a [u8],
    /// `MetalFunction::Type`; 255 where the file says none.
    pub kind: u8,
    /// The versions of AIR and of the language.
    pub air: [u16; 4],
    /// Its module's place in the thin file, and its bytes.
    pub module_offset: u64,
    /// The module's bytes.
    pub module_size: u64,
}

impl Library {
    /// The library `data` is; `data` is a thin file's ([`thin`]).
    pub fn open(data: &[u8]) -> Result<Library, Refusal> {
        if data.len() < HEADER || !data.starts_with(b"MTLB") {
            return Err(Refusal::NotALibrary);
        }
        let word = |at| le64(data, at).ok_or(Refusal::NotALibrary);
        let version = [le16(data, 4).unwrap_or(0), le16(data, 6).unwrap_or(0)];
        let (list, length) = (word(0x18)?, word(0x20)?);
        let (modules, modules_size) = (word(0x48)?, word(0x50)?);
        let count = part(data, list, 4).and_then(|c| le32(c, 0)).ok_or(Refusal::ListOutside)?;
        let entry = list + 4; // (it is inside the file: `part` had it)
        part(data, entry, length).ok_or(Refusal::ListOutside)?;
        part(data, modules, modules_size).ok_or(Refusal::ModulesOutside)?;
        Ok(Library { entry, list_end: entry + length, modules, modules_size, left: count, version })
    }

    /// The next function, or `None` after the last. After a refusal there is no next.
    pub fn next<'a>(&mut self, data: &'a [u8]) -> Result<Option<Function<'a>>, Refusal> {
        if self.left == 0 {
            return Ok(None);
        }
        self.left -= 1;
        let rest = self.list_end.checked_sub(self.entry).and_then(|n| part(data, self.entry, n)).ok_or(Refusal::ListShort)?;
        let size = le32(rest, 0).ok_or(Refusal::ListShort)?;
        if size < 4 {
            return Err(Refusal::EntryOutside);
        }
        let entry = part(rest, 0, size.into()).ok_or(Refusal::EntryOutside)?;
        let function = self.function(&entry[4..])?;
        self.entry += u64::from(size);
        Ok(Some(function))
    }

    /// The function whose tags are `tags`.
    fn function<'a>(&self, mut tags: &'a [u8]) -> Result<Function<'a>, Refusal> {
        let (mut name, mut place, mut size) = (None, None, None);
        let (mut kind, mut air) = (255, [0; 4]);
        while let Some(tag) = tags.first_chunk::<4>() {
            if tag == b"ENDT" {
                break;
            }
            let length = usize::from(le16(tags, 4).ok_or(Refusal::TagOutside)?);
            let value = tags[6..].get(..length).ok_or(Refusal::ValueOutside)?;
            match tag {
                b"NAME" => name = Some(&value[..value.iter().rposition(|&c| c != 0).map_or(0, |last| last + 1)]),
                b"TYPE" => kind = value.first().copied().unwrap_or(kind),
                b"VERS" if length >= 8 => {
                    for (i, part) in air.iter_mut().enumerate() {
                        *part = le16(value, 2 * i).unwrap_or(0);
                    }
                }
                b"OFFT" => place = le64(value, 16).or(place),
                b"MDSZ" => size = le64(value, 0).or(size),
                _ => {}
            }
            tags = &tags[6 + length..];
        }
        let (Some(name), Some(place), Some(module_size)) = (name, place, size) else {
            return Err(Refusal::TagMissing);
        };
        if place > self.modules_size || module_size > self.modules_size - place {
            return Err(Refusal::ModuleOutside);
        }
        Ok(Function { name, kind, air, module_offset: self.modules + place, module_size })
    }
}

/// The bitcode of the module at `offset`, `size` bytes, without LLVM's wrapper if it has one: its place and its bytes.
pub fn bitcode(data: &[u8], offset: u64, size: u64) -> Option<(u64, u64)> {
    let module = part(data, offset, size)?;
    if module.len() < 16 || le32(module, 0) != Some(WRAPPER) {
        return Some((offset, size));
    }
    let (at, wrapped) = (u64::from(le32(module, 8)?), u64::from(le32(module, 12)?));
    part(module, at, wrapped)?;
    Some((offset + at, wrapped))
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tag(out: &mut Vec<u8>, name: &[u8; 4], value: &[u8]) {
        out.extend(name);
        out.extend((value.len() as u16).to_le_bytes());
        out.extend(value);
    }

    /// A library of two functions: "fill", a kernel with a wrapped module, and "vs", a vertex function with a bare one.
    fn library() -> Vec<u8> {
        let mut wrapped = Vec::new();
        for word in [WRAPPER, 0, 16, 8] {
            wrapped.extend(word.to_le_bytes());
        }
        wrapped.extend(b"BC\xc0\xde\x35\x14\0\0");
        let bare = b"BC\xc0\xde\x01\x02\x03\x04\x05\x06";
        let mut list = 2u32.to_le_bytes().to_vec();
        for (name, kind, offset, size) in [("fill\0", 2, 0, wrapped.len()), ("vs\0", 0, wrapped.len(), bare.len())] {
            let mut entry = Vec::new();
            tag(&mut entry, b"NAME", name.as_bytes());
            tag(&mut entry, b"TYPE", &[kind]);
            tag(&mut entry, b"VERS", &[2, 0, 8, 0, 4, 0, 0, 0]);
            let mut place = vec![0; 16];
            place.extend((offset as u64).to_le_bytes());
            tag(&mut entry, b"OFFT", &place);
            tag(&mut entry, b"MDSZ", &(size as u64).to_le_bytes());
            entry.extend(b"ENDT");
            list.extend((entry.len() as u32 + 4).to_le_bytes());
            list.extend(entry);
        }
        let mut file = vec![0; HEADER];
        file[..4].copy_from_slice(b"MTLB");
        file[4..8].copy_from_slice(&[1, 128, 2, 0]);
        let mut put = |at: usize, v: usize| file[at..at + 8].copy_from_slice(&(v as u64).to_le_bytes());
        put(0x18, HEADER);
        put(0x20, list.len() - 4);
        put(0x48, HEADER + list.len());
        put(0x50, wrapped.len() + bare.len());
        file.extend(list);
        file.extend(wrapped);
        file.extend(bare);
        file
    }

    fn read(data: &[u8]) -> Result<Vec<Function<'_>>, Refusal> {
        let (_, data) = thin(data)?;
        let mut library = Library::open(data)?;
        let mut functions = Vec::new();
        while let Some(f) = library.next(data)? {
            assert!(bitcode(data, f.module_offset, f.module_size).is_none_or(|(at, n)| at + n <= data.len() as u64));
            functions.push(f);
        }
        Ok(functions)
    }

    #[test]
    fn its_functions() {
        let file = library();
        let functions = read(&file).unwrap();
        assert_eq!(functions.len(), 2);
        assert_eq!((functions[0].name, functions[0].kind, functions[0].air), (&b"fill"[..], 2, [2, 8, 4, 0]));
        assert_eq!((functions[1].name, functions[1].kind), (&b"vs"[..], 0));
        let code = |f: &Function| {
            let (at, n) = bitcode(&file, f.module_offset, f.module_size).unwrap();
            file[at as usize..(at + n) as usize].to_vec()
        };
        assert_eq!(code(&functions[0]), b"BC\xc0\xde\x35\x14\0\0");
        assert_eq!(code(&functions[1]), b"BC\xc0\xde\x01\x02\x03\x04\x05\x06");
        assert_eq!(Library::open(&file).unwrap().version, [32769, 2]);
    }

    #[test]
    fn a_universal_file_gives_its_air() {
        let file = library();
        let fat = |arch: u32, length: usize| {
            let mut v = Vec::new();
            for word in [FAT, 2, 0x0100_0013, 0, 0, 0, 0, arch, 0, 48, length as u32, 0] {
                v.extend(word.to_be_bytes());
            }
            v.extend(&file);
            v
        };
        assert_eq!(read(&fat(AIR64, file.len())).unwrap().len(), 2);
        assert_eq!(read(&fat(AIR64, file.len() + 1)), Err(Refusal::SliceOutside));
        assert_eq!(read(&fat(0x0100_0013, file.len())), Err(Refusal::NoAirSlice));
        assert_eq!(read(&FAT.to_be_bytes()), Err(Refusal::NotALibrary));
    }

    #[test]
    fn no_shorter_file_is_one_and_no_changed_byte_reads_outside() {
        let file = library();
        for n in 0..file.len() {
            assert!(read(&file[..n]).is_err(), "{n} bytes");
        }
        // (whatever comes of it: a read outside a slice would end the test)
        for at in 0..file.len() {
            for value in [0, 1, 0x7f, 0x80, 0xff] {
                let mut bad = file.clone();
                bad[at] = value;
                let _ = read(&bad);
                if at + 8 <= bad.len() {
                    bad[at..at + 8].fill(value);
                    let _ = read(&bad);
                }
            }
        }
    }

    #[test]
    fn the_numbers_of_the_refusals_are_their_places() {
        for (i, r) in Refusal::ALL.iter().enumerate() {
            assert_eq!(*r as usize, i + 1);
            assert!(!r.why().is_empty());
        }
    }
}
