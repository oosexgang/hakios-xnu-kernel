//! An IPSW, a ZIP64 archive, read in pieces: a file here, or one on Apple's server through the fetcher (fetch/Fetch.java).

use crate::{Error, Result};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::process::{Child, ChildStdin, ChildStdout, Command, Stdio};

/// How often a read that broke off is taken up again, and how long is waited in between, at the most.
const ATTEMPTS: u32 = 60;
const LONGEST_WAIT: u64 = 15;

pub enum Source {
    File(File, u64),
    Net { fetcher: Fetcher, url: String, size: u64 },
}

/// The process that speaks HTTPS: one request a line on its input, "ok LENGTH" or "no WHY" and then the bytes on its output.
pub struct Fetcher {
    command: Vec<String>,
    child: Option<(Child, ChildStdin, ChildStdout)>,
}

impl Fetcher {
    pub fn new(command: Vec<String>) -> Self {
        Self { command, child: None }
    }
    /// The request's answer: how long it is. Its bytes are then to be read from `out()`.
    fn ask(&mut self, request: &str) -> Result<u64> {
        if self.child.is_none() {
            let mut child = Command::new(&self.command[0])
                .args(&self.command[1..])
                .stdin(Stdio::piped())
                .stdout(Stdio::piped())
                .spawn()
                .map_err(|e| Error(format!("{}: {e}", self.command[0])))?;
            let (i, o) = (child.stdin.take().unwrap(), child.stdout.take().unwrap());
            self.child = Some((child, i, o));
        }
        let (_, input, output) = self.child.as_mut().unwrap();
        writeln!(input, "{request}")?;
        input.flush()?;
        let (mut line, mut byte) = (Vec::new(), [0u8]);
        while line.len() < 500 {
            output.read_exact(&mut byte).map_err(|e| Error(format!("the program that asks Apple's server ended: {e}")))?;
            if byte[0] == b'\n' {
                break;
            }
            line.push(byte[0]);
        }
        let line = String::from_utf8_lossy(&line).into_owned();
        match line.split_once(' ') {
            Some(("ok", n)) => n.parse().map_err(|_| Error(format!("the fetcher answered {line:?}"))),
            _ => Err(Error(line.strip_prefix("no ").unwrap_or(&line).to_string())),
        }
    }
    fn stop(&mut self) {
        if let Some((mut child, i, o)) = self.child.take() {
            drop((i, o));
            let _ = child.kill();
            let _ = child.wait();
        }
    }
    pub fn small(&mut self, request: &str, most: u64) -> Result<Vec<u8>> {
        let n = self.ask(request).inspect_err(|_| self.stop())?;
        if n > most {
            self.stop();
            return Err(Error(format!("an answer of {n} bytes")));
        }
        let mut v = vec![0; n as usize];
        if let Err(e) = self.child.as_mut().unwrap().2.read_exact(&mut v) {
            self.stop();
            return Err(e.into());
        }
        Ok(v)
    }
}

impl Drop for Fetcher {
    fn drop(&mut self) {
        self.stop();
    }
}

impl Source {
    pub fn open(place: &str, fetcher: Vec<String>) -> Result<Self> {
        if place.starts_with("https://") {
            let mut fetcher = Fetcher::new(fetcher);
            let size = String::from_utf8_lossy(&fetcher.small(&format!("size {place}"), 32)?)
                .trim()
                .parse()
                .map_err(|_| Error("the server does not say how long the IPSW is".into()))?;
            return Ok(Self::Net { fetcher, url: place.into(), size });
        }
        let f = File::open(place).map_err(|e| Error(format!("{place}: {e}")))?;
        let size = f.metadata()?.len();
        Ok(Self::File(f, size))
    }

    pub fn size(&self) -> u64 {
        match self {
            Self::File(_, n) | Self::Net { size: n, .. } => *n,
        }
    }

    pub fn read(&mut self, at: u64, n: usize) -> Result<Vec<u8>> {
        let mut v = vec![0; n];
        Stream::new(self, at, n as u64).read_exact(&mut v)?;
        Ok(v)
    }
}

/// So many bytes of a source, in order. What breaks off on the way is taken up again where it stopped.
pub struct Stream<'a> {
    source: &'a mut Source,
    at: u64,
    end: u64,
    going: bool,
}

impl<'a> Stream<'a> {
    pub fn new(source: &'a mut Source, at: u64, n: u64) -> Self {
        Self { source, at, end: at + n, going: false }
    }
    pub fn left(&self) -> u64 {
        self.end - self.at
    }
    pub fn skip(&mut self, n: u64) -> Result<()> {
        if n > self.left() {
            return Err(Error("the archive ends too soon".into()));
        }
        self.at += n;
        self.halt();
        Ok(())
    }
    fn halt(&mut self) {
        if let Source::Net { fetcher, .. } = self.source {
            if self.going && self.at != self.end {
                fetcher.stop();
            }
        }
        self.going = false;
    }
    fn some(&mut self, buf: &mut [u8]) -> Result<usize> {
        match self.source {
            Source::File(f, _) => {
                if !self.going {
                    f.seek(SeekFrom::Start(self.at))?;
                }
                self.going = true;
                Ok(f.read(buf)?)
            }
            Source::Net { fetcher, url, .. } => {
                if !self.going {
                    let n = fetcher.ask(&format!("get {url} {} {}", self.at, self.end - 1))?;
                    if n != self.end - self.at {
                        return Err(Error(format!("the server gave {n} bytes for {}", self.end - self.at)));
                    }
                    self.going = true;
                }
                Ok(fetcher.child.as_mut().unwrap().2.read(buf)?)
            }
        }
    }
    pub fn read_exact(&mut self, buf: &mut [u8]) -> Result<()> {
        if buf.len() as u64 > self.left() {
            return Err(Error("the archive ends too soon".into()));
        }
        let (mut have, mut failed) = (0, 0);
        while have < buf.len() {
            let why = match self.some(&mut buf[have..]) {
                Ok(n) if n > 0 => {
                    have += n;
                    self.at += n as u64;
                    failed = 0;
                    continue;
                }
                Ok(_) => Error("the connection closed early".into()),
                Err(e) => e,
            };
            failed += 1;
            if matches!(self.source, Source::File(..)) || failed == ATTEMPTS {
                return Err(why);
            }
            if let Source::Net { fetcher, .. } = self.source {
                fetcher.stop();
            }
            self.going = false;
            crate::say(&format!("the download broke off ({why}): again"));
            std::thread::sleep(std::time::Duration::from_secs(u64::from(failed).min(LONGEST_WAIT)));
        }
        Ok(())
    }
}

impl Drop for Stream<'_> {
    fn drop(&mut self) {
        self.halt();
    }
}

#[derive(Clone, Debug)]
pub struct Member {
    pub name: String,
    pub method: u16,
    pub packed: u64,
    pub size: u64,
    header: u64,
}

fn le(b: &[u8], at: usize, n: usize) -> Result<u64> {
    let b = b.get(at..at + n).ok_or_else(|| Error("the IPSW's directory is cut short".into()))?;
    Ok(b.iter().rev().fold(0, |v, x| v << 8 | u64::from(*x)))
}

pub fn members(source: &mut Source) -> Result<Vec<Member>> {
    let tail_len = source.size().min(65536);
    let tail = source.read(source.size() - tail_len, tail_len as usize)?;
    let find = |magic: &[u8]| tail.windows(4).rposition(|w| w == magic);
    let (size, at) = match find(b"PK\x06\x06") {
        Some(p) => (le(&tail, p + 40, 8)?, le(&tail, p + 48, 8)?),
        None => {
            let p = find(b"PK\x05\x06").ok_or_else(|| Error("this is no IPSW: there is no ZIP directory in it".into()))?;
            (le(&tail, p + 12, 4)?, le(&tail, p + 16, 4)?)
        }
    };
    if size > 1 << 26 || at.checked_add(size).is_none_or(|e| e > source.size()) {
        return Err(Error("the IPSW's directory is damaged".into()));
    }
    let d = source.read(at, size as usize)?;
    let (mut p, mut out) = (0, Vec::new());
    while d.get(p..p + 4) == Some(b"PK\x01\x02") {
        let (nl, el, cl) = (le(&d, p + 28, 2)? as usize, le(&d, p + 30, 2)? as usize, le(&d, p + 32, 2)? as usize);
        let name = d.get(p + 46..p + 46 + nl).ok_or_else(|| Error("the IPSW's directory is cut short".into()))?;
        let mut m = Member {
            name: String::from_utf8_lossy(name).into_owned(),
            method: le(&d, p + 10, 2)? as u16,
            packed: le(&d, p + 20, 4)?,
            size: le(&d, p + 24, 4)?,
            header: le(&d, p + 42, 4)?,
        };
        let (mut q, end) = (p + 46 + nl, p + 46 + nl + el);
        while q + 4 <= end {
            let (tag, n) = (le(&d, q, 2)?, le(&d, q + 2, 2)? as usize);
            if tag == 1 {
                let mut v = q + 4;
                for field in [&mut m.size, &mut m.packed, &mut m.header] {
                    if *field == 0xffff_ffff {
                        *field = le(&d, v, 8)?;
                        v += 8;
                    }
                }
            }
            q += 4 + n;
        }
        out.push(m);
        p = end + cl;
    }
    Ok(out)
}

/// A member's bytes as they lie in the archive.
pub fn member<'a>(source: &'a mut Source, m: &Member) -> Result<Stream<'a>> {
    let head = source.read(m.header, 30)?;
    if head[..4] != *b"PK\x03\x04" {
        return Err(Error(format!("{}: not where the IPSW's directory says", m.name)));
    }
    let at = m.header + 30 + le(&head, 26, 2)? + le(&head, 28, 2)?;
    Ok(Stream::new(source, at, m.packed))
}
