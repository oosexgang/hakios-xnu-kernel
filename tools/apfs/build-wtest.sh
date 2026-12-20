#!/usr/bin/env bash
# Build apfs-wtest (tests of the APFS write path) from the kernel's own files: tools/apfs/build-wtest.sh [OUT]
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT=${1:-$ROOT/apfs-work/apfs-wtest}
SRC=""
for d in ${APFS_SRC:-} "$ROOT/../kernel/overlay/bsd/miscfs/apfs"; do
	[ -f "$d/apfs_node.c" ] && { SRC=$d; break; }
done
[ -n "$SRC" ] || { echo "build-wtest.sh: no apfs_node.c (APFS_SRC=the kernel's bsd/miscfs/apfs)" >&2; exit 1; }
mkdir -p "$(dirname "$OUT")"
OBJ=$(mktemp -d)
trap 'rm -rf "$OBJ"' EXIT
cc -std=c11 -O2 -w -I"$HERE/host-shim" -c -o "$OBJ/apfs_deflate.o" "$SRC/apfs_deflate.c"
cc -std=c11 -D_DEFAULT_SOURCE -O2 -g -Wall -Wextra -Wno-unused-parameter -I"$SRC" -I"$HERE" ${TOOL_CFLAGS:-} -o "$OUT" \
	"$HERE/apfs-wtest.c" "$SRC/apfs_node.c" "$SRC/apfs_w.c" "$SRC/apfs_bt.c" "$SRC/apfs_fsw.c" "$SRC/apfs_lib.c" "$SRC/apfs_compressed.c" "$SRC/apfs_container.c" "$SRC/apfs_dir.c" "$SRC/apfs_zbitmap.c" "$OBJ/apfs_deflate.o" -lz -lcrypto -pthread
echo "build-wtest.sh: $OUT (from $SRC)"
