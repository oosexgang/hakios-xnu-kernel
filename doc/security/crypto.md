# Cryptography

Darwin's kernel ships in source without its cryptography: the ciphers come from a closed extension, corecrypto, which
this project does not have and cannot load. `osfmk/minicrypto/` is what takes its place. It fills in the kernel's own table of calls
(`struct crypto_functions`), so everything above it, from code signing to IPsec, is Apple's unchanged code.

Only published standards are here, each written from its document and each checked against the document's own examples. There
are no Apple keys, certificates or identities, nothing that stands in for them, and nothing that gets round another
system's protection.

## What there is

| File | What | Standard | Who asks |
| --- | --- | --- | --- |
| `mc_digests.c`, `mc_sha_arm.c` | SHA-1, SHA-256, SHA-384, SHA-512, MD5, HMAC over each | FIPS 180-4, RFC 1321, RFC 2104 | Code signing: every page of a program before it runs. IPsec, TCP, the random generator |
| `mc_aes_block.c` | The AES block cipher, keys of 128, 192 and 256 bits | FIPS 197 | The modes below |
| `mc_aes.c` | ECB, CBC, CTR | SP 800-38A | TCP's first sequence numbers, IPsec, CommonCrypto's device |
| `mc_aes_xts.c` | XTS | IEEE 1619, SP 800-38E | Swap, the compressor's store, volumes |
| `mc_aes_gcm.c`, `mc_ghash.c` | GCM | SP 800-38D | IPsec |
| `mc_chacha.c`, `mc_poly1305.c`, `mc_chachapoly.c` | ChaCha20-Poly1305 | RFC 8439 | IPsec (RFC 7634); ChaCha20 alone for the random generators |
| `mc_cts.c` | CBC with ciphertext stealing, the last two blocks always changing places | RFC 3962, SP 800-38A's addendum (CS3) | Kerberos for NFS, in a kernel built with it |
| `mc_rsa.c` | RSA signatures verified: PKCS #1 v1.5, keys of 1024 to 4096 bits | RFC 8017 | libkern's `rsa_verify_pkcs1v15()`: a disk image's chunk list, in a kernel built with it |
| `mc_provider.c` | The table, the kernel's random numbers: HMAC-DRBG (SP 800-90A) with ChaCha20 per CPU | | Everything |
| `mc_cpu.c` | Which of the processor's instructions there are (`ID_AA64ISAR0_EL1`) | | The above |

**Refused:** DES and 3DES. Both are broken, and IPsec still offers them: each call fails, and what it should have written is
zeroed. **Not there:** elliptic curves, which the kernel's table has no place for, and anything that signs: there is no
private key in the kernel. No pointer of the table is empty, so no caller finds a zero there and stops the kernel.

## How it is written

- **No time that depends on a secret.** Nothing is looked up in memory at a place a key or a text decides, and no branch is
  taken on one: the cache and the branch predictor are shared with programs that can measure them. AES's S-box is computed
  by the processor, or a whole table is read for each byte; GHASH is a multiplication, not the usual table of multiples.
  RSA is the exception and needs none of it: a public key, a signature and a digest are no secrets.
- **A signature is compared, not read.** The one right encoding of the digest is built and must be what the signature gives,
  byte for byte. Taking the padding and the ASN.1 apart instead is how verifiers have been made to accept forgeries.
- **Two forms of each.** One in C, for any machine, and one in the processor's instructions where it has them. Both give
  the same bytes. (RSA and ciphertext stealing have one, the second over AES in either.) At boot the portable ones are tried first, then the processor's, on the standards' examples; the kernel
  stops with the name of the one that failed, rather than run with a cipher that is wrong.
- **What is misused is refused.** A key of a length the cipher does not have, a context with no key, calls out of their
  order, a nonce spent already, more text than a counter has room for: an error, and zeros where the text would have gone.
- **Tags are compared in constant time**, and a forged message's right tag is told to nobody.
- **Keys do not stay behind** on the stack: what was made of one is cleared before a call returns.

## Speed

One core of an M1 Pro, 64 KB at a time, in MB/s. A phone's core is slower; nobody has measured one yet.

| | Before | Portable | With the instructions |
| --- | --- | --- | --- |
| AES-128-ECB | 118 | 207 | 14200 |
| AES-128-CBC, decrypt | 44 | 145 | 6070 |
| AES-128-CTR | 126 | 218 | 3350 |
| AES-128-XTS | none | 214 | 3120 |
| AES-128-GCM | none | 164 | 4140 |
| ChaCha20-Poly1305 | refused | 715 | 910 |
| SHA-1 | 236 | 236 | 2280 |
| SHA-256 | 220 | 220 | 2190 |
| SHA-512 | 337 | 337 | 1445 |

## Testing

`tests/minicrypto_test.c` is part of `make check`: the standards' examples, every form against the others and against
the mode's plain definition, and all that must be refused. `tests/crypto_vectors.py` goes further and needs two things
from outside, Wycheproof's vectors and Python's `cryptography` package:

```sh
git clone --depth 1 https://github.com/C2SP/wycheproof
tests/crypto_vectors.py --xnu TREE --vectors wycheproof/testvectors_v1
```

On 2026-12-20: 2037 of Wycheproof's checks and 10000 random ones against OpenSSL, through each form, none wrong. On
2026-12-23, with ciphertext stealing and RSA: 24000 random ones through each form, and 3240 signatures by nine kinds of keys, one
in nine right and the others wrong in eight ways (a bit changed, the padding, the digest not at the end, another text),
none taken for the other. Wycheproof's RSA files are read too, and have not been run. **Seen:** the host
tests, and a kernel that compiles with all of it. **Not seen yet:** a phone started with it.

## Adding one

1. The algorithm in its own `osfmk/minicrypto/mc_NAME.c`, from its standard, named at the top with the section. Portable first.
2. A line for it in the kernel's `osfmk/conf/files`, in an assembled tree, then `makedefs/export.sh`
   ([CONTRIBUTING.md](../../.github/CONTRIBUTING.md)).
3. A boot self-test with one of the standard's examples, called from `mc_selftests()`.
4. Its row in `minicrypto_test.c`, with what it must refuse, and in `crypto_vectors.py`.
5. Only then the pointer in `mc_funcs`.
