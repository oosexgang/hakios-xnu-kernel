#!/usr/bin/env bash
# APFS mounted to be read only by the kernel's own code (tests/apfs_ro_test.c), on a volume of tools/apfs/mkapfs.py's
# with compressed files in it: every scenario a process of its own.
#
#   tests/apfs_ro_test.sh [SCENARIO...]
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$HERE/..
CC=${CC:-cc}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# (the reader has zlib for compressed files: zlib1g-dev; without it this is left out, as apfs_image_test.sh is)
if ! printf '#include <zlib.h>\n' | "$CC" -E -x c - > /dev/null 2>&1; then
	echo "== (no zlib headers: APFS mounted read only is not checked)"
	exit 0
fi

"$ROOT/tools/kernel-view.sh" "$WORK/view"
read -ra SANITIZE <<< "$("$HERE/sanitizers.sh" "$CC")"
export ASAN_OPTIONS=detect_leaks=0
# (KERNEL: the library's half that the kernel compiles, its memory from kalloc_data())
FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -Wno-sign-compare -O2 -pthread
	-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
	-I"$HERE" -I"$HERE/fakekernel" -I"$WORK/view/bsd/dev" -I"$WORK/view/bsd" -I"$ROOT/bsd/miscfs/apfs")
SOURCES=("$HERE/apfs_ro_test.c" "$HERE/fakevfs/vfs.c")
for name in vfsops vnops rw rw_clone rw_xattr rw_vfsops fsw bt w node lib dir compressed container deflate zbitmap; do
	SOURCES+=("$ROOT/bsd/miscfs/apfs/apfs_$name.c")
done
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" -c "$HERE/fakekernel/fakekernel.c" -o "$WORK/fakekernel.o"
"$CC" -DKERNEL -I"$HERE/fakevfs" "${FLAGS[@]}" "${SANITIZE[@]}" "${SOURCES[@]}" "$WORK/fakekernel.o" -o "$WORK/apfs_ro_test" -lz -lm

# text that compresses, a file whole in its attribute, an empty one, bytes that do not compress (one file of whole pages),
# a symbolic link
mkdir -p "$WORK/tree/etc/deep/er" "$WORK/tree/fw"
python3 - "$WORK/tree" <<'PY'
import random, sys
root = sys.argv[1]
r = random.Random(12377)
open(f'{root}/etc/big.txt', 'w').write('a line of text that compresses well\n' * 25000)
open(f'{root}/etc/small', 'w').write('small\n')
open(f'{root}/etc/empty', 'w').close()
open(f'{root}/etc/deep/er/random.bin', 'wb').write(r.randbytes(70001))
open(f'{root}/etc/deep/er/exact.bin', 'wb').write(r.randbytes(65536))
PY
ln -s ../etc/small "$WORK/tree/fw/link"
python3 "$ROOT/tools/apfs/mkapfs.py" -o "$WORK/system.img" -z --slack 4096 System="$WORK/tree" > /dev/null

scenario() {
	local name=$1
	if ! timeout -k 10 120 "$WORK/apfs_ro_test" "$name" "$WORK/system.img" "$WORK/tree" > "$WORK/$name.log" 2>&1; then
		tail -n 20 "$WORK/$name.log"
		echo "FAIL: apfs_ro_test $name"
		return 1
	fi
	tail -n 1 "$WORK/$name.log"
}

failed=0
pids=()
# (the scenarios named, or all of them: the program lists its own, a word each)
if [ $# -gt 0 ]; then names=("$@"); else read -r -d '' -a names < <("$WORK/apfs_ro_test") || true; fi
for name in ${names[@]+"${names[@]}"}; do
	scenario "$name" &
	pids+=($!)
done
[ ${#pids[@]} -gt 0 ] || { echo "FAIL: apfs_ro_test lists no scenario"; exit 1; }
for pid in "${pids[@]}"; do
	wait "$pid" || failed=1
done
exit $failed
