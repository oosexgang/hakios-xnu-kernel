#!/bin/bash
# Build the arch/um spike for a phone (and for the QEMU test): um-host, stub, guest.bin, init.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
# shellcheck source=../sdk.sh
source ../sdk.sh
um_ndk
BIN=$NDK_BIN CC=$NDK_BIN/clang
OUT=${OUT:-build}
mkdir -p "$OUT"
"$CC" --target=aarch64-linux-android29 -static -O2 -Wall -o "$OUT/um-host" host.c
"$CC" --target=aarch64-linux-android29 -static -O2 -Wall -o "$OUT/init" init.c
"$CC" --target=aarch64-linux-android29 -static -O2 -Wall -o "$OUT/native" native.c
"$CC" --target=aarch64-linux-android29 -O2 -Wall -ffreestanding -fno-stack-protector -mgeneral-regs-only -fno-pic \
	-nostdlib -static -no-pie -Wl,--image-base=0x7e00000000 -Wl,-z,max-page-size=16384 -Wl,--build-id=none \
	-o "$OUT/stub" stub.c
"$CC" --target=aarch64-linux-android29 -c -o "$OUT/guest.o" guest.S
"$BIN/llvm-objcopy" -O binary --only-section=.text "$OUT/guest.o" "$OUT/guest.bin"
"$BIN/llvm-readelf" -lW "$OUT/stub" | sed -n '/Program Headers/,/^$/p'
