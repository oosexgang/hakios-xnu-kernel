#!/usr/bin/env bash
# APFS written by the kernel's own code (tests/apfs_rw_test.c) on an empty volume of tools/apfs/mkapfs.py's: every
# scenario a process of its own, and what each leaves on its disk looked over by Apple's fsck_apfs where there is one (on
# a Mac, where it needs no root for a file).
#
#   tests/apfs_rw_test.sh [SCENARIO...]
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$HERE/..
CC=${CC:-cc}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
FSCK=$(command -v fsck_apfs || { [ ! -x /sbin/fsck_apfs ] || echo /sbin/fsck_apfs; })

# (the reader has zlib for compressed files: zlib1g-dev; without it this is left out, as apfs_image_test.sh is)
if ! printf '#include <zlib.h>\n' | "$CC" -E -x c - > /dev/null 2>&1; then
	echo "== (no zlib headers: writing APFS is not checked)"
	exit 0
fi

"$ROOT/tools/kernel-view.sh" "$WORK/view"
read -ra SANITIZE <<< "$("$HERE/sanitizers.sh" "$CC")"
export ASAN_OPTIONS=detect_leaks=0
# (KERNEL: the library's half that the kernel compiles, its memory from kalloc_data())
FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -Wno-sign-compare -O2 -pthread
	-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
	-I"$HERE" -I"$HERE/fakekernel" -I"$WORK/view/bsd/dev" -I"$WORK/view/bsd" -I"$ROOT/bsd/miscfs/apfs")
SOURCES=("$HERE/apfs_rw_test.c" "$HERE/fakevfs/vfs.c")
for name in rw rw_clone rw_xattr rw_vfsops fsw bt w node lib dir compressed container deflate zbitmap; do
	SOURCES+=("$ROOT/bsd/miscfs/apfs/apfs_$name.c")
done
"$CC" "${FLAGS[@]}" "${SANITIZE[@]}" -c "$HERE/fakekernel/fakekernel.c" -o "$WORK/fakekernel.o"
"$CC" -DKERNEL -I"$HERE/fakevfs" "${FLAGS[@]}" "${SANITIZE[@]}" "${SOURCES[@]}" "$WORK/fakekernel.o" -o "$WORK/apfs_rw_test" -lz -lm

mkdir "$WORK/empty"
python3 "$ROOT/tools/apfs/mkapfs.py" -o "$WORK/empty.img" --slack 16384 Data="$WORK/empty" > /dev/null

scenario() {
	local name=$1
	if ! timeout -k 10 120 "$WORK/apfs_rw_test" "$name" "$WORK/empty.img" "$WORK/$name.img" > "$WORK/$name.log" 2>&1; then
		tail -n 20 "$WORK/$name.log"
		echo "FAIL: apfs_rw_test $name"
		return 1
	fi
	tail -n 1 "$WORK/$name.log"
	if [ -n "$FSCK" ] && ! "$FSCK" -n "$WORK/$name.img" > "$WORK/$name.fsck" 2>&1; then
		grep -E "^(error|warning)" "$WORK/$name.fsck" || tail -n 5 "$WORK/$name.fsck"
		echo "FAIL: apfs_rw_test $name: fsck_apfs does not call its volume whole"
		return 1
	fi
	rm -f "$WORK/$name.img"
}

failed=0
pids=()
# (the scenarios named, or all of them: the program lists its own, a word each)
if [ $# -gt 0 ]; then names=("$@"); else read -r -d '' -a names < <("$WORK/apfs_rw_test") || true; fi
for name in ${names[@]+"${names[@]}"}; do
	scenario "$name" &
	pids+=($!)
done
[ ${#pids[@]} -gt 0 ] || { echo "FAIL: apfs_rw_test lists no scenario"; exit 1; }
for pid in "${pids[@]}"; do
	wait "$pid" || failed=1
done
[ -n "$FSCK" ] || echo "== (no fsck_apfs: only read back by the code that wrote it)"
exit $failed
