#!/usr/bin/env python3
"""Files a run handed the bench through /dev/hakios-out (init/to_bench.c), made into files again.

    bench-out.py RAW DIR [--stages]

RAW is what "bench out" fetched: "RWOUT001", then records of "RWF1", the name's length (32 bits), the file's
(64 bits), the name, the bytes. A record cut short at the end (the device was full) is dropped. With --stages only
the shader stages (*.stage) of the newest compiler build among them are kept, and older builds' stages in DIR go:
DIR is then $OBJ/metal-cache-seed, which root26-darwin.sh puts into the next small image.
"""
import os
import re
import struct
import sys


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    stages = "--stages" in sys.argv
    if len(args) != 2:
        sys.exit(__doc__)
    raw, out = args
    data = open(raw, "rb").read()
    if data[:8] != b"RWOUT001":
        sys.exit(f"bench-out.py: {raw}: not what /dev/hakios-out holds (magic {data[:8]!r})")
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
        files = {n: b for n, b in files.items() if n.endswith(".stage")}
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
                if old.endswith(".stage") and not old.startswith(gen + "-"):
                    os.remove(os.path.join(out, old))
    os.makedirs(out, exist_ok=True)
    for n, b in files.items():
        tmp = os.path.join(out, n + ".tmp")
        with open(tmp, "wb") as f:
            f.write(b)
        os.replace(tmp, os.path.join(out, n))
    print(f"bench-out.py: {len(files)} files, {sum(map(len, files.values()))} bytes, into {out}"
          f" ({len(os.listdir(out))} there now)")


if __name__ == "__main__":
    main()
