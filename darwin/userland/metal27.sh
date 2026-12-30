#!/bin/bash
# darwin/userland/metal27.sh: the iOS 27 CoreAnimation Metal plug-in (HakiosMetal, components/metal/plugin) for the
# phone, with Metal on Vulkan linked in (boot-arg metal_m2v=1: AdrenoMetal's frontend over metal2vulkan over Turnip),
# because upstream's own GPU core drives the A6XX only and the phone has an Adreno 840 (A8XX), which Turnip drives.
#   -> $OBJ/HakiosMetal (root26-darwin.sh: /hakios/lib/HakiosMetal.bundle; the system image's
#      /System/Library/Extensions/HakiosMetal.bundle)
# Needs first: external/turnip/build.sh (Turnip, Mesa's Vulkan headers) and external/metal2vulkan/build.sh.
#   - linked as arm64 with ld64.lld and chained fixups, the header then arm64e (env.sh's second way): the metal2vulkan
#     objects, built for arm64-apple-ios16.0, cannot go into an arm64e link
#   - the core and Mesa's compiler archives (tools/mk-mesa.sh) for IOS_ARCH=arm64 to match (not used with metal_m2v=1,
#     but the plug-in links them)
set -euo pipefail
export DARWIN_LD=/nonexistent-use-lld
# shellcheck source=../../external/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../external/lib.sh"
ext_need llvm sdk ldid bison flex
M=$IOS_REPO/components/metal/plugin
V=$EXT/m2v/out
[ -f "$V/frontend.o" ] && [ -f "$V/libadreno_metal_bridge.a" ] || ext_die "no metal2vulkan objects in $V: external/metal2vulkan/build.sh first"
export IOS_ARCH=arm64
ext_venv "$EXT/mesa-venv"
"$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; ext_die "Mesa's compiler did not build ($OBJ/mk-mesa.log)"; }
# the core is always built again: its compiled-stage cache key (Makefile: IOS_CACHE_BUILD) is a hash of the Mesa archives,
# passed as a define, and make does not rebuild compiler.o when only those archives changed
rm -rf "$M/out/ios"
make -s -C "$M" ios MESA=1 IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" -j"$(nproc)"
MESA_LIBS=$(make -s -C "$M" -f /dev/stdin IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" print <<'MK'
include tools/compiler.mk
print:
	@echo $(HAKIOS_METAL_IOS_MESA_LIBS)
MK
)
# shellcheck disable=SC2086
$DYN -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -framework CoreFoundation -lobjc \
	-I"$M/include" -I"$M/plugin" -o "$OBJ/HakiosMetal" "$M/plugin/HakiosMetalCA.m" "$M/plugin/ca_paths.c" "$M/plugin/mtlb_llvm35_upgrade.c" "$M/out/ios/libhakios-metal.a" $MESA_LIBS \
	"$V/frontend.o" "$V/libadreno_metal_bridge.a" -lc++ -Wl,-dead_strip
pac_strip "$OBJ/HakiosMetal"
"$LDID" -S "$OBJ/HakiosMetal"
echo "  HakiosMetal (with metal2vulkan): $(file -b "$OBJ/HakiosMetal" | cut -c1-60), $(stat -c %s "$OBJ/HakiosMetal") bytes"
