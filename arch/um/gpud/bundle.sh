#!/usr/bin/env bash
# Darwin arch/um: reims-vgpu's Metal plug-in (REIMS/guest/bundle, the class RgfxMetalDevice) for iOS 27, arm64e, into
# OUT/reims-graphics: what Metal loads in a process that asks for a device once the kernel names it (boot-arg metal=1 and
# darwin-gpud running: iokit/Kernel/UmGpu.cpp), as the GSI's small image has it (arch/um/gsi/mkroot.sh).
#
#   REIMS=... MACOS_SDK=... XNUDEPS=... arch/um/gpud/bundle.sh [OUT]
#
# The plug-in is written against macOS 26.5's Metal headers (MACOS_SDK), so it is built for macOS, arm64e, then made
# iOS's (retarget.py: the platform, the frameworks' flat paths; every import it has is in iOS 27's cache), for an
# Apple A12's instructions but ARMv8.1's atomics (LSE), RCpc, the half-precision arithmetic and RDM
# (-mcpu=apple-a12+nolse+norcpc+nofp16+nordm), and without pointer authentication (arch/arm64/tools/pacstrip.c: the
# system's cache is so, and a phone such as redwood has none), and signed ad hoc (ldid -S). ld64 is XNUDEPS's
# (kernel/env.sh). The plug-in is no part of the shared cache, whose such instructions the kernel rewrites where they
# first run (arch/um/kernel/um_lse.c): on an ARMv8.0 core (Cortex-A53, A72, A73: the Galaxy M21) each of the plug-in's
# would be a trap of the stub's every time it runs -- on the M21 backboardd took 1,073 a second as the home screen
# was swiped, its reference counts' and its locks' -- so its atomics are ARMv8.0's load- and store-exclusive pairs.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../../../scripts/compat.sh
source "$HERE/../../../scripts/compat.sh"
REIMS=${REIMS:?REIMS: the checkout of reims-vgpu}
SDK=${MACOS_SDK:?MACOS_SDK: a macOS 26.5 SDK}
XNUDEPS=${XNUDEPS:?XNUDEPS: the build tools of the kernel, for ld64}
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)
B=$REIMS/guest/bundle
CXX=${CXX:-clang++}
rm -rf "$OUT/obj" && mkdir -p "$OUT/obj"
compile() {
	local src=$1 extra=()
	case "$src" in *.mm) extra=(-include "$B/src/RgfxSdkCompat.h" -fobjc-arc -Wno-unguarded-availability-new
		-Wno-deprecated-declarations -Wno-objc-protocol-method-implementation) ;; esac
	"$CXX" -target arm64e-apple-macos13.0 -mcpu=apple-a12+nolse+norcpc+nofp16+nordm -isysroot "$SDK" -std=c++17 -Os -Wno-unused-parameter -Wno-protocol \
		-I "$B/src" -I "$REIMS/crates/reims-vgpu-graphics/include" "${extra[@]}" -c "$src" -o "$OUT/obj/$(basename "$src").o"
}
export -f compile
export B SDK OUT CXX REIMS
ls "$B"/src/*.mm "$B"/src/*.cpp | xargs -P "$(nproc)" -I{} bash -c 'compile {}'
"$CXX" -target arm64e-apple-macos13.0 -isysroot "$SDK" -fuse-ld="$XNUDEPS/host/bin/ld64" -bundle -undefined dynamic_lookup \
	-framework Metal -framework Foundation -framework IOKit -framework IOSurface -F "$SDK/System/Library/PrivateFrameworks" \
	-framework IOGPU -o "$OUT/reims-graphics.macos" "$OUT"/obj/*.o 2>&1 | grep -v '^ld: warning' || true
# (the link leaves what it cannot find to dyld, -undefined dynamic_lookup: a symbol of the bundle's own left so is one a
# source made local -- dlopen then fails in every process, and Metal has no device)
own=$("${NM:-llvm-nm}" -u "$OUT/reims-graphics.macos" | grep -i rgfx || true)
[ -z "$own" ] || { echo "bundle.sh: the bundle's own symbols are left undefined:" $own >&2; exit 1; }
python3 -I "$HERE/retarget.py" "$OUT/reims-graphics.macos" "$OUT/reims-graphics" > /dev/null
cc -O2 -o "$OUT/pacstrip" "$HERE/../../arm64/tools/pacstrip.c" -lcrypto
"$OUT/pacstrip" macho "$OUT/reims-graphics" "$OUT/reims-graphics.strip" > /dev/null
mv "$OUT/reims-graphics.strip" "$OUT/reims-graphics"
# (nothing a core of ARMv8.2 with RCpc lacks may be left: the census's total is 0; nor anything ARMv8.0's Cortex-A53
# lacks, which its disassembler does not know)
left=$("$OUT/pacstrip" census "$OUT/reims-graphics" | awk '$2 == "total" { n = $1 } END { print n + 0 }')
[ "$left" = 0 ] || { echo "bundle.sh: $left instructions a phone's core may lack are left" >&2; exit 1; }
left=$("${OBJDUMP:-llvm-objdump}" --mcpu=cortex-a53 -d "$OUT/reims-graphics" | grep -c '<unknown>' || true)
[ "$left" = 0 ] || { echo "bundle.sh: $left instructions an ARMv8.0 core lacks are left" >&2; exit 1; }
ldid -S "$OUT/reims-graphics"
echo "bundle.sh: $OUT/reims-graphics ($(($(wc -c < "$OUT/reims-graphics"))) bytes)"
