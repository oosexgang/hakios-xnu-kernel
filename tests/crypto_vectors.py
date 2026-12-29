#!/usr/bin/env python3
"""The kernel's ciphers (osfmk/minicrypto/) against Wycheproof's test vectors and against OpenSSL.

    tests/crypto_vectors.py --xnu TREE [--vectors DIR] [--random N] [--seed N]

TREE is an assembled kernel tree (makedefs/assemble.sh): corecrypto's headers and the few files of it the kernel has in
source come from there. DIR has Wycheproof's JSON files (github.com/C2SP/wycheproof, testvectors_v1), which are not kept
here: aes_gcm, chacha20_poly1305, aes_xts, aes_cbc_pkcs5, hmac_sha* and rsa_signature_*_sha*, each with _test.json at its end; what is missing
is said and skipped. The random cases need Python's `cryptography' package, and are skipped without it.

Every case runs through the portable code and, on arm64, through the processor's instructions, and cut in two at a random
place. Exit status 1 when anything differs.
"""
import argparse
import ctypes
import hashlib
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
    """osfmk/minicrypto/ as a library for this machine."""
    headers = work / "include"
    headers.mkdir()
    # (corecrypto's alone: beside them lie the kernel's own stdint.h and Availability.h)
    (headers / "corecrypto").symlink_to(xnu / "EXTERNAL_HEADERS/corecrypto")
    sources = [p for p in sorted((TOP / "osfmk/minicrypto").glob("*.c")) if p.name not in KERNEL_SIDE]
    sources += [xnu / "osfmk/corecrypto" / f"{name}.c" for name in CORECRYPTO]
    library = work / "crypto_vectors.so"
    subprocess.run([cc, "-std=gnu11", "-O2", "-Wall", "-Wno-parentheses", "-fPIC", "-shared", "-DCC_DIT_MAYBE_SUPPORTED=0",
                    "-D__unused=__attribute__((unused))", f"-I{TOP / 'osfmk/minicrypto'}", f"-I{headers}",
                    f"-I{xnu / 'osfmk/corecrypto'}", TOP / "tests/crypto_vectors.c", *sources, "-o", library], check=True)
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

    def aes_cts(self, decrypt, key, iv, data):
        out = ctypes.create_string_buffer(len(data) + 1)
        return None if self.lib.cv_aes_cts(int(decrypt), *self._s(key), iv, *self._s(data), out) else out.raw[:len(data)]

    def rsa(self, digest, data, modulus, exponent, signature):
        """0 for a right signature, 1 for a wrong one, 2 for a key that was refused"""
        return self.lib.cv_rsa(digest.encode(), *self._s(hashlib.new(digest, data).digest()), *self._s(modulus),
                               *self._s(exponent), *self._s(signature))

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
                          if k in ("key", "iv", "aad", "msg", "ct", "tag", "sig")}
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

    for name in sorted(p.name[:-len("_test.json")] for p in directory.glob("rsa_signature_*_sha*_test.json")):
        digest = name.rsplit("_", 1)[1]
        if digest not in ("sha1", "sha256", "sha384", "sha512") or int(name.split("_")[2]) > 4096:
            continue            # the kernel has no other digest, and no room for longer keys
        for group, case, valid, f in cases(name):
            key = group["publicKey"]
            got = kernel.rsa(digest, f["msg"], bytes.fromhex(key["modulus"]), bytes.fromhex(key["publicExponent"]), f["sig"])
            # (its "acceptable" ones leave out the NULL after the digest's name: no signature today is made so)
            check(name, case, (got == 0) == valid, "accepted" if got == 0 else "refused")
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
        text = data(random.randrange(17, 300))
        theirs = stealing(Cipher(algorithms.AES(key), modes.CBC(iv)).encryptor(), text)
        check("aes_cts", kernel.aes_cts(False, key, iv, text) == theirs, len(key), len(text))
        check("aes_cts", kernel.aes_cts(True, key, iv, theirs) == text, "decrypt", len(key), len(text))
    return ran, wrong


def stealing(cbc, text):
    """CS3 by its definition (SP 800-38A's addendum): zeros after the text, CBC, the last two blocks the other way round."""
    last = (len(text) - 1) % 16 + 1
    out = cbc.update(text + bytes(16 - last))
    return out[:-32] + out[-16:] + out[-32:-16][:last]


def signatures(kernel, count):
    """Keys of every length OpenSSL makes, signatures of random texts, and each wrong in every way a stranger can try."""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding, rsa
    digests = {"sha1": hashes.SHA1(), "sha256": hashes.SHA256(), "sha384": hashes.SHA384(), "sha512": hashes.SHA512()}
    ran, wrong = 0, []
    # (a length that is no whole number of bytes or words too, and the exponent 3, where a forged padding has worked before)
    for bits, exponent in ((1024, 65537), (1024, 3), (1031, 65537), (1536, 65537), (2048, 65537), (2048, 3), (2049, 65537),
                           (3072, 65537), (4096, 65537)):
        key = rsa.generate_private_key(public_exponent=exponent, key_size=bits)
        numbers = key.public_key().public_numbers()
        bits = numbers.n.bit_length()       # (OpenSSL may make it a few shorter than it was asked for)
        size = (bits + 7) // 8
        modulus, e = numbers.n.to_bytes(size, "big"), numbers.e.to_bytes(3, "big")

        def private(number):        # any number raised to the private exponent, for paddings OpenSSL would not write
            return pow(number, key.private_numbers().d, numbers.n).to_bytes(size, "big")

        for _ in range(count):
            digest, text = random.choice(list(digests)), random.randbytes(random.randrange(0, 200))
            good = key.sign(text, padding.PKCS1v15(), digests[digest])
            block = pow(int.from_bytes(good, "big"), numbers.e, numbers.n).to_bytes(size, "big")
            flipped = bytearray(good)
            flipped[random.randrange(size)] ^= 1 << random.randrange(8)
            padded = bytearray(block)
            padded[random.randrange(size)] ^= 1 << random.randrange(8)
            start = block.index(0, 2) + 1
            info = block[start:]
            shifted = (b"\0\1" + b"\xff" * 8 + b"\0" + info).ljust(size, b"\0")      # the 2006 forgery's block
            no_null = info.replace(b"\5\0\4", b"\4", 1)
            no_null = no_null[:1] + bytes([no_null[1] - 2]) + no_null[2:3] + bytes([no_null[3] - 2]) + no_null[4:]
            no_null = (b"\0\1" + b"\xff" * (size - 3 - len(no_null)) + b"\0" + no_null)
            for what, want, signature in (
                    ("right", 0, good), ("a bit changed", 1, bytes(flipped)), ("a zero before it", 1, b"\0" + good),
                    ("a byte short", 1, good[1:]), ("the modulus added", 1, (int.from_bytes(good, "big") + numbers.n)
                                                    .to_bytes(size + 1, "big")[-size:]),
                    ("a bit of the padding", 1, private(int.from_bytes(padded, "big") % numbers.n)),
                    ("the digest not at the end", 1, private(int.from_bytes(shifted, "big"))),
                    ("no NULL", 1, private(int.from_bytes(no_null, "big")))):
                ran += 1
                got = kernel.rsa(digest, text, modulus, e, signature)
                if got != want:
                    wrong.append(f"rsa {bits} bits, e {exponent}, {digest}: {what}: {got}, wanted {want}")
            ran += 1
            if kernel.rsa(digest, text + b"x", modulus, e, good) != 1:
                wrong.append(f"rsa {bits} bits, e {exponent}, {digest}: another text's signature passed")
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
                    ("random ones against OpenSSL's", against_openssl(kernel, args.random) if args.random else (0, [])),
                    # (plain C both times: once is enough)
                    ("signatures of OpenSSL's keys", signatures(kernel, max(1, args.random // 50))
                     if args.random and not on else (0, []))):
                if ran:
                    print(f"crypto_vectors: {'instructions' if on else 'portable'}: {ran} {what}, {len(wrong)} wrong")
                for line in wrong[:20]:
                    print(f"  {line}")
                failed |= bool(wrong)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
