#!/usr/bin/env python3
"""Files a run handed the bench through /dev/darwin-out (userland/init/to_bench.c), made into files again.

    bench-out.py RAW DIR [--stages [--most MB]]

RAW is what "bench out" fetched: "RWOUT001", then records of "RWF1", the name's length (32 bits), the file's
(64 bits), the name, the bytes. A record cut short at the end (the device was full) is dropped. With --stages only
the shaders' compiled stages (*.stage, *.kernel) of the newest compiler build among them are kept, and older builds' in
DIR go: DIR is then $OBJ/metal-cache-seed, which root26-darwin.sh puts into the next small image. --most MB: no more is
added once DIR holds that much (the small image goes to the phone in a payload of 64 MB with the kernel).
"""
import os
import re
import struct
import sys


STAGES = (".stage", ".kernel")


def main():
    args = sys.argv[1:]
    most = None
    if "--most" in args:
        i = args.index("--most")
        if not args[i + 1:] or not args[i + 1].isdigit():
            sys.exit(__doc__)
        most = int(args[i + 1]) << 20
        del args[i:i + 2]
    stages = "--stages" in args
    args = [a for a in args if not a.startswith("--")]
    if len(args) != 2:
        sys.exit(__doc__)
    raw, out = args
    data = open(raw, "rb").read()
    if data[:8] != b"RWOUT001":
        sys.exit(f"bench-out.py: {raw}: not what /dev/darwin-out holds (magic {data[:8]!r})")
    files, at = {}, 8
    while at + 16 <= len(data) and data[at:at + 4] == b"RWF1":
        nl, size = struct.unpack_from("<IQ", data, at + 4)
        end = at + 16 + nl + size
        if end > len(data):
            print(f"bench-out.py: the last record was cut short ({len(data) - at} of {16 + nl + size} bytes): dropped")
            break
        name = data[at + 16:at + 16 + nl].decode("utf-8", "replace")
        files[os.path.basename(name)] = data[at + 16 + nl:end]
        at = end
    if stages:
        files = {n: b for n, b in files.items() if n.endswith(STAGES)}
        gens = {}
        for n in files:
            m = re.match(r"([0-9a-f]{8})-", n)
            if m:
                gens[m.group(1)] = gens.get(m.group(1), 0) + 1
        if gens:
            gen = max(gens, key=gens.get)
            files = {n: b for n, b in files.items() if n.startswith(gen + "-")}
            os.makedirs(out, exist_ok=True)
            for old in os.listdir(out):
                if old.endswith(STAGES) and not old.startswith(gen + "-"):
                    os.remove(os.path.join(out, old))
    os.makedirs(out, exist_ok=True)
    if most is not None:
        there = {n: os.path.getsize(os.path.join(out, n)) for n in os.listdir(out)}
        total, fits = sum(there.values()), {}
        for n, b in files.items():
            if total - there.get(n, 0) + len(b) <= most:
                total += len(b) - there.get(n, 0)
                fits[n] = b
        if len(fits) < len(files):
            print(f"bench-out.py: {len(files) - len(fits)} files left out: {out} is to hold {most >> 20} MB at most")
        files = fits
    for n, b in files.items():
        tmp = os.path.join(out, n + ".tmp")
        with open(tmp, "wb") as f:
            f.write(b)
        os.replace(tmp, os.path.join(out, n))
    print(f"bench-out.py: {len(files)} files, {sum(map(len, files.values()))} bytes, into {out}"
          f" ({len(os.listdir(out))} there now)")


if __name__ == "__main__":
    main()
