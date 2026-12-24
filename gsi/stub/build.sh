#!/bin/bash
# Darwin GSI: the stub every process of the system starts as (stub.c), for the launcher's directory as darwin-stub.
#   [OUT=<dir>] gsi/stub/build.sh
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"
# shellcheck source=../sdk.sh
source ../sdk.sh
gsi_ndk
OUT=${OUT:-build}
mkdir -p "$OUT"
# (freestanding and static at 0x7e00000000, GSI_STUB_TEXT: seccomp lets that range alone make system calls)
"$NDK_BIN/clang" --target=aarch64-linux-android29 -O2 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector \
	-mgeneral-regs-only -mno-outline-atomics -fno-pic -fno-builtin -nostdlib -static -no-pie -Wno-unused-command-line-argument \
	-Wl,--image-base=0x7e00000000 -Wl,-z,max-page-size=16384 -Wl,--build-id=none -Wl,-z,noexecstack \
	-I ../kernel -o "$OUT/darwin-stub" stub.c
