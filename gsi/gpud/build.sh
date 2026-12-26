#!/usr/bin/env bash
# Darwin GSI: darwin-gpud, the GPU's host, into OUT (default gsi/gpud/build): gpud.cpp, which takes one of the ways to the
# phone's GPU; kgsl.cpp, its Adreno through kgsl for Arcturus Engine, with Linux's msm_kgsl.h; kbase.cpp, its Mali through
# kbase, with kbase/mali_kbase_uapi.h; vulkan.cpp, any GPU through its Vulkan driver, with the engine's side of that
# (userland/arcturus/vulkan/driver); gles.cpp, its OpenGL ES.
#
#   gsi/gpud/build.sh [OUT]
#   REIMS=~/darwin/reims-vgpu gsi/gpud/build.sh [OUT]
#
# REIMS: the checkout of reims-vgpu, for the way through Vulkan as well (reims.cpp, with the kext's header-only rules from
# REIMS/guest/kext/src), over its library built for Android, target/aarch64-linux-android/release/libreims_vgpu_c.a (cargo
# build -p reims-vgpu-c --release --target aarch64-linux-android). The library is linked in whole, so the executable needs
# no library of its own beside it: Vulkan's loader it opens itself (libvulkan.so). Android 11 and up (bionic's
# memfd_create).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)
# shellcheck source=../sdk.sh
source "$HERE/../sdk.sh"
gsi_ndk
ENGINE=$(cd "$HERE/../../userland/arcturus" && pwd)
TC=$(dirname "$NDK_BIN")
reims=()
if [ -n "${REIMS:-}" ]; then
	LIB=$REIMS/target/aarch64-linux-android/release/libreims_vgpu_c.a
	[ -f "$LIB" ] || { echo "build.sh: no $LIB: build reims-vgpu-c for aarch64-linux-android first" >&2; exit 1; }
	# (compiler-rt's builtins: the outline atomics SDL's C in the library asks for, which bionic's libc has not)
	RT=$(ls "$TC"/lib/clang/*/lib/linux/libclang_rt.builtins-aarch64-android.a | sort -V | tail -1)
	reims=(-DDARWIN_GPUD_REIMS=1 -DRGFX_GUEST_ARM64=1 -I "$REIMS/crates/reims-vgpu-c/include"
		-I "$REIMS/crates/reims-vgpu-graphics/include" -I "$REIMS/guest/kext/src" "$HERE/reims.cpp" "$LIB" "$RT")
fi
# (gles.cpp's libEGL and libGLESv3 are the system's; arcturus-engine/chip.hpp here is Mesa's table of Adreno chips, what
# kgsl.cpp decides by)
"$TC/bin/clang++" --target=aarch64-linux-android30 -std=c++17 -O2 -g -Wall -Wextra \
	-I "$HERE" -I "$HERE/../kernel" -static-libstdc++ -o "$OUT/darwin-gpud" \
	-I "$ENGINE" "$HERE/gpud.cpp" "$HERE/kgsl.cpp" "$HERE/kbase.cpp" "$HERE/gles.cpp" "$HERE/vulkan.cpp" \
	"$ENGINE"/vulkan/driver/*.cpp ${reims[0]+"${reims[@]}"} -lm -ldl -llog -landroid \
	-lEGL -lGLESv3 -lnativewindow -Wl,--gc-sections
"$TC/bin/llvm-strip" -o "$OUT/darwin-gpud.stripped" "$OUT/darwin-gpud"
