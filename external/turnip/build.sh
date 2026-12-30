#!/bin/bash
# external/turnip/build.sh: Turnip, Mesa's Vulkan driver for Adreno GPUs, for iOS 27 on the Adreno 840
#   -> $OBJ/libvulkan_freedreno.dylib (root26-darwin.sh puts it in /hakios/lib; the Metal plug-in and OpenGL open it there)
#
# Sources (all fetched):
#   Mesa         https://gitlab.freedesktop.org/mesa/mesa at 85fda3b (MIT), with mesa-85fda3b-popsicle.patch: the Darwin
#                kernel backend (tu_knl_darwin*), from dada's gpu2/mesa-85fda3b-dada.patch
#                (https://github.com/superboyyy/hakios-arm64e-dada), the Adreno 840 (A8XX) entries, and our fixes
#                (HakiosGPU service name, built-in shader cache, queue and cache-maintenance fixes)
#   Adreno740    https://github.com/UniXNU/Adreno740 at 6fa7bae (MIT): NativeAdrenoABI.h, the kernel interface's header
# Built as upstream HakiOS builds Mesa for iOS 27 on Linux: LLVM's clang + ld64.lld with chained fixups, code for arm64
# with the header then saying arm64e, signed with ldid.
set -euo pipefail
# shellcheck source=../lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../lib.sh"
HERE=$EXT_DIR/turnip
ext_need llvm sdk ldid git curl python3
MESA_PIN=85fda3b36405bcaea8bffc64aa4f2651dc90770d
ABI_PIN=6fa7bae2a5b3b523e790eb3e0348af4d98969e4d
G=$EXT/turnip
MESA=$G/mesa; ABI=$G/Adreno740; B=$G/build
ext_git https://gitlab.freedesktop.org/mesa/mesa.git $MESA_PIN "$MESA" "$HERE/mesa-85fda3b-popsicle.patch"
ext_git https://github.com/UniXNU/Adreno740.git $ABI_PIN "$ABI"
ext_venv "$EXT/mesa-venv"
mkdir -p "$B"
T="'-target', 'arm64-apple-ios16.0', '-isysroot', '$SDK'"
cat > "$B/ios27.cross" <<EOF
[binaries]
c = ['$LLVM/clang', $T]
cpp = ['$LLVM/clang++', $T, '-stdlib=libc++']
objc = ['$LLVM/clang', $T]
ar = '$LLVM/llvm-ar'
ranlib = '$LLVM/llvm-ranlib'
strip = '$LLVM/llvm-strip'
pkg-config = 'false'
[built-in options]
c_args = ['-DRW_SERVICE="HakiosGPU"', '-fstack-protector-strong']
cpp_args = ['-DRW_SERVICE="HakiosGPU"', '-fstack-protector-strong']
c_link_args = ['-fuse-ld=lld', '-Wl,-fixup_chains']
cpp_link_args = ['-fuse-ld=lld', '-Wl,-fixup_chains']
objc_link_args = ['-fuse-ld=lld', '-Wl,-fixup_chains']
[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'
[properties]
needs_exe_wrapper = true
EOF
OPTIONS=(-Dgallium-drivers= -Dvulkan-drivers=freedreno -Dfreedreno-kmds=darwin "-Dtu-darwin-abi-dir=$ABI"
	-Dplatforms=macos -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled
	-Dgles2=disabled -Dllvm=disabled -Dxmlconfig=disabled -Dshader-cache=enabled
	-Dtools= -Dbuild-tests=false -Dvideo-codecs= -Dvulkan-layers= -Dlibunwind=disabled -Dlmsensors=disabled
	-Dvalgrind=disabled -Dexpat=disabled -Dzstd=disabled -Dbuildtype=release -Db_ndebug=true
	-Dtu-builtin-source-id=hakios -Dtu-builtin-pack-header=)
if [ ! -f "$B/tu/build.ninja" ]; then
	env CFLAGS= CXXFLAGS= CPPFLAGS= LDFLAGS= \
		meson setup "$B/tu" "$MESA" --cross-file "$B/ios27.cross" --wrap-mode=nodownload "${OPTIONS[@]}" > "$B/meson-setup.log" 2>&1 \
		|| { tail -25 "$B/meson-setup.log"; ext_die "meson setup failed ($B/meson-setup.log)"; }
fi
# The build id (the key of the GPU's shader caches): the Mesa commit and our changes to it. core.abbrev=9: the index
# lines' object names as a full clone of Mesa shortens them (a one-commit fetch would shorten them to 7), so every
# clone gives the phone build's id
BUILD_ID=$( (cd "$MESA" && git rev-parse HEAD && git -c core.abbrev=9 diff --no-color) | sha256sum | cut -c1-40)
if ! grep -q "TU_BUILD_ID_OVERRIDE=\"$BUILD_ID\"" "$B/tu/build.ninja" 2>/dev/null; then
	meson configure "$B/tu" -Dtu-build-id="$BUILD_ID" > /dev/null
fi
ninja -C "$B/tu" src/freedreno/vulkan/libvulkan_freedreno.dylib > "$B/ninja.log" 2>&1 \
	|| { grep -A12 FAILED "$B/ninja.log" | head -40; ext_die "the build failed ($B/ninja.log)"; }
# No flat-namespace imports. Mesa's entry-point tables name every tu_*/vk_common_*/wsi_* entry point weakly; the ones
# nothing defines stay undefined, and Mesa's -undefined dynamic_lookup made them flat imports: dyld searched every loaded
# image for each of ~5571 names at load (2.5 s at an app's first Metal use). So the library is linked again WITHOUT
# dynamic_lookup, those names taken from a weak-linked stub library that is never installed (/hakios/lib/libtu-absent.dylib,
# a .tbd made from the first link's list): weak imports of a missing weak library are NULL at once.
DYLIB=$B/tu/src/freedreno/vulkan/libvulkan_freedreno.dylib
"$LLVM/llvm-nm" -m -u "$DYLIB" | grep 'dynamically looked up' | awk '{for (i = 1; i <= NF; i++) if ($i ~ /^_/) { print $i; break }}' \
	| sort -u > "$B/tu-absent.txt" || true
if [ -s "$B/tu-absent.txt" ]; then
	{
		echo '--- !tapi-tbd'; echo 'tbd-version: 4'; echo 'targets: [ arm64-ios ]'
		echo "install-name: '/hakios/lib/libtu-absent.dylib'"; echo 'exports:'; echo '  - targets: [ arm64-ios ]'
		echo '    symbols: ['; sed 's/^/      /; s/$/,/' "$B/tu-absent.txt" | sed '$ s/,$//'; echo '    ]'; echo '...'
	} > "$B/tu-absent.tbd"
	LINK=$(cd "$B/tu" && ninja -t commands src/freedreno/vulkan/libvulkan_freedreno.dylib | tail -1)
	[[ "$LINK" == *dynamic_lookup* ]] || ext_die "the link line has no dynamic_lookup to take out"
	LINK=${LINK//-Wl,-undefined,dynamic_lookup/}
	(cd "$B/tu" && eval "$LINK -Wl,-weak_library,$B/tu-absent.tbd") || ext_die "the link without dynamic_lookup failed"
	echo "  linked again without dynamic_lookup: $(wc -l < "$B/tu-absent.txt") absent entry points weak from libtu-absent"
fi
[ "$("$LLVM/llvm-nm" -m -u "$DYLIB" | grep -c 'dynamically looked up' || true)" -eq 0 ] || ext_die "flat-namespace imports left"
LIB=$OBJ/libvulkan_freedreno.dylib
"$LLVM/llvm-strip" -x -o "$LIB" "$DYLIB"
"$LLVM/llvm-install-name-tool" -id /hakios/lib/libvulkan_freedreno.dylib "$LIB"
# (grep -c, not -q: with pipefail, -q ends the pipe early and the writer's SIGPIPE fails the check)
[ "$("$LLVM/llvm-nm" -gU "$LIB" | grep -c ' T _vk_icdGetInstanceProcAddr')" -ge 1 ] || ext_die "no vk_icdGetInstanceProcAddr"
[ "$(strings "$LIB" | grep -c '^HakiosGPU$')" -ge 1 ] || ext_die "the library does not name HakiosGPU"
ext_arm64e "$LIB"
"$LDID" -S "$LIB"
echo "  Turnip: $LIB ($(stat -c %s "$LIB") bytes), build id $BUILD_ID"
