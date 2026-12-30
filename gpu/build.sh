#!/usr/bin/env bash
# The GPU driver for iOS 26/27, arm64e: $OBJ/Gpu (OBJ: default gpu/out/plugin), the executable of the Metal plug-in's
# bundle, which a system image keeps as /System/Library/Extensions/DarwinMetal.bundle/Gpu.
#
# Built from metal/plugin/*.m, metal/ca_paths.c and metal/ca_quads.c over out/ios/libgpu.a (make ios MESA=1) and Mesa's
# compiler archives (tools/mk-mesa.sh). Build the kernel first: it makes the cross compiler, xnu-clang.
#
#   DARWIN_SDK, DARWIN_LD  the iPhoneOS 16.5 SDK and ld64, when they are not theos' (THEOS=)
#   LDID                   ldid (procursus' or theos'), for the signature
#   RUST=1                 with the parts of the core that are in Rust so far (rust/README.md). No phone has run one yet
#   GPU_IMAGE_ROOT=DIR     where the plug-in finds its cache and QuartzCore's metallib, when that is not /darwin
#   CACHE_BUILD=KEY        the compiled stages' key (24 hex digits, `strings Gpu` of the build that made them) in place of the
#                          one made from the compiler's sources and archives. For a compiler that is the same but for its
#                          comments or its archives' dates, so that a seed of its stages is found again; with any other
#                          difference the GPU would run stages of another compiler, so compare the two first
set -e
M=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(dirname "$M")
# shellcheck source=../makedefs/env.sh
source "$REPO/makedefs/env.sh"
[ -x "$XNUDEPS/host/bin/xnu-clang" ] || { echo "the cross compiler is made by makedefs/build.sh: build the kernel first" >&2; exit 1; }
OBJ=${OBJ:-$M/out/plugin}
LDID=${LDID:-$(command -v ldid || echo "${THEOS:-}/toolchain/linux/iphone/bin/ldid")}
SDK=${DARWIN_SDK:-${THEOS:-}/sdks/iPhoneOS16.5.sdk}
# Linked by ld64 (theos' cctools, or DARWIN_LD), as arm64e. Without it by LLVM's ld64.lld, which cannot link arm64e
# code dyld accepts: then the code is built for arm64 with chained fixups and its header named arm64e afterwards
DARWIN_LD=${DARWIN_LD:-${THEOS:-}/toolchain/linux/iphone/bin/ld}
if [ -x "$DARWIN_LD" ]; then
	DYN="xnu-clang -arch arm64e -isysroot $SDK -I$REPO/bsd/sys -O1 -mios-version-min=16.0 --ld-path=$DARWIN_LD"
	DARWIN_LLD=0
else
	echo "no ld64 at $DARWIN_LD (theos' toolchain, or DARWIN_LD=FILE): linked by ld64.lld, as arm64" >&2
	DYN="xnu-clang -arch arm64 -Xclang -target-feature -Xclang +pauth -isysroot $SDK -I$REPO/bsd/sys -O1 -mios-version-min=16.0 -Wl,-fixup_chains"
	DARWIN_LLD=1
fi
# pacstrip (tools/pacstrip.c) rewrites the PAC instructions of an arm64e Mach-O and signs its pages again
PACSTRIP=$M/out/pacstrip
if [ ! -x "$PACSTRIP" ] || [ "$M/tools/pacstrip.c" -nt "$PACSTRIP" ]; then
	PACSTRIP_FLAGS=()
	for openssl in /opt/homebrew/opt/openssl@3 /usr/local/opt/openssl@3; do
		if [ -f "$openssl/include/openssl/sha.h" ]; then
			PACSTRIP_FLAGS=("-I$openssl/include" "-L$openssl/lib")
			break
		fi
	done
	mkdir -p "$M/out"
	cc -O2 ${PACSTRIP_FLAGS[@]+"${PACSTRIP_FLAGS[@]}"} -o "$PACSTRIP" "$M/tools/pacstrip.c" -lcrypto ||
		{ echo "pacstrip did not build (it needs libcrypto)" >&2; exit 1; }
fi
# pac_strip FILE: in place; the build stops when pacstrip refuses it
pac_strip() {
	[ "$DARWIN_LLD" = 0 ] || python3 -c '
import struct, sys
f = open(sys.argv[1], "r+b"); h = f.read(12)
if struct.unpack("<III", h) == (0xfeedfacf, 0x0100000c, 0):
	f.seek(8); f.write(struct.pack("<I", 0x80000002))' "$1"
	"$PACSTRIP" macho "$1" "$1.strip" > /dev/null || { echo "pacstrip refused $1: not an arm64e Mach-O" >&2; exit 1; }
	mv "$1.strip" "$1"
}
export IOS_ARCH=arm64e
mkdir -p "$OBJ"
"$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; exit 1; }
case ${CACHE_BUILD:-} in
*[!0-9a-f]*) echo "CACHE_BUILD=$CACHE_BUILD: hex digits are what a key is" >&2; exit 1 ;;
esac
make -s -C "$M" ios MESA=1 RUST="${RUST:-}" IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" -j"${JOBS:-4}" \
	${CACHE_BUILD:+"IOS_CACHE_BUILD=$CACHE_BUILD"}
TMPMK=$(mktemp /tmp/gpu-mesa-libs.XXXXXX.mk)
trap 'rm -f "$TMPMK"' EXIT
printf 'include tools/compiler.mk\nprint:\n\t@echo $(GPU_IOS_MESA_LIBS)\n' > "$TMPMK"
MESA_LIBS=$(make -s -C "$M" -f "$TMPMK" IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" print)
# the plug-in's parts, a file each, side by side
PARTS=$(mktemp -d)
trap 'rm -rf "$TMPMK" "$PARTS"' EXIT
# (GPU_IMAGE_ROOT=DIR: where the plug-in finds the small image, when it is not /darwin)
ROOT_DEF=()
[ -z "${GPU_IMAGE_ROOT:-}" ] || ROOT_DEF=("-DHM_IMAGE_ROOT=\"$GPU_IMAGE_ROOT\"")
pids=()
for part in "$M"/metal/plugin/*.m "$M/metal/ca_paths.c" "$M/metal/ca_quads.c"; do
	# shellcheck disable=SC2086
	$DYN ${ROOT_DEF[@]+"${ROOT_DEF[@]}"} -I"$M/include" -I"$M/metal" -c -o "$PARTS/$(basename "$part").o" "$part" &
	pids+=($!)
	while [ "$(jobs -rp | wc -l)" -ge "${JOBS:-4}" ]; do sleep 0.05; done
done
for pid in "${pids[@]}"; do wait "$pid"; done           # (set -e: the first that does not compile ends this)
# shellcheck disable=SC2086  # (DYN and MESA_LIBS are lists of words)
$DYN -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lobjc \
	-o "$OBJ/Gpu" "$PARTS"/*.o "$M/out/ios/libgpu.a" $MESA_LIBS -lc++
pac_strip "$OBJ/Gpu"
"$LDID" -S "$OBJ/Gpu"
SIZE=$(wc -c < "$OBJ/Gpu" | tr -d " ")    # (stat differs between a Mac's and GNU's, and either may come first)
echo "  Gpu: $(file -b "$OBJ/Gpu" | cut -c1-60), $SIZE bytes"
