#!/bin/bash
# Darwin gsi/image: Arcturus Engine's compiled stages out of the GSI's /private/var, for the next small image: no boot
# compiles them again (mkroot.sh's ARCTURUS_SEED bakes them into share/arcturus-engine-cache).
#
#   gsi/image/cache-pull.sh [VAR_FILE]   in the GSI, after it has drawn what the next boots should not wait for, with
#                                          darwin-launcher stopped (adb shell stop darwin, and start darwin after: the
#                                          file is the kernel's while it runs); or in Android, of a machine tried there
#
# The window server keeps each stage it compiles in /private/var/db/arcturus-engine-cache/UID (or the other places
# graphics/arcturus/runtime/ArcturusEngineCA.m falls back to), in the data volume: a file of the GSI's /data (start.sh's
# VAR_FILE, /data/darwin/var.apfs by default) -- DSU's userdata, which Android's own /data does not show, and which a
# boot of another image's plug-in would take the stages out of (its window server keeps its own compiler's only).
# adb as root: the GSI's is (ro.secure=0); in Android, through su. tools/apfs/apfs.py reads the stages out of it where it lies, through adb
# (dd of the blocks it wants, a quarter of a megabyte at a time: the file is gigabytes, the stages a few of them), into
# OUT (default: \$XNUDEPS/build/arcturus-gsi/cache-seed, else ./arcturus-cache-seed), adding to what is there but keeping
# one compiler's stages: a stage's name starts with its compiler's generation, and the newest pulled is kept.
# ADB= another adb (ADB="adb -s SERIAL"). ENGINE= the plug-in the phone ran (default: \$XNUDEPS/build/arcturus-gsi/ArcturusEngine):
# its compiler's key, which mkroot.sh checks the stages against, goes into OUT/BUILD.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
VAR=${1:-/data/darwin/var.apfs}
ADB=${ADB:-adb}
OUT=${OUT:-${XNUDEPS:+$XNUDEPS/build/arcturus-gsi/cache-seed}}
OUT=${OUT:-$PWD/arcturus-cache-seed}
die() { echo "cache-pull.sh: $*" >&2; exit 1; }
[ "$($ADB shell getprop init.svc.darwin | tr -d '\r')" != running ] ||
	die "darwin-launcher runs, and the file is its kernel's: adb shell stop darwin first (and start darwin after)"
SU=su
[ "$($ADB shell id -u | tr -d '\r')" != 0 ] || SU=
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$OUT" "$work/new"
python3 -I - "$HERE/../../tools/apfs" "$VAR" "$work/new" "$ADB" "$SU" <<'PY'
import collections, os, shlex, subprocess, sys
sys.path.insert(0, sys.argv[1])
import apfs
var, out, adb, su = sys.argv[2], sys.argv[3], shlex.split(sys.argv[4]), sys.argv[5]
CHUNK = 1 << 18

def phone(cmd):
    r = subprocess.run(adb + ["exec-out", "su -c '%s'" % cmd if su else cmd], stdout=subprocess.PIPE, check=True)
    return r.stdout

class AdbImage:
    """The file on the phone, read through adb a chunk at a time, the last 1024 chunks kept."""
    def __init__(self):
        self.path = var
        self.size = int(phone("stat -c %%s %s" % var).strip() or 0)
        if self.size == 0:
            raise apfs.ApfsError("%s: not on the phone, or empty" % var)
        self.chunks = collections.OrderedDict()
        self.fetched = 0

    def chunk(self, n):
        if n in self.chunks:
            self.chunks.move_to_end(n)
            return self.chunks[n]
        data = phone("dd if=%s bs=%d skip=%d count=1 2>/dev/null" % (var, CHUNK, n))
        self.fetched += 1
        self.chunks[n] = data
        if len(self.chunks) > 1024:
            self.chunks.popitem(last=False)
        return data

    def read(self, off, length):
        got = bytearray()
        while length > 0:
            n, at = divmod(off, CHUNK)
            piece = self.chunk(n)[at:at + length]
            if not piece:
                break
            got += piece
            off += len(piece)
            length -= len(piece)
        return bytes(got)

    def close(self):
        pass

image = AdbImage()
apfs.open_image = lambda path: image
c = apfs.Container(var)
v = apfs.pick_volume(c, None)
got = 0
# (the volume is /private/var: the window server's -- mobile's -- directory, then the shared one and the fallback)
for d in ("db/arcturus-engine-cache/501", "db/arcturus-engine-cache/0", "db/arcturus-engine-cache",
          "tmp/arcturus-engine-cache"):
    hit = v.lookup(d)
    if hit is None or hit[1] != 4:
        continue
    for name, fid, t in v.dir_entries(hit[0]):
        if t != 8 or not (name.endswith(".stage") or name.endswith(".kernel")):
            continue
        ino = v.inode(fid)
        if ino is None:
            continue
        with open(os.path.join(out, name), "wb") as f:
            f.write(ino.contents())
        got += 1
    if got:
        print("cache-pull.sh: %d from /private/var/%s (%d reads of the phone)" % (got, d, image.fetched))
        break
c.close()
PY
stages=("$work/new"/*.stage)
n=0
[ -e "${stages[0]}" ] && n=${#stages[@]}
if [ "$n" -gt 0 ]; then
	gen=$(basename "${stages[0]}" | grep -o '^[0-9a-f]\{8\}-' || true)
	[ -n "$gen" ] && find "${OUT:?}" -maxdepth 1 \( -name '*.stage' -o -name '*.kernel' \) ! -name "$gen*" -delete
	find "$work/new" -maxdepth 1 -type f -exec cp -t "$OUT/" {} +
	ENGINE=${ENGINE:-${XNUDEPS:+$XNUDEPS/build/arcturus-gsi/ArcturusEngine}}
	key=
	[ -n "$ENGINE" ] && [ -f "$ENGINE" ] && key=$(strings -n 24 "$ENGINE" | grep -x -E '[0-9a-f]{24}' || true)
	if [ -n "$key" ] && [ "$(printf '%s\n' "$key" | wc -l)" = 1 ]; then
		echo "$key" > "$OUT/BUILD"
	else
		rm -f "$OUT/BUILD"
	fi
fi
echo "cache-pull.sh: $n stages from the GSI's /private/var; $(find "$OUT" -maxdepth 1 -type f | wc -l) in $OUT" \
	"($(du -sh "$OUT" | cut -f1)); mkroot.sh carries them with ARCTURUS_SEED=$OUT"
