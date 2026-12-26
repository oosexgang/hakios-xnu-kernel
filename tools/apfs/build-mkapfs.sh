#!/usr/bin/env bash
# apfsprogs' mkapfs, which makes the empty data volume (mkvarapfs.py), built on Linux or a Mac.
#
#   tools/apfs/build-mkapfs.sh APFSPROGS OUT
#
# APFSPROGS: a checkout of github.com/linux-apfs/apfsprogs (GPL-2.0; nothing of it is in this repository, and nothing is
# fetched here; it is not written to). OUT: the program. mkapfs takes two headers of Linux's: the names of the integers, and
# the ioctl that says how big a block device is. A Mac gets them here -- the ioctl as one that fails, as mkvarapfs.py gives
# mkapfs a file, whose size it asks fstat().
set -euo pipefail
die() { echo "build-mkapfs.sh: $*" >&2; exit 1; }
[ $# -eq 2 ] || die "usage: build-mkapfs.sh APFSPROGS OUT"
SRC=$1 OUT=$2
[ -f "$SRC/mkapfs/mkapfs.c" ] || die "$SRC is not a checkout of apfsprogs"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
printf '#define GIT_COMMIT\t"%s"\n' "$(git -C "$SRC" describe --always 2> /dev/null | tail -c 9 || true)" > "$work/version.h"
if [ "$(uname -s)" = Darwin ]; then
	mkdir "$work/linux"
	cat > "$work/linux/types.h" <<-'EOF'
		#pragma once
		#include <stdint.h>
		#include <sys/types.h>
		typedef uint8_t __u8;
		typedef int8_t __s8;
		typedef uint16_t __u16, __le16, __be16;
		typedef int16_t __s16;
		typedef uint32_t __u32, __le32, __be32;
		typedef int32_t __s32;
		typedef uint64_t __u64, __le64, __be64;
		typedef int64_t __s64;
	EOF
	printf '#pragma once\n#define BLKGETSIZE64 0\n' > "$work/linux/fs.h"
fi
${CC:-cc} -O2 -w -fno-strict-aliasing -I"$work" -I"$SRC/include" -o "$OUT" "$SRC"/mkapfs/*.c "$SRC"/lib/*.c
echo "build-mkapfs.sh: $OUT"
