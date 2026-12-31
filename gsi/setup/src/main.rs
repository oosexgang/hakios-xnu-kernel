//! darwin-setup: iOS put onto the phone, by the phone (doc/gsi/setup.md).
#![warn(clippy::all)]

mod aea;
mod aes;
mod lzfse;
mod plist;
mod recipe;
mod sha;
mod source;
mod unpack;

use recipe::Recipe;
use source::Source;
use std::fmt;
use std::fs::File;
use std::os::unix::fs::FileExt;
use std::path::Path;

pub struct Error(pub String);
pub type Result<T> = std::result::Result<T, Error>;
impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        f.write_str(&self.0)
    }
}
impl From<std::io::Error> for Error {
    fn from(e: std::io::Error) -> Self {
        Self(e.to_string())
    }
}

pub fn say(what: &str) {
    eprintln!("darwin-setup: {what}");
}

pub fn base64(s: &str) -> Option<Vec<u8>> {
    let (mut out, mut bits, mut n) = (Vec::new(), 0u32, 0);
    for c in s.bytes().filter(|c| !c.is_ascii_whitespace() && *c != b'=') {
        let v = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/".iter().position(|x| *x == c)?;
        bits = bits << 6 | v as u32;
        n += 6;
        if n >= 8 {
            n -= 8;
            out.push((bits >> n) as u8);
        }
    }
    Some(out)
}

/// What the file system of `dir` has free for anybody.
fn free_space(dir: &Path) -> Result<u64> {
    let out = std::process::Command::new("df").arg("-kP").arg(dir).output()?;
    let text = String::from_utf8_lossy(&out.stdout);
    let words = text.lines().last().unwrap_or("").split_whitespace().nth(3).and_then(|w| w.parse::<u64>().ok());
    words.map(|k| k * 1024).ok_or_else(|| Error("df does not say how much is free".into()))
}

/// An image decrypted into a file, as it is: for the recipe's maker.
struct Whole(File);
impl aea::Sink for Whole {
    fn put(&self, at: u64, data: &[u8]) -> Result<()> {
        Ok(self.0.write_all_at(data, at)?)
    }
    fn progress(&self, _: Option<u32>, _: u64, _: u64) -> Result<()> {
        Ok(())
    }
}

const USAGE: &str = "usage: darwin-setup list IPSW
       darwin-setup decrypt IPSW MEMBER OUT
       darwin-setup sums RECIPE SUMS IPSW DIR     (makes the volume, and SUMS of it)
       darwin-setup install RECIPE SUMS [IPSW] DIR
       darwin-setup about RECIPE DIR              (its name; bytes to be read, bytes of room, 1: all is read already)
IPSW: a file, or an address of Apple's; DARWIN_FETCH: the command that runs fetch/Fetch.java";

fn run() -> Result<()> {
    if !(std::arch::is_aarch64_feature_detected!("aes") && std::arch::is_aarch64_feature_detected!("sha2")) {
        return Err(Error("this processor has no instructions for AES and SHA-2".into()));
    }
    let args: Vec<String> = std::env::args().skip(1).collect();
    let fetcher = || std::env::var("DARWIN_FETCH").unwrap_or_default().split_whitespace().map(String::from).collect();
    match args.iter().map(String::as_str).collect::<Vec<_>>()[..] {
        ["list", place] => {
            for m in source::members(&mut Source::open(place, fetcher())?)? {
                println!("{:12} {} {}", m.size, m.method, m.name);
            }
        }
        ["decrypt", place, name, out] => {
            let mut s = Source::open(place, fetcher())?;
            let m = source::members(&mut s)?.into_iter().find(|m| m.name == name).ok_or_else(|| Error(format!("no {name}")))?;
            let mut f = source::member(&mut s, &m)?;
            let head = aea::header(&mut f)?;
            let ask = format!("key {} {} {}", head.url, head.encapsulated, head.wrapped);
            let key = source::Fetcher::new(fetcher()).small(&ask, 32)?;
            aea::decrypt(&mut f, &head, &key, 0, &Whole(File::create(out)?))?;
        }
        ["sums", recipe, sums, place, dir] => {
            recipe::cook(&Recipe::read(recipe.as_ref())?, sums.as_ref(), false, place, fetcher(), dir.as_ref())?;
        }
        ["about", recipe, dir] => {
            let r = Recipe::read(recipe.as_ref())?;
            println!("{}\n{} {} {}", r.name, r.packed, r.size + r.scratch, recipe::downloaded(&r, dir.as_ref()) as u32);
        }
        ["install", recipe, sums, ref rest @ .., dir] if rest.len() < 2 => {
            let r = Recipe::read(recipe.as_ref())?;
            recipe::cook(&r, sums.as_ref(), true, rest.first().unwrap_or(&r.url.as_str()), fetcher(), dir.as_ref())?;
        }
        ["pacstrip", ..] => std::process::exit(unpack::pacstrip(&args)),
        _ => return Err(Error(USAGE.into())),
    }
    Ok(())
}

fn main() {
    if let Err(e) = run() {
        say(&e.to_string());
        std::process::exit(1);
    }
}
