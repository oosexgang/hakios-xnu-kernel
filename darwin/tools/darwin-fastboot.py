#!/usr/bin/env python3
"""The iOS system image into the phone's darwin partition from its own bootloader's fastboot, the data part untouched.

usage:
  darwin-fastboot.py sparse IMAGE OUT     an Android sparse image of darwin: IMAGE from its block 0, zeros as FILL, and
                                          everything past it DONT_CARE (writes nothing to the phone)
  darwin-fastboot.py flash  IMAGE         with DARWIN_WRITE=yes: that image, by `fastboot flash darwin`

darwin-write.py does this from Android, with root, and reads it back; this is for a phone whose Android has no root.
The bootloader's fastboot writes the chunks it is given and passes over DONT_CARE ones, so of darwin only the
system part is written: blocks 0 to the image's end, which must be before SYSTEM_END (bsd/dev/board/ufs.c,
UFS_WRITE_FIRST), where the running kernel's part begins -- the data iOS keeps between runs. The partition's size is
the board's storage { } (arch/arm64/boot/dts/BOARD/board.dts; HAKIOS_BOARD, default redwood): the sparse image says
it in its header, and a bootloader refuses one that is larger than the partition it is flashed into.

Sparse format (AOSP libsparse, sparse_format.h): a 28-byte header (0xed26ff3a, 1.0, 28, 12, block size, blocks,
chunks, 0), then chunks of a 12-byte header (type, 0, blocks, bytes with the header): RAW 0xcac1 with the data,
FILL 0xcac2 with 4 bytes, DONT_CARE 0xcac3 with none. Host fastboot splits it to the download size itself.
"""
import os
import re
import struct
import subprocess
import sys

BS = 4096
SYSTEM_END = 2042368            # UFS_WRITE_FIRST of bsd/dev/board/ufs.c: past it, the kernel's part
RAW, FILL, DONT_CARE = 0xcac1, 0xcac2, 0xcac3
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def partition_blocks():
    board = os.environ.get('HAKIOS_BOARD', 'redwood')
    with open(os.path.join(ROOT, 'arch/arm64/boot/dts', board, 'board.dts')) as f:
        text = f.read()
    storage = re.search(r'storage\s*\{(.*?)\};', text, re.S)
    if storage is None:
        raise SystemExit(f'darwin-fastboot: the board {board} says nothing of darwin (storage {{ }}): no write')
    first = int(re.search(r'first-lba\s*=\s*<(\d+)>', storage.group(1)).group(1))
    last = int(re.search(r'last-lba\s*=\s*<(\d+)>', storage.group(1)).group(1))
    write_first = int(re.search(r'write-first\s*=\s*<(\d+)>', storage.group(1)).group(1))
    if write_first != SYSTEM_END:
        raise SystemExit(f'darwin-fastboot: the board says the kernel writes from block {write_first}, this tool knows '
                         f'{SYSTEM_END}: no write')
    return last - first + 1


def sparse(image, out):
    size = os.path.getsize(image)
    if size % BS:
        raise SystemExit(f'darwin-fastboot: {image} is not whole blocks of {BS}')
    blocks, total = size // BS, partition_blocks()
    if blocks > SYSTEM_END:
        raise SystemExit(f'darwin-fastboot: {image} is {blocks} blocks; the system part is {SYSTEM_END}: it would '
                         'reach the data part. No image.')
    chunks = []                 # (type, blocks, payload: offset into the image or None)
    with open(image, 'rb') as f:
        run_kind, run_start, at = None, 0, 0
        while at < blocks:
            block = f.read(BS)
            kind = FILL if block.count(0) == BS else RAW
            if kind != run_kind:
                if run_kind is not None:
                    chunks.append((run_kind, at - run_start, run_start))
                run_kind, run_start = kind, at
            at += 1
        if run_kind is not None:
            chunks.append((run_kind, at - run_start, run_start))
    if total > blocks:
        chunks.append((DONT_CARE, total - blocks, None))
    with open(image, 'rb') as f, open(out, 'wb') as o:
        o.write(struct.pack('<IHHHHIIII', 0xed26ff3a, 1, 0, 28, 12, BS, total, len(chunks), 0))
        for kind, count, start in chunks:
            if kind == RAW:
                o.write(struct.pack('<HHII', RAW, 0, count, 12 + count * BS))
                f.seek(start * BS)
                left = count * BS
                while left:
                    piece = f.read(min(left, 8 << 20))
                    o.write(piece)
                    left -= len(piece)
            elif kind == FILL:
                o.write(struct.pack('<HHIII', FILL, 0, count, 16, 0))
            else:
                o.write(struct.pack('<HHII', DONT_CARE, 0, count, 12))
    raw = sum(c[1] for c in chunks if c[0] == RAW)
    print(f'darwin-fastboot: {out}: darwin of {total} blocks; {blocks} of the image ({raw} written, '
          f'{blocks - raw} zero), {total - blocks} left as they are (the data part from {SYSTEM_END} among them)')


def flash(image):
    if os.environ.get('DARWIN_WRITE') != 'yes':
        raise SystemExit('darwin-fastboot: DARWIN_WRITE=yes is what says to write to the phone')
    product = subprocess.run(['fastboot', 'getvar', 'product'], capture_output=True, text=True).stderr
    board = os.environ.get('HAKIOS_BOARD', 'redwood')
    if f'product: {board}' not in product:
        raise SystemExit(f'darwin-fastboot: the phone in fastboot is not a {board} ({product.strip()}): no write')
    out = image + '.sparse'
    sparse(image, out)
    subprocess.run(['fastboot', 'flash', 'darwin', out], check=True)


def main():
    if len(sys.argv) == 4 and sys.argv[1] == 'sparse':
        sparse(sys.argv[2], sys.argv[3])
    elif len(sys.argv) == 3 and sys.argv[1] == 'flash':
        flash(sys.argv[2])
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
