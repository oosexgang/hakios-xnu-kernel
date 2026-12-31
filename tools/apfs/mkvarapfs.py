#!/usr/bin/env python3
"""mkvarapfs.py OUT [BLOCKS] [MKAPFS]: the empty data volume of iOS, as the blocks init writes the first time.

An APFS container of BLOCKS blocks of 4096 (default 2097147: darwin from block 3145728 to its end, what the kernel gives
out as /dev/rufs_darwin_var -- bsd/dev/board/storage/ufs.c, UFS_VAR_FIRST) with one volume, "Data", case-sensitive as iOS's
are, made by apfsprogs' mkapfs in a sparse file; what mkapfs wrote of it (the file's data, not its holes: 79 blocks for
8 GiB) goes into OUT:

    "HKVAPFS1"  u32 version 1, u32 block size, u64 container blocks, u32 runs, u32 0, u64 FNV-1a of what follows
    runs:       u64 first block, u64 blocks; then every run's bytes, in order

userland/init/init.c (var_apfs=1) writes them into /dev/rufs_darwin_var when its block 0 is no container yet.
"""
import os
import struct
import subprocess
import sys
import tempfile
import uuid

BS = 4096
FILL = b'\xa5' * BS


def fnv(data, h=0xcbf29ce484222325):
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h


def data_of(fd, blocks):
    """the file's data as (first block, blocks), its holes left out"""
    at, size = 0, blocks * BS
    while at < size:
        try:
            start = os.lseek(fd, at, os.SEEK_DATA)
        except OSError:     # (none from here on)
            return
        end = (os.lseek(fd, start, os.SEEK_HOLE) + BS - 1) // BS * BS
        start = start // BS * BS
        yield start // BS, (end - start) // BS
        at = end


def main():
    out = sys.argv[1]
    blocks = int(sys.argv[2]) if len(sys.argv) > 2 else 2097147
    mkapfs = sys.argv[3] if len(sys.argv) > 3 else os.path.expanduser('~/darwin/apfsprogs/mkapfs/mkapfs')
    with tempfile.TemporaryDirectory() as tmp:
        img = os.path.join(tmp, 'data.img')
        with open(img, 'wb') as f:
            f.truncate(blocks * BS)
        # (the UUIDs given: mkapfs would ask Linux's /proc for them, which a Mac has not)
        command = [mkapfs, '-U', str(uuid.uuid4()), '-u', str(uuid.uuid4()), '-s', '-L', 'Data', img]
        subprocess.run(command, check=True, stdout=subprocess.DEVNULL)
        fd = os.open(img, os.O_RDWR)
        os.fsync(fd)        # (what is not on the disk yet may still count as a hole)
        # Where the file has data, by the file system's own measure, which may be coarse: a Mac's calls 3260 blocks of 3 GiB data
        # where mkapfs wrote 61. So those are filled and mkapfs is run again: a block still as filled is one it leaves
        # alone, and one of zeroes it wrote is kept (init's partition may hold anything there).
        filled = []
        for first, count in data_of(fd, blocks):
            os.pwrite(fd, FILL * count, first * BS)
            filled += range(first, first + count)
        subprocess.run(command, check=True, stdout=subprocess.DEVNULL)
        runs = []
        for block in filled:
            if os.pread(fd, BS, block * BS) == FILL:
                continue
            if runs and sum(runs[-1]) == block:
                runs[-1][1] += 1
            else:
                runs.append([block, 1])
        body = b''.join(struct.pack('<QQ', s, n) for s, n in runs)
        for s, n in runs:
            body += os.pread(fd, n * BS, s * BS)
        os.close(fd)
    if not runs or runs[0][0] != 0:
        sys.exit('mkvarapfs: mkapfs wrote no superblock at block 0')
    head = b'HKVAPFS1' + struct.pack('<IIQIIQ', 1, BS, blocks, len(runs), 0, fnv(body))
    with open(out, 'wb') as f:
        f.write(head + body)
    print('mkvarapfs: %s: %d blocks, %d runs, %d blocks written (%d bytes)' % (out, blocks, len(runs),
          sum(n for _, n in runs), len(head) + len(body)))


main()
