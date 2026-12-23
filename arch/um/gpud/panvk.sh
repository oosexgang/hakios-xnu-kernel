#!/bin/bash
# Darwin arch/um: Mesa's PanVK, the Vulkan driver of Mali GPUs, for a phone whose Mali has Arm's kbase driver and no
# panfrost (Samsung's Exynos phones): into OUT (default arch/um/gpud/build) as libvulkan_panfrost.so, which mkgsi.sh
# puts in /system/lib64/. PanVK speaks panfrost's DRM interface; kbase/kbase_drm.c answers it over kbase's, linked in
# with the linker's --wrap of the C library's calls on files (the comment at its top).
#
#   MESA_SRC=<Mesa 26.3's source> [PYTHON=<python3 with mako and PyYAML>] HOST_TOOLS=<prefix> arch/um/gpud/panvk.sh [OUT]
#
# HOST_TOOLS: a prefix whose bin has Mesa's mesa_clc, vtn_bindgen2 and panfrost_compile for the build machine (meson setup
# -Dtools=panfrost -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dprecomp-compiler=enabled
# -Dinstall-precomp-compiler=true, with LLVM, libclc and SPIRV-LLVM-Translator of one version), and its lib the
# libraries they need. panvk.patch, applied to MESA_SRC once (as turnip.patch, which it needs for the loader's entry
# points): the swapchain on Android, and the kbase file and its --wrap. panvk-bifrost-v6.patch, the same way: the
# Bifrost compiler's subgroup instructions in the encodings of the first Bifrost (v6: Mali-G71, G72), which has no
# CLPER of v7's kind and a WMASK of its own (bit 6 set, as Arm's compiler packs it), where Mesa's faulted
# (INSTR_INVALID_ENC). panvk-bifrost-descriptors.patch, the same way: descriptors updated after their set is bound
# on Bifrost, as metal2vulkan updates its arrays (Bifrost's tables are filled from the sets by a job on the GPU, when
# the commands run). panvk-bifrost-direct-tables.patch, the same way: a stage's textures, or its samplers, of one set
# read by the GPU from the set itself, up to 65,535 of them, where PanVK copied each draw's into a table of its own
# (and the copy broke past about a thousand). nir-gcm-waterfall.patch, the same way: NIR's global code motion keeps
# in place what is inside the loop nir_lower_non_uniform_access builds (an if run once by each lane's index), where it
# moved Bifrost's texture instruction (by then an intrinsic it may reorder) out of the loop, so a subgroup's lanes all
# took the first one's texture. panvk-bifrost-floor.patch, the same way: more of what metal2vulkan's floor asks of a
# Bifrost Mali on a job manager -- the copy of descriptors into a stage's tables run as workgroups of one thread (all in
# one workgroup faulted the job from about a thousand), 65,535 samplers a stage, timestamps (the GPU's timer, read by a
# job that asks for the cycle counter: kbase_drm.c runs it with PERMON), a vertex shader's layer and viewport index, and
# layer 0 alone for a vertex shader that writes no layer (JM drew into every layer). panvk-bifrost-storage-images.patch,
# the same way: storage images and texel buffers addressed by the shader from their descriptors in the set, out-of-bounds
# accesses checked there, where the attribute table's 9-bit index held a stage to 32 storage images and a set to 256; it
# mends two faults of Mesa's the change showed (Bifrost's scheduler read a store's conversion descriptor from the
# passthrough; NIR did not take Panfrost's converting store for a write to memory). panvk-host-ptr.patch, the same way:
# VK_EXT_external_memory_host where kbase_drm.c offers the process's own memory (DARWIN_USERPTR), so that metal2vulkan
# imports a guest's pages in place rather than copying them at each commit. libdrm is Mesa's wrap, linked
# statically.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)
MESA_SRC=$(cd "${MESA_SRC:?MESA_SRC: the source of Mesa 26.3, from https://archive.mesa3d.org/}" && pwd)
HOST_TOOLS=$(cd "${HOST_TOOLS:?HOST_TOOLS: a prefix with mesa_clc and panfrost_compile in bin}" && pwd)
[ -n "${PYTHON:-}" ] && PATH=$(dirname "$PYTHON"):$PATH
PATH=$HOST_TOOLS/bin:$PATH
export LD_LIBRARY_PATH=$HOST_TOOLS/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
# shellcheck source=../sdk.sh
source "$HERE/../sdk.sh"
um_ndk
TC=$NDK_BIN
B=$MESA_SRC/build-darwin-panvk

PATCHES=(turnip panvk panvk-bifrost-v6 panvk-bifrost-descriptors panvk-bifrost-direct-tables nir-gcm-waterfall
	panvk-bifrost-floor panvk-bifrost-storage-images panvk-host-ptr)
# How many of PATCHES, from the first, MESA_SRC has already: the most of them that undo cleanly, the last first, on a
# copy of the files they touch (a patch alone may not undo where a later one changed its lines). The rest are applied
# in order, each once it is known to apply whole: patch leaves a file half patched otherwise.
undoes() {
	local t i
	t=$(mktemp -d)
	for p in "${PATCHES[@]}"; do
		sed -n 's|^+++ b/\([^[:space:]]*\).*|\1|p' "$HERE/$p.patch"
	done | sort -u | while read -r f; do
		[ ! -f "$MESA_SRC/$f" ] || { mkdir -p "$t/$(dirname "$f")" && cp "$MESA_SRC/$f" "$t/$f"; }
	done
	for ((i = $1 - 1; i >= 0; i--)); do
		if ! patch -d "$t" -p1 -R -f -s --dry-run < "$HERE/${PATCHES[i]}.patch" > /dev/null 2>&1 ||
			! patch -d "$t" -p1 -R -f -s --no-backup-if-mismatch < "$HERE/${PATCHES[i]}.patch" > /dev/null 2>&1; then
			rm -rf "$t"
			return 1
		fi
	done
	rm -rf "$t"
}
have=${#PATCHES[@]}
while [ "$have" -gt 0 ] && ! undoes "$have"; do
	have=$((have - 1))
done
for ((i = have; i < ${#PATCHES[@]}; i++)); do
	if ! patch -d "$MESA_SRC" -p1 -f -s --dry-run < "$HERE/${PATCHES[i]}.patch" > /dev/null; then
		echo "panvk.sh: ${PATCHES[i]}.patch does not apply to MESA_SRC, which has the first $have of the patches" >&2
		exit 1
	fi
	patch -d "$MESA_SRC" -p1 -f -s --no-backup-if-mismatch < "$HERE/${PATCHES[i]}.patch"
done
mkdir -p "$MESA_SRC/src/panfrost/vulkan/darwin-kbase"
for f in kbase_drm.c mali_kbase_uapi.h darwin_panfrost.h; do
	cmp -s "$HERE/kbase/$f" "$MESA_SRC/src/panfrost/vulkan/darwin-kbase/$f" ||
		cp "$HERE/kbase/$f" "$MESA_SRC/src/panfrost/vulkan/darwin-kbase/$f"
done
cat > "$OUT/android-aarch64.cross" << EOT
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
EOT
if [ ! -f "$B/build.ninja" ]; then
	meson setup "$B" "$MESA_SRC" --cross-file "$OUT/android-aarch64.cross" -Dbuildtype=release -Dplatforms=android \
		-Dplatform-sdk-version=30 -Dandroid-stub=true -Dandroid-strict=false -Dgallium-drivers= -Dvulkan-drivers=panfrost \
		-Dmesa-clc=system -Dprecomp-compiler=system -Dallow-fallback-for=libdrm -Dlibdrm:default_library=static \
		-Dllvm=disabled -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled \
		-Dopengl=false -Dzstd=disabled -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
		-Dlmsensors=disabled -Dbuild-tests=false -Dandroid-libbacktrace=disabled -Dvideo-codecs=
fi
ninja -C "$B" src/panfrost/vulkan/libvulkan_panfrost.so
"$TC/llvm-strip" -o "$OUT/libvulkan_panfrost.so" "$B/src/panfrost/vulkan/libvulkan_panfrost.so"
echo "panvk.sh: $OUT/libvulkan_panfrost.so"
