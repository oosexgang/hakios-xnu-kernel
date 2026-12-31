//! The recipe (recipe.py writes it) and the volume made by it: Apple's images taken apart as they come in, their pieces
//! put where the volume has them, what is changed changed there, what is ours added, and the whole compared with the
//! sums the recipe's maker had. A run that was broken off is taken up where it stopped.

use crate::plist::{self, Value};
use crate::sha::sha256;
use crate::source::{self, Fetcher, Source};
use crate::{Error, Result, aea, say, unpack};
use std::fs::{self, File, OpenOptions};
use std::io::Write;
use std::os::unix::fs::{FileExt, MetadataExt};
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};

const MB: u64 = 1 << 20;
/// Each such piece of the volume has its SHA-256 in the sums.
const CHUNK: u64 = 64 * MB;

struct Copy {
    from: u64,
    len: u64,
    to: u64,
    scratch: bool,
}

struct Image {
    member: String,
    kind: u64,
    size: u64,
    /// in order of `from`, none across a MB's end; `first[n]`: the first that begins in the nth MB or after it
    copies: Vec<Copy>,
    first: Vec<usize>,
}

struct Fork {
    kind: u64,
    at: u64,
    len: u64,
    size: u64,
    scratch: bool,
    to: u64,
}

enum New {
    None,
    Is(Value),
    Job(usize),
}

struct List {
    to: u64,
    size: u64,
    source: (u64, u64),
    changes: Vec<(Vec<String>, New)>,
}

enum Piece {
    Ours(Vec<u8>),
    Theirs(usize, usize),
}

pub struct Recipe {
    pub name: String,
    pub url: String,
    pub size: u64,
    pub scratch: u64,
    /// what is read of the IPSW
    pub packed: u64,
    images: Vec<Image>,
    forks: Vec<Fork>,
    rewrite: Vec<(bool, u64, u64)>,
    test: (u64, [u8; 32], u64, u64),
    lists: Vec<List>,
    identity: Vec<Piece>,
    ours: Vec<(u64, usize, usize)>,
    body: Vec<u8>,
    sum: [u8; 32],
}

struct Reader<'a>(&'a [u8], usize);

fn damaged() -> Error {
    Error("the recipe is damaged".into())
}

impl Reader<'_> {
    fn take(&mut self, n: usize) -> Result<&[u8]> {
        let s = self.1.checked_add(n).and_then(|e| self.0.get(self.1..e)).ok_or_else(damaged)?;
        self.1 += n;
        Ok(s)
    }
    fn n(&mut self) -> Result<u64> {
        let (mut v, mut shift) = (0u64, 0);
        loop {
            let b = self.take(1)?[0];
            v |= u64::from(b & 127).checked_shl(shift).ok_or_else(damaged)?;
            if b < 128 {
                return Ok(v);
            }
            shift += 7;
        }
    }
    fn size(&mut self) -> Result<usize> {
        Ok(self.n()? as usize)
    }
    fn blob(&mut self) -> Result<Vec<u8>> {
        let n = self.size()?;
        Ok(self.take(n)?.to_vec())
    }
    fn text(&mut self) -> Result<String> {
        String::from_utf8(self.blob()?).map_err(|_| damaged())
    }
}

impl Recipe {
    pub fn read(path: &Path) -> Result<Self> {
        let f = fs::read(path).map_err(|e| Error(format!("{}: {e}", path.display())))?;
        if f.get(..8) != Some(b"DRWNRCP2") || f.len() < 16 {
            return Err(damaged());
        }
        let total = u64::from_le_bytes(f[8..16].try_into().unwrap()) as usize;
        let (mut body, mut at) = (Vec::with_capacity(total.min(1 << 30)), 16);
        while body.len() < total {
            let n = u32::from_le_bytes(f.get(at..at + 4).ok_or_else(damaged)?.try_into().unwrap()) as usize;
            body.extend(unpack::inflate(f.get(at + 4..at + 4 + n).ok_or_else(damaged)?, (total - body.len()).min(1 << 20))?);
            at += 4 + n;
        }
        let mut r = Reader(&body, 0);
        let (name, url, size) = (r.text()?, r.text()?, r.n()?);
        let (mut images, mut packed) = (Vec::new(), 0);
        for _ in 0..4 {
            let (member, kind) = (r.text()?, r.n()?);
            packed += r.n()?;
            let (size, n) = (r.n()?, r.n()?);
            let (mut copies, mut from) = (Vec::new(), 0u64);
            for _ in 0..n {
                from += r.n()?;
                let (to, mut len) = (r.n()?, r.n()?);
                let (mut a, mut b) = (from, to >> 1);
                while len > 0 {
                    let n = len.min(MB - a % MB);
                    copies.push(Copy { from: a, len: n, to: b, scratch: to & 1 == 1 });
                    a += n;
                    b += n;
                    len -= n;
                }
            }
            copies.sort_by_key(|c| c.from);
            let first = (0..=size.div_ceil(MB)).map(|m| copies.partition_point(|c| c.from < m * MB)).collect();
            images.push(Image { member, kind, size, copies, first });
        }
        let scratch = r.n()?;
        let mut forks = Vec::new();
        for _ in 0..r.n()? {
            forks.push(Fork { kind: r.n()?, at: r.n()?, len: r.n()?, size: r.n()?, scratch: r.n()? == 1, to: r.n()? });
        }
        let mut rewrite = Vec::new();
        for _ in 0..r.n()? {
            rewrite.push((r.n()? == 1, r.n()?, r.n()?));
        }
        let at = r.n()?;
        let test = (at, r.take(32)?.try_into().unwrap(), r.n()?, r.n()?);
        let mut lists = Vec::new();
        for _ in 0..r.n()? {
            let mut l = List { to: r.n()?, size: r.n()?, source: (r.n()?, r.n()?), changes: Vec::new() };
            for _ in 0..r.n()? {
                let kind = r.n()?;
                let mut path = Vec::new();
                for _ in 0..r.n()? {
                    path.push(r.text()?);
                }
                let new = match kind {
                    0 => New::None,
                    1 => New::Is(plist::read(&r.blob()?)?),
                    _ => New::Job(r.size()?),
                };
                l.changes.push((path, new));
            }
            lists.push(l);
        }
        let mut identity = Vec::new();
        for _ in 0..r.n()? {
            identity.push(if r.n()? == 0 { Piece::Ours(r.blob()?) } else { Piece::Theirs(r.size()?, r.size()?) });
        }
        let (mut ours, mut to, mut n) = (Vec::new(), 0, 0);
        for _ in 0..r.n()? {
            to += r.n()?;
            let len = r.size()?;
            ours.push((to, n, len));
            n += len;
        }
        let start = r.1;
        if start.checked_add(n) != Some(body.len()) {
            return Err(damaged());
        }
        ours.iter_mut().for_each(|o| o.1 += start);
        Ok(Self { name, url, size, scratch, packed, images, forks, rewrite, test, lists, identity, ours, sum: sha256(&f), body })
    }
}

/// Whether an earlier run got far enough that nothing is wanted of the IPSW any more.
pub fn downloaded(recipe: &Recipe, dir: &Path) -> bool {
    let s = fs::read_to_string(dir.join("state")).unwrap_or_default();
    let mut words = s.split_whitespace();
    words.next() == Some(&hex(&recipe.sum)) && words.next().and_then(|n| n.parse().ok()).is_some_and(|n: u32| n >= 4)
}

/// What is told to whoever shows it: a line "stage N", then "at DONE SIZE" (stage: what is being done, of six).
fn stage(n: u32, what: &str) {
    println!("stage {n}");
    say(what);
}
fn progress(done: u64, size: u64) {
    println!("at {done} {size}");
}

struct Work {
    dir: PathBuf,
    image: File,
    scratch: File,
    recipe: [u8; 32],
}

impl Work {
    fn file(&self, scratch: bool) -> &File {
        if scratch { &self.scratch } else { &self.image }
    }
    /// How far an earlier run came: (what is done, the clusters of the image after it)
    fn state(&self) -> (u32, u32) {
        let s = fs::read_to_string(self.dir.join("state")).unwrap_or_default();
        let mut words = s.split_whitespace();
        if words.next() != Some(&hex(&self.recipe)) {
            return (0, 0);
        }
        let mut n = || words.next().and_then(|w| w.parse().ok()).unwrap_or(0);
        (n(), n())
    }
    fn set_state(&self, done: u32, clusters: u32) -> Result<()> {
        self.image.sync_data()?;
        self.scratch.sync_data()?;
        let (new, now) = (self.dir.join("state.new"), self.dir.join("state"));
        let mut f = File::create(&new)?;
        writeln!(f, "{} {done} {clusters}", hex(&self.recipe))?;
        f.sync_all()?;
        Ok(fs::rename(new, now)?)
    }
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

struct Spread<'a> {
    work: &'a Work,
    image: &'a Image,
    which: u32,
    shown: AtomicU64,
}

impl aea::Sink for Spread<'_> {
    fn put(&self, at: u64, data: &[u8]) -> Result<()> {
        let end = at + data.len() as u64;
        if end > self.image.size {
            return Err(Error(format!("{} is longer than the recipe has it", self.image.member)));
        }
        let mut i = self.image.first[(at / MB) as usize];
        while let Some(c) = self.image.copies.get(i).filter(|c| c.from < end) {
            i += 1;
            let (a, b) = (c.from.max(at), (c.from + c.len).min(end));
            if a < b {
                self.work.file(c.scratch).write_all_at(&data[(a - at) as usize..(b - at) as usize], c.to + a - c.from)?;
            }
        }
        Ok(())
    }
    fn progress(&self, cluster: Option<u32>, done: u64, size: u64) -> Result<()> {
        if done / (16 * MB) != self.shown.swap(done / (16 * MB), Ordering::Relaxed) || done == size {
            progress(done, size);
        }
        match cluster {
            Some(c) => self.work.set_state(self.which, c + 1),
            None => Ok(()),
        }
    }
}

/// `n` pieces of work by as many threads as there are processors; the first thing that went wrong.
fn side_by_side(n: usize, one: impl Fn(usize) -> Result<()> + Sync) -> Result<()> {
    let (next, failed) = (AtomicUsize::new(0), Mutex::new(None));
    std::thread::scope(|s| {
        for _ in 0..std::thread::available_parallelism().map_or(4, |n| n.get()) {
            s.spawn(|| {
                loop {
                    let i = next.fetch_add(1, Ordering::Relaxed);
                    if i >= n || failed.lock().unwrap().is_some() {
                        return;
                    }
                    if let Err(e) = one(i) {
                        *failed.lock().unwrap() = Some(e);
                    }
                }
            });
        }
    });
    failed.into_inner().unwrap().map_or(Ok(()), Err)
}

fn read_at(f: &File, at: u64, n: u64) -> Result<Vec<u8>> {
    let mut v = vec![0; n as usize];
    f.read_exact_at(&mut v, at)?;
    Ok(v)
}

/// The data of an IM4P (DER: "IM4P", what it is, a description, the data), expanded where it is LZFSE.
fn im4p(member: &[u8]) -> Result<Vec<u8>> {
    let bad = || Error("the device tree is no IM4P".into());
    let element = |at: usize| -> Result<(usize, usize)> {
        let short = usize::from(*member.get(at + 1).ok_or_else(bad)?);
        let (len, start) = if short < 128 {
            (short, at + 2)
        } else {
            let n = member.get(at + 2..at + 2 + (short & 127)).filter(|n| n.len() <= 4).ok_or_else(bad)?;
            (n.iter().fold(0, |v, b| v << 8 | usize::from(*b)), at + 2 + n.len())
        };
        if start + len > member.len() { Err(bad()) } else { Ok((start, start + len)) }
    };
    let mut at = element(0)?.0;
    for _ in 0..3 {
        at = element(at)?.1;
    }
    let (start, end) = element(at)?;
    let data = &member[start..end];
    if !data.starts_with(b"bvx") {
        return Ok(data.to_vec());
    }
    let mut out = vec![0; crate::lzfse::length(data).map_err(|e| Error(e.into()))?];
    crate::lzfse::decode(data, &mut out).map_err(|e| Error(e.into()))?;
    Ok(out)
}

/// The volume and the identity, in `dir`, from the IPSW at `place`. `sums`: what the volume must be, or a file that is
/// written with what it is (`check` false: the recipe's maker).
pub fn cook(recipe: &Recipe, sums: &Path, check: bool, place: &str, fetcher: Vec<String>, dir: &Path) -> Result<()> {
    fs::create_dir_all(dir)?;
    let open = |name: &str, size: u64| -> Result<File> {
        let f = OpenOptions::new().read(true).write(true).create(true).truncate(false).open(dir.join(name))?;
        f.set_len(size)?;
        Ok(f)
    };
    let work = Work {
        dir: dir.into(),
        image: open("system.part", recipe.size)?,
        scratch: open("scratch.part", recipe.scratch)?,
        recipe: recipe.sum,
    };
    let (done, clusters) = work.state();
    let had = 512 * (work.image.metadata()?.blocks() + work.scratch.metadata()?.blocks());
    let free = crate::free_space(dir)?;
    if recipe.size + recipe.scratch > had + free {
        return Err(Error(format!(
            "there is not the room: {} GB more are needed, {} are free",
            (recipe.size + recipe.scratch - had).div_ceil(1000 * 1000 * 1000),
            free / (1000 * 1000 * 1000)
        )));
    }
    if done < 4 {
        let mut s = Source::open(place, fetcher.clone())?;
        let members = source::members(&mut s)?;
        for (i, image) in recipe.images.iter().enumerate().skip(done as usize) {
            stage(i as u32 + 1, &format!("{} of {}", image.member, recipe.name));
            let m = members
                .iter()
                .find(|m| m.name == image.member)
                .ok_or_else(|| Error(format!("this is not the IPSW of {}: no {} in it", recipe.name, image.member)))?;
            let mut f = source::member(&mut s, m)?;
            let to = Spread { work: &work, image, which: i as u32, shown: AtomicU64::new(0) };
            let had = if i as u32 == done { clusters } else { 0 };
            if image.kind == 0 {
                let head = aea::header(&mut f)?;
                let key = Fetcher::new(fetcher.clone())
                    .small(&format!("key {} {} {}", head.url, head.encapsulated, head.wrapped), 32)?;
                if aea::decrypt(&mut f, &head, &key, had, &to)? != image.size {
                    return Err(Error(format!("{} is not as long as the recipe has it", image.member)));
                }
            } else {
                if m.packed > 64 * MB || m.size > 256 * MB {
                    return Err(Error(format!("{} is not what it is in the IPSW of {}", m.name, recipe.name)));
                }
                let mut data = vec![0; m.packed as usize];
                f.read_exact(&mut data)?;
                if m.method == 8 {
                    data = unpack::inflate(&data, m.size as usize)?;
                }
                if data.len() as u64 != image.size {
                    return Err(Error(format!("{} is not as long as the recipe has it", image.member)));
                }
                if image.kind == 1 {
                    aea::Sink::put(&to, 0, &data)?;
                } else {
                    let tree = im4p(&data)?;
                    let mut out = Vec::new();
                    for p in &recipe.identity {
                        out.extend(match p {
                            Piece::Ours(b) => b,
                            Piece::Theirs(at, n) => tree.get(*at..at + n).ok_or_else(|| Error("another device tree".into()))?,
                        });
                    }
                    let f = File::create(dir.join("identity.idnt"))?;
                    f.write_all_at(&out, 0)?;
                    f.sync_all()?;
                }
            }
            work.set_state(i as u32 + 1, 0)?;
        }
    }
    if done < 5 {
        stage(5, "what is changed, changed");
        side_by_side(recipe.forks.len(), |i| {
            let f = &recipe.forks[i];
            let data = unpack::fork(f.kind, &read_at(&work.scratch, f.at, f.len)?, f.size as usize)?;
            Ok(work.file(f.scratch).write_all_at(&data, f.to)?)
        })?;
        progress(1, 4);
        let line = |r: &(bool, u64, u64)| format!("{} {} {}\n", if r.0 { "cache" } else { "macho" }, r.1, r.2);
        pacstrip(&work, "0", recipe.rewrite.iter().filter(|r| r.0).map(line).collect())?;
        let (at, value, start, len) = recipe.test;
        work.image.write_all_at(&value, at)?;
        pacstrip(&work, "0", format!("sign {start} {len}\n"))?;
        progress(2, 4);
        let programs: Vec<_> = recipe.rewrite.iter().filter(|r| !r.0).collect();
        side_by_side(programs.len().div_ceil(100), |i| {
            pacstrip(&work, &i.to_string(), programs.iter().skip(100 * i).take(100).map(|r| line(r)).collect())
        })?;
        progress(3, 4);
        let mut values: Vec<Value> = Vec::new();
        for l in &recipe.lists {
            let mut v = match l.source {
                (_, 0) => Value::Dict(Vec::new()),
                (at, n) => plist::read(&read_at(&work.scratch, at, n)?)?,
            };
            for (path, new) in &l.changes {
                let new = match new {
                    New::None => None,
                    New::Is(v) => Some(v.clone()),
                    New::Job(i) => Some(values.get(*i).ok_or_else(damaged)?.clone()),
                };
                v.change(path, new)?;
            }
            let out = v.write();
            if out.len() as u64 != l.size {
                return Err(Error(format!("a property list of {} bytes came out with {}", l.size, out.len())));
            }
            work.image.write_all_at(&out, l.to)?;
            values.push(v);
        }
        for (to, at, len) in &recipe.ours {
            work.image.write_all_at(&recipe.body[*at..at + len], *to)?;
        }
        work.set_state(5, 0)?;
    }
    stage(6, "the whole compared with what it must be");
    let count = recipe.size.div_ceil(CHUNK) as usize;
    let (made, compared) = (Mutex::new(vec![[0u8; 32]; count]), AtomicU64::new(0));
    side_by_side(count, |i| {
        let mut h = crate::sha::Sha256::new();
        let (mut at, end) = (i as u64 * CHUNK, ((i as u64 + 1) * CHUNK).min(recipe.size));
        while at < end {
            let n = (4 * MB).min(end - at);
            h.update(&read_at(&work.image, at, n)?);
            at += n;
        }
        made.lock().unwrap()[i] = h.finish();
        progress(compared.fetch_add(1, Ordering::Relaxed) + 1, count as u64);
        Ok(())
    })?;
    let made = [&recipe.sum[..], made.into_inner().unwrap().concat().as_slice()].concat();
    if !check {
        fs::write(sums, &made)?;
    } else if fs::read(sums)? != made {
        // (all of it again the next time: what came out wrong is not known to be the last thing done)
        fs::remove_file(dir.join("state"))?;
        return Err(Error("what came out is not what the recipe's maker had".into()));
    }
    fs::rename(dir.join("system.part"), dir.join("system.apfs"))?;
    fs::remove_file(dir.join("scratch.part"))?;
    fs::remove_file(dir.join("state"))?;
    File::open(dir)?.sync_all()?;
    say(&format!("{} is ready", recipe.name));
    Ok(())
}

/// pacstrip over the places in `list`, in a process of its own.
fn pacstrip(work: &Work, name: &str, list: String) -> Result<()> {
    let (list_at, me) = (work.dir.join(format!("list.{name}")), std::env::current_exe()?);
    fs::write(&list_at, list)?;
    let out = std::process::Command::new(me)
        .args(["pacstrip".as_ref(), "place".as_ref(), work.dir.join("system.part").as_os_str(), list_at.as_os_str()])
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .output()?;
    fs::remove_file(list_at)?;
    if !out.status.success() {
        let why = String::from_utf8_lossy(&out.stderr);
        return Err(Error(format!("pacstrip ended with {}: {}", out.status, why.lines().last().unwrap_or(""))));
    }
    Ok(())
}
