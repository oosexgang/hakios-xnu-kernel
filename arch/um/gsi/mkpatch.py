#!/usr/bin/env python3
"""Darwin arch/um/gsi: an installed GSI made the next one without sending it whole (dsuput -p PATCH).

  mkpatch.py list IMAGE > LIST           the SHA-256 of each of IMAGE's 4 MiB pieces, one "INDEX DIGEST" a line: what
                                         is kept of an image sent out, to make a patch from it later
  mkpatch.py make OLD NEW PATCH          the pieces in which NEW differs from OLD (an image, or its LIST): their new
                                         bytes, with the SHA-256 of each as it is in OLD and in NEW
  mkpatch.py apply IMAGE PATCH           IMAGE, a file OLD was, made NEW in place, as dsuput -p makes the phone's (PATCH
                                         may be xz-compressed): nothing is written unless every piece is OLD's or NEW's

The patch: "HKPATCH1", NEW's size (8 bytes), the number of pieces and their size (4 each), NEW's SHA-256; then, for each
piece, its index and length (4 each), its SHA-256 in OLD and in NEW; then the pieces' bytes, in that order. Numbers
little-endian. dsuput (dsuput.c, -p) writes nothing unless every piece, where the phone has the image, is OLD's (or
NEW's already).
"""
import hashlib
import lzma
import os
import struct
import sys

CHUNK = 4 << 20
HEAD = struct.Struct("<8sQII32s")
ENTRY = struct.Struct("<II32s32s")


def digests(path):
    """INDEX -> SHA-256 of an image's pieces, from the image or from its list"""
    with open(path, "rb") as f:
        start = f.read(64)
    try:
        text = start.decode("ascii")
        listed = text[:1].isdigit() and " " in text
    except UnicodeDecodeError:
        listed = False
    out = {}
    if listed:
        with open(path) as f:
            for line in f:
                i, d = line.split()
                out[int(i)] = bytes.fromhex(d)
        return out
    with open(path, "rb") as f:
        i = 0
        while True:
            b = f.read(CHUNK)
            if not b:
                break
            out[i] = hashlib.sha256(b).digest()
            i += 1
    return out


def write_patch(path, size, image_digest, pieces):
    """pieces: (index, old digest, new bytes), in the order they go"""
    pieces = list(pieces)
    with open(path + ".part", "wb") as f:
        f.write(HEAD.pack(b"HKPATCH1", size, len(pieces), CHUNK, image_digest))
        for i, old, data in pieces:
            f.write(ENTRY.pack(i, len(data), old, hashlib.sha256(data).digest()))
        for _, _, data in pieces:
            f.write(data)
    os.replace(path + ".part", path)


def make(old, new, patch):
    before = digests(old)
    size = os.path.getsize(new)
    if size % 4096:
        sys.exit("mkpatch.py: %s: not of whole 4 KiB blocks" % new)
    if max(before) + 1 != (size + CHUNK - 1) // CHUNK:
        sys.exit("mkpatch.py: %s has %d pieces, %s %d: images of one size only (mkgsi.sh grows them in 512 MB steps)"
                 % (old, max(before) + 1, new, (size + CHUNK - 1) // CHUNK))
    whole = hashlib.sha256()
    pieces = []
    with open(new, "rb") as f:
        i = 0
        while True:
            b = f.read(CHUNK)
            if not b:
                break
            whole.update(b)
            if hashlib.sha256(b).digest() != before[i]:
                pieces.append((i, before[i], b))
            i += 1
    if not pieces:
        sys.exit("mkpatch.py: %s and %s are the same" % (old, new))
    write_patch(patch, size, whole.digest(), pieces)
    print("mkpatch.py: %s: %d pieces of %d, %d MB; the image's sha256 %s"
          % (patch, len(pieces), i, os.path.getsize(patch) >> 20, whole.hexdigest()), file=sys.stderr)


def opened(patch):
    """the patch, read as it is or through xz"""
    with open(patch, "rb") as f:
        xz = f.read(6) == b"\xfd7zXZ\x00"
    return lzma.open(patch, "rb") if xz else open(patch, "rb")


def pieces_of(patch, size):
    """the patch's entries and its new image's SHA-256, each piece's place checked against an image of SIZE bytes"""
    with opened(patch) as p:
        head = p.read(HEAD.size)
        if len(head) != HEAD.size:
            sys.exit("mkpatch.py: %s: not a patch of mkpatch.py's" % patch)
        magic, new_size, count, chunk, digest = HEAD.unpack(head)
        if magic != b"HKPATCH1" or chunk != CHUNK or not 0 < count <= 1 << 20:
            sys.exit("mkpatch.py: %s: not a patch of mkpatch.py's" % patch)
        if new_size != size:
            sys.exit("mkpatch.py: %s: for an image of %d bytes; this one has %d" % (patch, new_size, size))
        entries = [ENTRY.unpack(p.read(ENTRY.size)) for _ in range(count)]
    for i, length, _, _ in entries:
        at = i * CHUNK
        if not 0 < length <= CHUNK or length % 4096 or at + length > size or (length < CHUNK and at + length != size):
            sys.exit("mkpatch.py: %s: its piece %d does not fit the image" % (patch, i))
    return entries, digest


def each_piece(patch, entries):
    """(entry, its new bytes), in the patch's order: the bytes checked against their SHA-256"""
    with opened(patch) as p:
        p.read(HEAD.size + len(entries) * ENTRY.size)
        for e in entries:
            data = p.read(e[1])
            if len(data) != e[1] or hashlib.sha256(data).digest() != e[3]:
                sys.exit("mkpatch.py: %s: its piece %d is not what it says it is: a damaged download" % (patch, e[0]))
            yield e, data


def apply(image, patch):
    size = os.path.getsize(image)
    entries, digest = pieces_of(patch, size)
    # every piece checked before any is written: the patch's bytes, and what the image holds there
    old = []
    with open(image, "rb") as f:
        for (i, length, before, after), _ in each_piece(patch, entries):
            f.seek(i * CHUNK)
            have = hashlib.sha256(f.read(length)).digest()
            if have not in (before, after):
                sys.exit("mkpatch.py: %s is not the image this patch is for: its piece %d is neither the old one nor the new"
                         % (image, i))
            if have == before:
                old.append(i)
    if old:
        with open(image, "r+b") as f:
            for (i, _, _, _), data in each_piece(patch, entries):
                if i in old:
                    f.seek(i * CHUNK)
                    f.write(data)
            f.flush()
            os.fsync(f.fileno())
    whole = hashlib.sha256()
    with open(image, "rb") as f:
        while b := f.read(CHUNK):
            whole.update(b)
    if whole.digest() != digest:
        sys.exit("mkpatch.py: %s: the patch is in it, and yet its sha256 is %s, not %s"
                 % (image, whole.hexdigest(), digest.hex()))
    print("mkpatch.py: %s: %s; the image's sha256 %s"
          % (image, "%d pieces written" % len(old) if old else "the patch is in it already", digest.hex()), file=sys.stderr)


def main(argv):
    if len(argv) == 3 and argv[1] == "list":
        for i, d in sorted(digests(argv[2]).items()):
            print(i, d.hex())
    elif len(argv) == 5 and argv[1] == "make":
        make(argv[2], argv[3], argv[4])
    elif len(argv) == 4 and argv[1] == "apply":
        apply(argv[2], argv[3])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main(sys.argv)
