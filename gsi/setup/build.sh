#!/usr/bin/env bash
# darwin-setup, the program that puts iOS on the phone from Apple's own IPSW (doc/gsi/setup.md): Rust's standard library, the
# kernel's decompressors and pacstrip, nothing else.
#
# usage: gsi/setup/build.sh host OUT      for this machine (an arm64 one), and its tests as OUT.tests
#        gsi/setup/build.sh phone OUT     for Android (the NDK as gsi/sdk.sh finds it), RUSTC=FILE
set -eu
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
RUSTC=${RUSTC:-rustc}
[ $# = 2 ] || { sed -n '5,6p' "${BASH_SOURCE[0]}" >&2; exit 1; }
OUT=$2
OBJ=$(mktemp -d)
trap 'rm -rf "$OBJ"' EXIT
case $1 in
host)
	CC=${CC:-cc} AR=${AR:-ar}
	args=()
	;;
phone)
	# shellcheck source=../sdk.sh
	source "$HERE/../sdk.sh"
	gsi_ndk
	CC=$NDK_BIN/aarch64-linux-android34-clang AR=$NDK_BIN/llvm-ar
	args=(--target aarch64-linux-android -C linker="$CC" -C strip=symbols)
	;;
*) exit 1 ;;
esac
for f in "$HERE/src/unpack.c" "$ROOT/tools/arm64/pacstrip.c"; do
	"$CC" -std=gnu11 -O2 -Wall -Wno-sign-compare -DPACSTRIP_SHA -I"$ROOT/tools/apfs/lib" -c -o "$OBJ/$(basename "$f" .c).o" "$f"
done
"$AR" rcs "$OBJ/libsetup.a" "$OBJ"/*.o
build() {
	"$RUSTC" --edition 2024 -O -D warnings --remap-path-prefix "$ROOT/=" --remap-path-prefix "$("$RUSTC" --print sysroot)/=rust/" "${args[@]+"${args[@]}"}" -L "$OBJ" -l static=setup "$@" "$HERE/src/main.rs"
}
build --crate-name darwin_setup -o "$OUT"
[ "$1" != host ] || build --test -o "$OUT.tests"
