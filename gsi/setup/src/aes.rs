//! AES-256 in counter mode, by the processor's own instructions: what an encrypted archive's pieces are under.

use std::arch::aarch64::*;

pub struct Aes256 {
    keys: [[u8; 16]; 15],
}

fn sbox() -> [u8; 256] {
    // the inverse in GF(2^8) by powers of 3, then the affine map
    let (mut s, mut p, mut q) = ([0u8; 256], 1u8, 1u8);
    loop {
        p ^= (p << 1) ^ if p & 0x80 != 0 { 0x1b } else { 0 };
        q ^= q << 1;
        q ^= q << 2;
        q ^= q << 4;
        if q & 0x80 != 0 {
            q ^= 0x09;
        }
        s[p as usize] =
            q ^ q.rotate_left(1) ^ q.rotate_left(2) ^ q.rotate_left(3) ^ q.rotate_left(4) ^ 0x63;
        if p == 1 {
            break;
        }
    }
    s[0] = 0x63;
    s
}

impl Aes256 {
    pub fn new(key: &[u8; 32]) -> Self {
        static SBOX: std::sync::OnceLock<[u8; 256]> = std::sync::OnceLock::new();
        let s = SBOX.get_or_init(sbox);
        let mut w = [[0u8; 4]; 60];
        for (i, c) in key.chunks_exact(4).enumerate() {
            w[i].copy_from_slice(c);
        }
        let mut rcon = 1u8;
        for i in 8..60 {
            let mut t = w[i - 1];
            if i % 8 == 0 {
                t.rotate_left(1);
                t = t.map(|b| s[b as usize]);
                t[0] ^= rcon;
                rcon <<= 1;
            } else if i % 8 == 4 {
                t = t.map(|b| s[b as usize]);
            }
            for (j, b) in t.iter().enumerate() {
                w[i][j] = w[i - 8][j] ^ b;
            }
        }
        let mut keys = [[0u8; 16]; 15];
        for (i, k) in keys.iter_mut().enumerate() {
            for j in 0..4 {
                k[4 * j..4 * j + 4].copy_from_slice(&w[4 * i + j]);
            }
        }
        Self { keys }
    }

    /// `data` in counter mode from the counter block `iv`, in place.
    pub fn ctr(&self, iv: &[u8; 16], data: &mut [u8]) {
        // SAFETY: main() has asked for these instructions before anything is deciphered
        unsafe { self.ctr_neon(u128::from_be_bytes(*iv), data) }
    }

    #[target_feature(enable = "neon,aes")]
    unsafe fn ctr_neon(&self, mut counter: u128, data: &mut [u8]) {
        unsafe {
            let mut k = [vdupq_n_u8(0); 15];
            for (v, b) in k.iter_mut().zip(&self.keys) {
                *v = vld1q_u8(b.as_ptr());
            }
            let mut pieces = data.chunks_exact_mut(128);
            for piece in &mut pieces {
                let mut b = [vdupq_n_u8(0); 8];
                for v in &mut b {
                    *v = vld1q_u8(counter.to_be_bytes().as_ptr());
                    counter = counter.wrapping_add(1);
                }
                for key in &k[..13] {
                    for v in &mut b {
                        *v = vaesmcq_u8(vaeseq_u8(*v, *key));
                    }
                }
                for (i, v) in b.iter().enumerate() {
                    let at = piece.as_mut_ptr().add(16 * i);
                    vst1q_u8(at, veorq_u8(vld1q_u8(at), veorq_u8(vaeseq_u8(*v, k[13]), k[14])));
                }
            }
            for piece in pieces.into_remainder().chunks_mut(16) {
                let mut v = vld1q_u8(counter.to_be_bytes().as_ptr());
                counter = counter.wrapping_add(1);
                for key in &k[..13] {
                    v = vaesmcq_u8(vaeseq_u8(v, *key));
                }
                let mut stream = [0u8; 16];
                vst1q_u8(stream.as_mut_ptr(), veorq_u8(vaeseq_u8(v, k[13]), k[14]));
                for (d, s) in piece.iter_mut().zip(stream) {
                    *d ^= s;
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn counter_mode_as_nist_has_it() {
        // SP 800-38A, F.5.5
        let key: [u8; 32] = [
            0x60, 0x3d, 0xeb, 0x10, 0x15, 0xca, 0x71, 0xbe, 0x2b, 0x73, 0xae, 0xf0, 0x85, 0x7d, 0x77, 0x81, 0x1f, 0x35, 0x2c,
            0x07, 0x3b, 0x61, 0x08, 0xd7, 0x2d, 0x98, 0x10, 0xa3, 0x09, 0x14, 0xdf, 0xf4,
        ];
        let iv: [u8; 16] = std::array::from_fn(|i| 0xf0 + i as u8);
        let mut data = [
            0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a, 0xae, 0x2d,
        ];
        Aes256::new(&key).ctr(&iv, &mut data);
        assert_eq!(
            data,
            [
                0x60, 0x1e, 0xc3, 0x13, 0x77, 0x57, 0x89, 0xa5, 0xb7, 0xa7, 0xf5, 0x04, 0xbb, 0xf3, 0xd2, 0x28, 0xf4, 0x43
            ]
        );
    }

    #[test]
    fn eight_at_a_time_as_one() {
        let aes = Aes256::new(&[7; 32]);
        let mut iv = [0xff; 16];
        iv[0] = 1;
        let mut whole = vec![0u8; 300];
        aes.ctr(&iv, &mut whole);
        for (i, want) in whole.chunks(16).enumerate() {
            let at = u128::from_be_bytes(iv).wrapping_add(i as u128).to_be_bytes();
            let mut one = vec![0u8; want.len()];
            aes.ctr(&at, &mut one);
            assert_eq!(one, want);
        }
    }
}
