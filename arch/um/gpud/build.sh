#!/usr/bin/env bash
# Darwin arch/um: darwin-gpud, the GPU's host (gpud.cpp, with the kext's header-only rules from REIMS/guest/kext/src;
# kgsl.cpp, the phone's Adreno through kgsl for Arcturus Engine, with Linux's msm_kgsl.h; kbase.cpp, the phone's Mali
# through kbase, with kbase/mali_kbase_uapi.h), into OUT (default
# arch/um/gpud/build), over reims-vgpu's library
# built for Android (REIMS: its checkout, with target/aarch64-linux-android/release/libreims_vgpu_c.a; the build:
# cargo build -p reims-vgpu-c --release --target aarch64-linux-android). The library is linked in whole, so the
# executable needs no library of its own beside it: Vulkan's loader it opens itself (libvulkan.so). Android 11 and up
# (bionic's memfd_create, which the library calls).
#
#   REIMS=~/darwin/reims-vgpu arch/um/gpud/build.sh [OUT]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)
REIMS=${REIMS:?REIMS: the checkout of reims-vgpu}
LIB=$REIMS/target/aarch64-linux-android/release/libreims_vgpu_c.a
[ -f "$LIB" ] || { echo "build.sh: no $LIB: build reims-vgpu-c for aarch64-linux-android first" >&2; exit 1; }
# shellcheck source=../sdk.sh
source "$HERE/../sdk.sh"
um_ndk
TC=$(dirname "$NDK_BIN")
# (compiler-rt's builtins: the outline atomics SDL's C in the library asks for, which bionic's libc has not)
RT=$(ls "$TC"/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a | sort -V | tail -1)
# (gles.cpp: the phone's OpenGL ES, for CoreAnimation's renderer of it, where reims-vgpu's device is not to be had:
# libEGL and libGLESv3, the system's)
# (arcturus-engine/chip.hpp here: Mesa's table of Adreno chips, what kgsl.cpp decides by)
"$TC/bin/clang++" --target=aarch64-linux-android30 -std=c++17 -O2 -g -Wall -Wextra -DRGFX_GUEST_ARM64=1 \
	-I "$HERE" -I "$HERE/../kernel" -I "$REIMS/crates/reims-vgpu-c/include" \
	-I "$REIMS/crates/reims-vgpu-graphics/include" -I "$REIMS/guest/kext/src" -static-libstdc++ -o "$OUT/darwin-gpud" \
	"$HERE/gpud.cpp" "$HERE/kgsl.cpp" "$HERE/kbase.cpp" "$HERE/gles.cpp" "$LIB" "$RT" -lm -ldl -llog -landroid -lEGL \
	-lGLESv3 -lnativewindow -Wl,--gc-sections
"$TC/bin/llvm-strip" -o "$OUT/darwin-gpud.stripped" "$OUT/darwin-gpud"
