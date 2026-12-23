#!/bin/bash
# Darwin arch/um: Mesa's Turnip, the Vulkan driver of Adreno GPUs over KGSL, into OUT (default arch/um/gpud/build) as
# libvulkan_freedreno.so, which mkgsi.sh puts in /system/lib64/: darwin-gpud's driver on a phone whose own Adreno driver
# is below metal2vulkan's floor (reims-vgpu takes it then: crates/reims-vgpu-vulkan/src/os/linux/rt_driver.rs). An
# Adreno 740 under its Android 13 vendor's driver lacks shaderInt64, shaderOutputLayer, shaderOutputViewportIndex and
# shaderTessellationAndGeometryPointSize, which Turnip has.
#
#   MESA_SRC=<Mesa 26.3's source> [PYTHON=<python3 with mako and PyYAML>] arch/um/gpud/turnip.sh [OUT]
#
# turnip.patch, applied to MESA_SRC once: a build for Android exports the HAL module's symbol alone (HMI), for Android's
# loader, which takes no driver of a process's own; with the patch it exports the loader's entry points too
# (vk_icdGetInstanceProcAddr, by which darwin-gpud loads it, with no loader between), and lists the headless surface
# and its swapchain (VK_KHR_surface, VK_KHR_swapchain: metal2vulkan's floor). The driver is linked against the
# system's liblog, libhardware, libnativewindow, libsync and libz (Android's NDK stubs, -Dandroid-stub), and libc++
# statically.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)
MESA_SRC=$(cd "${MESA_SRC:?MESA_SRC: the source of Mesa 26.3, from https://archive.mesa3d.org/}" && pwd)
[ -n "${PYTHON:-}" ] && PATH=$(dirname "$PYTHON"):$PATH
# shellcheck source=../sdk.sh
source "$HERE/../sdk.sh"
um_ndk
TC=$NDK_BIN
B=$MESA_SRC/build-darwin-android

if ! patch -d "$MESA_SRC" -p1 -R -f -s --dry-run < "$HERE/turnip.patch" > /dev/null 2>&1; then
	patch -d "$MESA_SRC" -p1 -f -s < "$HERE/turnip.patch"
fi
cat > "$OUT/android-aarch64.cross" << EOF
[binaries]
ar = '$TC/llvm-ar'
c = ['$TC/clang', '--target=aarch64-linux-android30']
cpp = ['$TC/clang++', '--target=aarch64-linux-android30']
c_ld = 'lld'
cpp_ld = 'lld'
strip = '$TC/llvm-strip'
pkg-config = '/bin/false'

[built-in options]
c_link_args = ['-static-libstdc++']
cpp_link_args = ['-static-libstdc++']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
EOF
if [ ! -f "$B/build.ninja" ]; then
	meson setup "$B" "$MESA_SRC" --cross-file "$OUT/android-aarch64.cross" -Dbuildtype=release -Dplatforms=android \
		-Dplatform-sdk-version=30 -Dandroid-stub=true -Dandroid-strict=false -Dgallium-drivers= -Dvulkan-drivers=freedreno \
		-Dfreedreno-kmds=kgsl -Dllvm=disabled -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled \
		-Dopengl=false -Dzstd=disabled -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
		-Dlmsensors=disabled -Dbuild-tests=false -Dandroid-libbacktrace=disabled -Dvideo-codecs=
fi
ninja -C "$B" src/freedreno/vulkan/libvulkan_freedreno.so
"$TC/llvm-strip" -o "$OUT/libvulkan_freedreno.so" "$B/src/freedreno/vulkan/libvulkan_freedreno.so"
echo "turnip.sh: $OUT/libvulkan_freedreno.so"
