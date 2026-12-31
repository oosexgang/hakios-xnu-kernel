//! Property lists: Apple's launchd jobs read, binary or XML, changed, and written as binary ones. What is written is byte
//! for byte what Python's plistlib writes, with which the recipe was made and its sizes reckoned.

use crate::{Error, Result};
use std::collections::HashMap;

#[derive(Clone, Debug, PartialEq)]
pub enum Value {
    Bool(bool),
    Int(i128),
    Real(u64),
    Date(u64),
    Data(Vec<u8>),
    Text(String),
    List(Vec<Value>),
    Dict(Vec<(String, Value)>),
}
use Value::*;

fn bad(what: &str) -> Error {
    Error(format!("a property list: {what}"))
}

pub fn read(data: &[u8]) -> Result<Value> {
    if data.starts_with(b"bplist00") { Binary::read(data) } else { Xml::read(data) }
}

struct Binary<'a> {
    data: &'a [u8],
    offsets: usize,
    offset_size: usize,
    ref_size: usize,
    count: usize,
}

impl Binary<'_> {
    fn read(data: &[u8]) -> Result<Value> {
        let t = data.len().checked_sub(32).filter(|t| *t >= 8).ok_or_else(|| bad("cut short"))?;
        let mut b = Binary { data, offsets: 0, offset_size: data[t + 6].into(), ref_size: data[t + 7].into(), count: 0 };
        b.count = b.number(t + 8, 8)? as usize;
        b.offsets = b.number(t + 24, 8)? as usize;
        b.object(b.number(t + 16, 8)? as usize, 0)
    }
    fn bytes(&self, at: usize, n: usize) -> Result<&[u8]> {
        at.checked_add(n).and_then(|e| self.data.get(at..e)).ok_or_else(|| bad("cut short"))
    }
    fn number(&self, at: usize, n: usize) -> Result<u64> {
        if n == 0 || n > 8 {
            return Err(bad("a number of a size there is not"));
        }
        Ok(self.bytes(at, n)?.iter().fold(0, |v, b| v << 8 | u64::from(*b)))
    }
    fn object(&self, which: usize, depth: usize) -> Result<Value> {
        if which >= self.count || depth > 60 {
            return Err(bad("a reference to nothing"));
        }
        let at = self.number(self.offsets.saturating_add(which.saturating_mul(self.offset_size)), self.offset_size)? as usize;
        let token = self.bytes(at, 1)?[0];
        let (kind, low) = (token >> 4, usize::from(token & 15));
        // (how many, and where they begin)
        let sized = || -> Result<(usize, usize)> {
            if low < 15 {
                return Ok((low, at + 1));
            }
            let n = 1 << (self.bytes(at + 1, 1)?[0] & 15).min(4);
            Ok((self.number(at + 2, n)? as usize, at + 2 + n))
        };
        let refs = |at: usize, n: usize| -> Result<Vec<usize>> {
            self.bytes(at, n.saturating_mul(self.ref_size))?;
            (0..n).map(|i| Ok(self.number(at + i * self.ref_size, self.ref_size)? as usize)).collect()
        };
        Ok(match (kind, low) {
            (0, 8) => Bool(false),
            (0, 9) => Bool(true),
            (1, 0..=2) => Int(self.number(at + 1, 1 << low)?.into()),
            (1, 3) => Int((self.number(at + 1, 8)? as i64).into()),
            (1, 4) => Int(i128::from_be_bytes(self.bytes(at + 1, 16)?.try_into().unwrap())),
            (2, 2) => Real(f64::from(f32::from_bits(self.number(at + 1, 4)? as u32)).to_bits()),
            (2, 3) => Real(self.number(at + 1, 8)?),
            (3, 3) => Date(self.number(at + 1, 8)?),
            (4, _) => {
                let (n, from) = sized()?;
                Data(self.bytes(from, n)?.to_vec())
            }
            (5, _) => {
                let (n, from) = sized()?;
                Text(String::from_utf8(self.bytes(from, n)?.to_vec()).map_err(|_| bad("text that is none"))?)
            }
            (6, _) => {
                let (n, from) = sized()?;
                let units: Vec<u16> =
                    self.bytes(from, n.saturating_mul(2))?.chunks_exact(2).map(|b| u16::from_be_bytes([b[0], b[1]])).collect();
                Text(String::from_utf16(&units).map_err(|_| bad("text that is none"))?)
            }
            (10, _) => {
                let (n, from) = sized()?;
                List(refs(from, n)?.into_iter().map(|r| self.object(r, depth + 1)).collect::<Result<_>>()?)
            }
            (13, _) => {
                let (n, from) = sized()?;
                let all = refs(from, n.saturating_mul(2))?;
                let mut d = Vec::new();
                for i in 0..n {
                    let Text(key) = self.object(all[i], depth + 1)? else { return Err(bad("a key that is no text")) };
                    put(&mut d, key, self.object(all[n + i], depth + 1)?);
                }
                Dict(d)
            }
            _ => return Err(bad("an object of a kind there is not")),
        })
    }
}

fn put(d: &mut Vec<(String, Value)>, key: String, value: Value) {
    match d.iter_mut().find(|(k, _)| *k == key) {
        Some(had) => had.1 = value,
        None => d.push((key, value)),
    }
}

struct Xml<'a>(&'a str);

enum Tag<'a> {
    Open(&'a str),
    Close,
    Empty(&'a str),
}

impl<'a> Xml<'a> {
    fn read(data: &[u8]) -> Result<Value> {
        let text = std::str::from_utf8(data).map_err(|_| bad("neither binary nor UTF-8"))?;
        let mut x = Xml(text.trim_start_matches('\u{feff}'));
        loop {
            match x.tag()? {
                Tag::Open("plist") => break,
                _ => return Err(bad("no plist in it")),
            }
        }
        let t = x.tag()?;
        x.value(t, 0)
    }
    fn until(&mut self, end: &str) -> Result<&'a str> {
        let at = self.0.find(end).ok_or_else(|| bad("cut short"))?;
        let s = &self.0[..at];
        self.0 = &self.0[at + end.len()..];
        Ok(s)
    }
    fn tag(&mut self) -> Result<Tag<'a>> {
        loop {
            if !self.until("<")?.trim().is_empty() {
                return Err(bad("text where there is none"));
            }
            if self.0.starts_with("!--") {
                self.until("-->")?;
            } else if self.0.starts_with(['?', '!']) {
                self.until(">")?;
            } else {
                let t = self.until(">")?;
                if t.starts_with('/') {
                    return Ok(Tag::Close);
                }
                let name = t.trim_end_matches('/').split_whitespace().next().unwrap_or("");
                return Ok(if t.ends_with('/') { Tag::Empty(name) } else { Tag::Open(name) });
            }
        }
    }
    /// An element's text, up to its end.
    fn text(&mut self) -> Result<String> {
        let mut out = String::new();
        loop {
            let s = self.until("<")?;
            let mut rest = s;
            while let Some(i) = rest.find('&') {
                out.push_str(&rest[..i]);
                let end = rest[i..].find(';').ok_or_else(|| bad("an entity without an end"))? + i;
                out.push(match &rest[i + 1..end] {
                    "amp" => '&',
                    "lt" => '<',
                    "gt" => '>',
                    "quot" => '"',
                    "apos" => '\'',
                    e => {
                        let n = e.strip_prefix("#x").map(|h| u32::from_str_radix(h, 16)).or(e.strip_prefix('#').map(str::parse));
                        n.and_then(|n| n.ok()).and_then(char::from_u32).ok_or_else(|| bad("an entity there is not"))?
                    }
                });
                rest = &rest[end + 1..];
            }
            out.push_str(rest);
            if self.0.starts_with("!--") {
                self.until("-->")?;
                continue;
            }
            self.until(">")?;
            return Ok(out.replace("\r\n", "\n"));
        }
    }
    fn value(&mut self, tag: Tag, depth: usize) -> Result<Value> {
        let (name, empty) = match tag {
            Tag::Open(n) => (n, false),
            Tag::Empty(n) => (n, true),
            Tag::Close => return Err(bad("an end without a beginning")),
        };
        if depth > 60 {
            return Err(bad("too deep"));
        }
        if let ("array" | "dict", false) = (name, empty) {
            let (mut list, mut dict) = (Vec::new(), Vec::new());
            loop {
                match (self.tag()?, name) {
                    (Tag::Close, "array") => return Ok(List(list)),
                    (Tag::Close, _) => return Ok(Dict(dict)),
                    (t, "array") => list.push(self.value(t, depth + 1)?),
                    (Tag::Open("key"), _) => {
                        let key = self.text()?;
                        let t = self.tag()?;
                        put(&mut dict, key, self.value(t, depth + 1)?);
                    }
                    _ => return Err(bad("no key where one belongs")),
                }
            }
        }
        let text = if empty { String::new() } else { self.text()? };
        let t = text.trim();
        Ok(match name {
            "array" => List(Vec::new()),
            "dict" => Dict(Vec::new()),
            "true" => Bool(true),
            "false" => Bool(false),
            "string" => Text(text),
            "integer" => Int(match t.strip_prefix("0x") {
                Some(h) => i128::from_str_radix(h, 16),
                None => t.parse(),
            }
            .map_err(|_| bad("an integer that is none"))?),
            "real" => Real(t.parse::<f64>().map_err(|_| bad("a number that is none"))?.to_bits()),
            "data" => Data(crate::base64(t).ok_or_else(|| bad("data that is none"))?),
            _ => return Err(bad(&format!("an element <{name}>"))),
        })
    }
}

impl Value {
    /// Sets what is at `path`, or takes it out.
    pub fn change(&mut self, path: &[String], new: Option<Value>) -> Result<()> {
        let Some((key, rest)) = path.split_first() else {
            *self = new.ok_or_else(|| bad("all of it taken out"))?;
            return Ok(());
        };
        let Dict(d) = self else { return Err(bad(&format!("{key:?} of what is no dictionary"))) };
        if !rest.is_empty() {
            return match d.iter_mut().find(|(k, _)| k == key) {
                Some((_, v)) => v.change(rest, new),
                None => Err(bad(&format!("no {key:?} in it"))),
            };
        }
        match new {
            Some(v) => put(d, key.clone(), v),
            None => d.retain(|(k, _)| k != key),
        }
        Ok(())
    }

    pub fn write(&self) -> Vec<u8> {
        let mut w = Writer::default();
        w.flatten(self);
        w.finish()
    }
}

#[derive(Default)]
struct Writer {
    /// each object's bytes before its references, and those
    objects: Vec<(Vec<u8>, Vec<usize>)>,
    known: HashMap<Vec<u8>, usize>,
}

impl Writer {
    fn token(kind: u8, n: usize) -> Vec<u8> {
        match n {
            0..=14 => vec![kind | n as u8],
            15..=0xff => vec![kind | 15, 0x10, n as u8],
            0x100..=0xffff => [&[kind | 15, 0x11][..], &(n as u16).to_be_bytes()].concat(),
            _ => [&[kind | 15, 0x12][..], &(n as u32).to_be_bytes()].concat(),
        }
    }
    fn text(s: &str) -> Vec<u8> {
        if s.is_ascii() {
            return [&Self::token(0x50, s.len())[..], s.as_bytes()].concat();
        }
        let units: Vec<u16> = s.encode_utf16().collect();
        let mut b = Self::token(0x60, units.len());
        b.extend(units.iter().flat_map(|u| u.to_be_bytes()));
        b
    }
    /// A value that is no container is there once.
    fn once(&mut self, b: Vec<u8>) -> usize {
        if let Some(i) = self.known.get(&b) {
            return *i;
        }
        self.known.insert(b.clone(), self.objects.len());
        self.objects.push((b, Vec::new()));
        self.objects.len() - 1
    }
    fn flatten(&mut self, v: &Value) -> usize {
        let b = match v {
            Bool(b) => vec![8 | u8::from(*b)],
            Int(i) => match i {
                ..0 => [&[0x13][..], &(*i as i64).to_be_bytes()].concat(),
                0..=0xff => vec![0x10, *i as u8],
                0x100..=0xffff => [&[0x11][..], &(*i as u16).to_be_bytes()].concat(),
                0x1_0000..=0xffff_ffff => [&[0x12][..], &(*i as u32).to_be_bytes()].concat(),
                0x1_0000_0000..=0x7fff_ffff_ffff_ffff => [&[0x13][..], &(*i as u64).to_be_bytes()].concat(),
                _ => [&[0x14][..], &i.to_be_bytes()].concat(),
            },
            Real(r) => [&[0x23][..], &r.to_be_bytes()].concat(),
            Date(d) => [&[0x33][..], &d.to_be_bytes()].concat(),
            Data(d) => [&Self::token(0x40, d.len())[..], d].concat(),
            Text(s) => Self::text(s),
            List(l) => {
                let me = self.objects.len();
                self.objects.push((Self::token(0xa0, l.len()), Vec::new()));
                self.objects[me].1 = l.iter().map(|v| self.flatten(v)).collect();
                return me;
            }
            Dict(d) => {
                let me = self.objects.len();
                self.objects.push((Self::token(0xd0, d.len()), Vec::new()));
                let mut sorted: Vec<_> = d.iter().collect();
                sorted.sort_by(|a, b| a.0.chars().cmp(b.0.chars()));
                let mut refs: Vec<usize> = sorted.iter().map(|(k, _)| self.once(Self::text(k))).collect();
                refs.extend(sorted.iter().map(|(_, v)| self.flatten(v)));
                self.objects[me].1 = refs;
                return me;
            }
        };
        self.once(b)
    }
    fn finish(self) -> Vec<u8> {
        let size = |n: usize| match n {
            0..=0xff => 1,
            0x100..=0xffff => 2,
            0x1_0000..=0xffff_ffff => 4,
            _ => 8,
        };
        let number = |out: &mut Vec<u8>, v: usize, n: usize| out.extend(&(v as u64).to_be_bytes()[8 - n..]);
        let refs = size(self.objects.len());
        let (mut out, mut offsets) = (b"bplist00".to_vec(), Vec::new());
        for (b, r) in &self.objects {
            offsets.push(out.len());
            out.extend(b);
            r.iter().for_each(|r| number(&mut out, *r, refs));
        }
        let table = out.len();
        offsets.iter().for_each(|o| number(&mut out, *o, size(table)));
        out.extend([0, 0, 0, 0, 0, 0, size(table) as u8, refs as u8]);
        for n in [self.objects.len(), 0, table] {
            out.extend((n as u64).to_be_bytes());
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn xml_read_and_binary_both_ways() {
        let x = b"<?xml version=\"1.0\"?>\n<!DOCTYPE plist PUBLIC \"a\" \"b\">\n<plist version=\"1.0\">\n<dict><!-- c -->\n<key>A &amp; B</key>
<string>caf\xc3\xa9 &#x41;</string><key>n</key><integer>-5</integer><key>big</key><integer>70000</integer><key>l</key>
<array><true/><false/><string/><real>1.5</real><data>AQID\n</data><dict/></array></dict></plist>";
        let v = read(x).unwrap_or_else(|e| panic!("{e}"));
        let want = Dict(vec![
            ("A & B".into(), Text("caf\u{e9} A".into())),
            ("n".into(), Int(-5)),
            ("big".into(), Int(70000)),
            (
                "l".into(),
                List(vec![
                    Bool(true),
                    Bool(false),
                    Text(String::new()),
                    Real(1.5f64.to_bits()),
                    Data(vec![1, 2, 3]),
                    Dict(vec![]),
                ]),
            ),
        ]);
        assert_eq!(v, want);
        let mut again = read(&v.write()).unwrap_or_else(|e| panic!("{e}"));
        assert_eq!(again.write(), v.write());
        again.change(&["n".into()], None).unwrap_or_else(|e| panic!("{e}"));
        again.change(&["l".into()], Some(Int(1))).unwrap_or_else(|e| panic!("{e}"));
        let Dict(d) = again else { panic!() };
        assert_eq!(d.len(), 3);
    }

    #[test]
    fn damaged_ones_are_refused() {
        let good = Dict(vec![("a".into(), List(vec![Int(1), Text("b".into())]))]).write();
        for i in 0..good.len() {
            let _ = read(&good[..i]);
            let mut b = good.clone();
            b[i] ^= 0x55;
            let _ = read(&b);
        }
        assert!(read(b"<plist><dict><key>a</key>").is_err());
    }
}
