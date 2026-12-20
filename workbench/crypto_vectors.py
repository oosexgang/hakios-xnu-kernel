#!/usr/bin/env python3
"""The kernel's ciphers (crypto/) against Wycheproof's test vectors and against OpenSSL.

    workbench/crypto_vectors.py --xnu TREE [--vectors DIR] [--random N] [--seed N]

TREE is an assembled kernel tree (kernel/assemble.sh): corecrypto's headers and the few files of it the kernel has in
source come from there. DIR has Wycheproof's JSON files (github.com/C2SP/wycheproof, testvectors_v1), which are not kept
here: aes_gcm, chacha20_poly1305, aes_xts, aes_cbc_pkcs5 and hmac_sha*, each with _test.json at its end; what is missing
is said and skipped. The random cases need Python's `cryptography' package, and are skipped without it.

Every case runs through the portable code and, on arm64, through the processor's instructions, and cut in two at a random
place. Exit status 1 when anything differs.
"""
import argparse
import ctypes
import json
import pathlib
import platform
import random
import subprocess
import sys
import tempfile

TOP = pathlib.Path(__file__).resolve().parent.parent
KERNEL_SIDE = ("mc_provider.c", "mc_cpu.c")     # random numbers, and a register no program may read
CORECRYPTO = ("ccsha256_ltc_compress", "ccsha256_K", "ccsha256_initial_state", "ccdigest_init", "ccdigest_update",
              "ccdigest_final_64be", "cchmac_init", "cchmac_update", "cchmac_final", "cchmac", "cc_clear", "cc_cmp_safe")


def build(xnu, work, cc):
    """crypto/ as a library for this machine."""
    headers = work / "include"
    headers.mkdir()
    # (corecrypto's alone: beside them lie the kernel's own stdint.h and Availability.h)
    (headers / "corecrypto").symlink_to(xnu / "EXTERNAL_HEADERS/corecrypto")
    sources = [p for p in sorted((TOP / "crypto").glob("*.c")) if p.name not in KERNEL_SIDE]
    sources += [xnu / "osfmk/corecrypto" / f"{name}.c" for name in CORECRYPTO]
    library = work / "crypto_vectors.so"
    subprocess.run([cc, "-std=gnu11", "-O2", "-Wall", "-Wno-parentheses", "-fPIC", "-shared", "-DCC_DIT_MAYBE_SUPPORTED=0",
                    "-D__unused=__attribute__((unused))", f"-I{TOP / 'crypto'}", f"-I{headers}",
                    f"-I{xnu / 'osfmk/corecrypto'}", TOP / "workbench/crypto_vectors.c", *sources, "-o", library], check=True)
    return Kernel(ctypes.CDLL(str(library)))


class Kernel:
    """The library's calls with bytes in and out; None where it refused."""

    def __init__(self, library):
        self.lib = library
        self.cut = 0

    def instructions(self, on):
        self.lib.cv_instructions(int(on))

    @staticmethod
    def _s(data):
        return ctypes.c_size_t(len(data)), bytes(data)

    def aes_gcm(self, key, iv, aad, data, tag=None, tag_len=16):
        out, mark = ctypes.create_string_buffer(len(data) + 1), ctypes.create_string_buffer(tag or bytes(16), 16)
        rc = self.lib.cv_aes_gcm(int(tag is not None), *self._s(key), *self._s(iv), *self._s(aad), *self._s(data), out,
                                 ctypes.c_size_t(self.cut), mark, ctypes.c_size_t(len(tag) if tag else tag_len))
        return None if rc else (out.raw[:len(data)] if tag is not None else out.raw[:len(data)] + mark.raw[:tag_len])

    def chacha20_poly1305(self, key, nonce, aad, data, tag=None):
        out, mark = ctypes.create_string_buffer(len(data) + 1), ctypes.create_string_buffer(tag or bytes(16), 16)
        rc = self.lib.cv_chacha20_poly1305(int(tag is not None), key, nonce, *self._s(aad), *self._s(data), out,
                                           ctypes.c_size_t(self.cut), mark)
        return None if rc else (out.raw[:len(data)] if tag is not None else out.raw[:len(data)] + mark.raw)

    def aes_xts(self, decrypt, key, iv, data):
        out, half = ctypes.create_string_buffer(len(data) + 1), len(key) // 2
        rc = self.lib.cv_aes_xts(int(decrypt), *self._s(key[:half]), key[half:], iv, *self._s(data), out,
                                 ctypes.c_size_t(self.cut))
        return None if rc else out.raw[:len(data)]

    def aes_cbc(self, decrypt, key, iv, data):
        out = ctypes.create_string_buffer(len(data) + 1)
        return None if self.lib.cv_aes_cbc(int(decrypt), *self._s(key), iv, *self._s(data), out) else out.raw[:len(data)]

    def hmac(self, digest, key, data):
        out = ctypes.create_string_buffer(64)
        return None if self.lib.cv_hmac(digest.encode(), *self._s(key), *self._s(data), out) else out.raw


def wycheproof(kernel, directory):
    """(how many cases ran, what went wrong)"""
    ran, wrong = 0, []

    def cases(name):
        path = directory / f"{name}_test.json"
        if not path.is_file():
            print(f"crypto_vectors: no {path.name}: skipped")
            return
        for group in json.loads(path.read_text())["testGroups"]:
            for test in group["tests"]:
                fields = {k: bytes.fromhex(v) for k, v in test.items()
                          if k in ("key", "iv", "aad", "msg", "ct", "tag")}
                yield group, test["tcId"], test["result"] == "valid", fields
                kernel.cut = random.randrange(0, 80)

    def check(name, case, good, what):
        nonlocal ran
        ran += 1
        if not good:
            wrong.append(f"{name} {case}: {what}")

    for name, call in (("aes_gcm", kernel.aes_gcm), ("chacha20_poly1305", kernel.chacha20_poly1305)):
        for group, case, valid, f in cases(name):
            if name == "chacha20_poly1305" and len(f["iv"]) != 12:
                continue        # the kernel's call has no room for another length
            plain = call(f["key"], f["iv"], f["aad"], f["ct"], f["tag"])
            check(name, case, (plain == f["msg"]) if valid else plain is None, "decrypted" if plain else "refused")
            if valid:
                check(name, case, call(f["key"], f["iv"], f["aad"], f["msg"]) == f["ct"] + f["tag"], "encrypted otherwise")

    for group, case, valid, f in cases("aes_xts"):
        if len(f["msg"]) % 16 or len(f["key"]) not in (32, 64):
            continue            # whole blocks only, and XTS has no AES-192
        iv = f["iv"].ljust(16, b"\0")
        check("aes_xts", case, (kernel.aes_xts(False, f["key"], iv, f["msg"]) == f["ct"]) == valid, "encrypt")
        check("aes_xts", case, (kernel.aes_xts(True, f["key"], iv, f["ct"]) == f["msg"]) == valid, "decrypt")

    for group, case, valid, f in cases("aes_cbc_pkcs5"):
        if not valid:
            continue            # (its wrong ones are wrong padding, which the kernel's callers see to)
        pad = 16 - len(f["msg"]) % 16
        padded = f["msg"] + bytes([pad]) * pad
        check("aes_cbc", case, kernel.aes_cbc(False, f["key"], f["iv"], padded) == f["ct"], "encrypt")
        check("aes_cbc", case, kernel.aes_cbc(True, f["key"], f["iv"], f["ct"]) == padded, "decrypt")

    for digest in ("sha1", "sha256", "sha384", "sha512"):
        for group, case, valid, f in cases(f"hmac_{digest}"):
            got = kernel.hmac(digest, f["key"], f["msg"])[:group["tagSize"] // 8]
            check(f"hmac_{digest}", case, (got == f["tag"]) == valid, "the tag")
    return ran, wrong


def against_openssl(kernel, count):
    """Random keys, texts, lengths and cuts; each AEAD's message is also forged by a bit and must be refused."""
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM, ChaCha20Poly1305
    ran, wrong, data = 0, [], random.randbytes

    def check(name, good, *about):
        nonlocal ran
        ran += 1
        if not good:
            wrong.append(f"{name}, random: " + " ".join(map(str, about)))

    for _ in range(count):
        kernel.cut = random.randrange(0, 600)
        text, aad = data(random.randrange(0, 900)), data(random.randrange(0, 90))
        key, iv = data(random.choice((16, 24, 32))), data(12 if random.random() < 0.5 else random.randrange(8, 60))
        for name, call, want, k, n in (
                ("aes_gcm", kernel.aes_gcm, AESGCM(key).encrypt(iv, text, aad), key, iv),
                ("chacha20_poly1305", kernel.chacha20_poly1305, None, data(32), data(12))):
            want = want or ChaCha20Poly1305(k).encrypt(n, text, aad)
            check(name, call(k, n, aad, text) == want, len(k), len(n), len(aad), len(text))
            check(name, call(k, n, aad, want[:-16], want[-16:]) == text, "decrypt", len(k), len(n), len(aad), len(text))
            at = random.randrange(0, len(want) * 8)
            forged = bytearray(want)
            forged[at // 8] ^= 1 << at % 8
            check(name, call(k, n, aad, bytes(forged[:-16]), bytes(forged[-16:])) is None, "a forgery passed, bit", at)
        key, iv, blocks = data(random.choice((32, 64))), data(16), data(16 * random.randrange(1, 70))
        theirs = Cipher(algorithms.AES(key), modes.XTS(iv)).encryptor().update(blocks)
        check("aes_xts", kernel.aes_xts(False, key, iv, blocks) == theirs, len(key), len(blocks))
        check("aes_xts", kernel.aes_xts(True, key, iv, theirs) == blocks, "decrypt", len(key), len(blocks))
        key = data(random.choice((16, 24, 32)))
        theirs = Cipher(algorithms.AES(key), modes.CBC(iv)).encryptor().update(blocks)
        check("aes_cbc", kernel.aes_cbc(False, key, iv, blocks) == theirs, len(key), len(blocks))
        check("aes_cbc", kernel.aes_cbc(True, key, iv, theirs) == blocks, "decrypt", len(key), len(blocks))
    return ran, wrong


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--xnu", type=pathlib.Path, required=True, help="an assembled kernel tree")
    p.add_argument("--vectors", type=pathlib.Path, help="Wycheproof's testvectors_v1")
    p.add_argument("--random", type=int, default=1000, metavar="N", help="random cases against OpenSSL (1000)")
    p.add_argument("--seed", type=int, default=1, help="for the random cases and the cuts (1)")
    p.add_argument("--cc", default="cc")
    args = p.parse_args()
    try:
        import cryptography     # noqa: F401
    except ImportError:
        print("crypto_vectors: no `cryptography' package: nothing is compared with OpenSSL")
        args.random = 0
    failed = False
    with tempfile.TemporaryDirectory() as work:
        kernel = build(args.xnu.resolve(), pathlib.Path(work), args.cc)
        for on in ([False, True] if platform.machine() in ("arm64", "aarch64") else [False]):
            kernel.instructions(on)
            random.seed(args.seed)
            for what, (ran, wrong) in (
                    ("Wycheproof's", wycheproof(kernel, args.vectors) if args.vectors else (0, [])),
                    ("random ones against OpenSSL's", against_openssl(kernel, args.random) if args.random else (0, []))):
                if ran:
                    print(f"crypto_vectors: {'instructions' if on else 'portable'}: {ran} {what}, {len(wrong)} wrong")
                for line in wrong[:20]:
                    print(f"  {line}")
                failed |= bool(wrong)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
