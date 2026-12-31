//! Apple's encrypted archives (AEA1, profile 1), in which an IPSW's disk images are since iOS 18: a root header, then
//! clusters of segments, every part under a key and a MAC of its own, each segment compressed and with its SHA-256.
//! The key is Apple's server's to give, for anybody who asks (key-url in the archive); the fetcher asks for it.

use crate::aes::Aes256;
use crate::sha::{hkdf, hkdf_expand, hkdf_extract, hmac, sha256};
use crate::source::Stream;
use crate::{Error, Result};
use std::sync::Mutex;
use std::sync::atomic::{AtomicUsize, Ordering};

pub struct Header {
    pub url: String,
    pub encapsulated: String,
    pub wrapped: String,
    profile: u32,
    auth: Vec<u8>,
}

fn bad(what: &str) -> Error {
    Error(format!("the encrypted image: {what}"))
}
fn u32_at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn u64_at(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}

/// A string of a JSON object of nothing but strings.
fn json_string(json: &str, key: &str) -> Option<String> {
    let at = json.find(&format!("\"{key}\""))? + key.len() + 2;
    let rest = json[at..].trim_start().strip_prefix(':')?.trim_start().strip_prefix('"')?;
    Some(rest[..rest.find('"')?].replace("\\/", "/"))
}

pub fn header(f: &mut Stream) -> Result<Header> {
    let mut head = [0; 12];
    f.read_exact(&mut head)?;
    let (profile, n) = (u32_at(&head, 4), u32_at(&head, 8) as usize);
    if head[..4] != *b"AEA1" || profile & 0xff_ffff != 1 || n > 1 << 20 {
        return Err(bad("not of the kind known here"));
    }
    let mut auth = vec![0; n];
    f.read_exact(&mut auth)?;
    let (mut url, mut reply, mut p) = (String::new(), String::new(), 0);
    while p + 4 <= n {
        let len = u32_at(&auth, p) as usize;
        if len < 4 || len > n - p {
            return Err(bad("its metadata is damaged"));
        }
        let field = &auth[p + 4..p + len];
        if let Some(nul) = field.iter().position(|b| *b == 0) {
            let value = String::from_utf8_lossy(&field[nul + 1..]).into_owned();
            match &field[..nul] {
                b"com.apple.wkms.fcs-key-url" => url = value,
                b"com.apple.wkms.fcs-response" => reply = value,
                _ => {}
            }
        }
        p += len;
    }
    let get = |key| json_string(&reply, key).ok_or_else(|| bad("it does not say what its key is wrapped in"));
    Ok(Header { url, encapsulated: get("enc-request")?, wrapped: get("wrapped-key")?, profile, auth })
}

/// A part's keys: for its MAC, for the cipher, and the first counter block.
fn keys(material: [u8; 80]) -> ([u8; 32], Aes256, [u8; 16]) {
    (material[..32].try_into().unwrap(), Aes256::new(material[32..64].try_into().unwrap()), material[64..].try_into().unwrap())
}

/// Where an image's bytes go as they are opened: segments, in no order, from several threads at once.
pub trait Sink: Sync {
    fn put(&self, at: u64, data: &[u8]) -> Result<()>;
    /// `cluster` is whole, `done` of `size` bytes are; what was put before may be counted on after `Ok`.
    fn progress(&self, cluster: Option<u32>, done: u64, size: u64) -> Result<()>;
}

/// The rest of the archive after its header, opened with `key`, into `out`; from cluster `had` on, those before it being
/// there from a run that was broken off.
pub fn decrypt(f: &mut Stream, head: &Header, key: &[u8], had: u32, out: &dyn Sink) -> Result<u64> {
    let mut fixed = [0; 144];
    f.read_exact(&mut fixed)?;
    let (salt, root_mac, sealed) = (&fixed[..32], &fixed[32..64], &fixed[64..112]);
    let mut cluster_mac: [u8; 32] = fixed[112..].try_into().unwrap();
    let main: [u8; 32] = hkdf(key, salt, &[b"AEA_AMK", &head.profile.to_le_bytes()[..]].concat());
    let (mac, aes, iv) = keys(hkdf(&main, b"", b"AEA_RHEK"));
    let length = (32 + head.auth.len() as u64).to_le_bytes();
    if hmac(&mac, &[&cluster_mac, &head.auth, sealed, &length]) != *root_mac {
        return Err(bad("its header does not authenticate: the key is another's"));
    }
    let mut root: [u8; 48] = sealed.try_into().unwrap();
    aes.ctr(&iv, &mut root);
    let (size, segment, per) = (u64_at(&root, 0), u32_at(&root, 16) as usize, u32_at(&root, 20) as usize);
    let (compression, checksum) = (root[24], root[25]);
    if !matches!(compression, b'-' | b'e') || !matches!(checksum, 0 | 2) || segment == 0 || segment > 1 << 26 || per == 0 || per > 1 << 16 {
        return Err(bad("compressed or summed in a way not known here"));
    }
    let entry = if checksum == 2 { 40 } else { 8 };
    let (mut written, mut cluster) = (0, 0u32);
    let workers = std::thread::available_parallelism().map_or(4, |n| n.get());
    while written < size {
        let ckey: [u8; 32] = hkdf(&main, b"", &[b"AEA_CK", &cluster.to_le_bytes()[..]].concat());
        let (mac, aes, iv) = keys(hkdf(&ckey, b"", b"AEA_CHEK"));
        let mut headers = vec![0; entry * per + 32 + 32 * per];
        f.read_exact(&mut headers)?;
        let macs = headers.split_off(entry * per);
        if hmac(&mac, &[&macs, &headers, &(macs.len() as u64).to_le_bytes()]) != cluster_mac {
            return Err(bad(&format!("cluster {cluster} does not authenticate")));
        }
        cluster_mac = macs[..32].try_into().unwrap();
        aes.ctr(&iv, &mut headers);
        let sizes: Vec<(usize, usize)> =
            headers.chunks_exact(entry).map(|h| (u32_at(h, 0) as usize, u32_at(h, 4) as usize)).collect();
        if sizes.iter().any(|(plain, packed)| *plain > segment || *packed > segment) {
            return Err(bad("a segment longer than they are"));
        }
        if cluster < had {
            written += sizes.iter().map(|s| s.0 as u64).sum::<u64>();
            f.skip(sizes.iter().map(|s| s.1 as u64).sum())?;
            cluster += 1;
            continue;
        }
        let prk = hkdf_extract(b"", &ckey);
        // (as many at a time as there are processors twice over: read in order, opened side by side)
        for first in (0..per).step_by(2 * workers) {
            let mut lot = Vec::new();
            for (i, (plain, packed)) in sizes.iter().enumerate().skip(first).take(2 * workers) {
                if *plain != 0 {
                    let mut data = vec![0; *packed];
                    f.read_exact(&mut data)?;
                    lot.push((i, *plain, written, Mutex::new(data)));
                    written += *plain as u64;
                }
            }
            let (next, failed) = (AtomicUsize::new(0), Mutex::new(None));
            std::thread::scope(|s| {
                for _ in 0..workers {
                    s.spawn(|| {
                        while let Some((i, plain, at, data)) = lot.get(next.fetch_add(1, Ordering::Relaxed)) {
                            let mut data = std::mem::take(&mut *data.lock().unwrap());
                            let one = || -> Result<()> {
                                let (mac, aes, iv) = keys(hkdf_expand(&prk, &[b"AEA_SK", &(*i as u32).to_le_bytes()[..]].concat()));
                                if hmac(&mac, &[&data, &0u64.to_le_bytes()]) != macs[32 + 32 * i..64 + 32 * i] {
                                    return Err(bad(&format!("segment {i} of cluster {cluster} does not authenticate")));
                                }
                                aes.ctr(&iv, &mut data);
                                if data.len() != *plain {
                                    let mut open = vec![0; *plain];
                                    crate::lzfse::decode(&data, &mut open).map_err(|e| Error(e.into()))?;
                                    data = open;
                                }
                                if checksum == 2 && sha256(&data)[..] != headers[i * entry + 8..i * entry + 40] {
                                    return Err(bad(&format!("segment {i} of cluster {cluster}: its checksum")));
                                }
                                out.put(*at, &data)
                            }();
                            if let Err(e) = one {
                                *failed.lock().unwrap() = Some(e);
                            }
                        }
                    });
                }
            });
            if let Some(e) = failed.into_inner().unwrap() {
                return Err(e);
            }
            out.progress(None, written, size)?;
        }
        out.progress(Some(cluster), written, size)?;
        cluster += 1;
    }
    if written != size {
        return Err(bad("its size is not what it says"));
    }
    Ok(size)
}
