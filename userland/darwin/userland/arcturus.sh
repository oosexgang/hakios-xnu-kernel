#!/usr/bin/env bash
# Arcturus Engine (arcturus-engine) for iOS 26/27, arm64e, into $OBJ (userland/darwin/userland/env.sh): $OBJ/ArcturusEngine,
# the executable of ArcturusEngine.bundle, which root26-darwin.sh puts into /darwin/lib/ArcturusEngine.bundle
# (and symlinks DarwinMetal.bundle -> ArcturusEngine.bundle for flashed system volume compatibility).
#
# Built from userland/arcturus/metal/plugin/*.m, metal/ca_paths.c and metal/ca_quads.c over out/ios/libarcturus-engine.a
# (make ios MESA=1) and Mesa's compiler archives (userland/arcturus/tools/mk-mesa.sh).
#
# RUST=1: with the parts of the engine's core that are in Rust so far (userland/arcturus/rust/README.md). No phone has run
# one yet, so without it the C++ they came from is built, as before.
#
# ARCTURUS_IMAGE_ROOT: where the small image is mounted when that is not /darwin (a tree made before
# the image was mounted there): the plug-in's stage cache seed and QuartzCore's metallib are looked for there.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
M=$IOS_REPO/userland/arcturus
export IOS_ARCH=arm64e
mkdir -p "$OBJ"
if [ -d "$IOS_REPO/../rust/bin" ] && ! command -v cargo > /dev/null 2>&1; then
	export PATH="$IOS_REPO/../rust/bin:$PATH"
fi
if [ "${RUST:-}" = 0 ]; then
	RUST=
elif [ -z "${RUST:-}" ] && command -v cargo > /dev/null 2>&1 && command -v rustc > /dev/null 2>&1; then
	RUST=1
fi
"$M/tools/mk-mesa.sh" > "$OBJ/mk-mesa.log" 2>&1 || { tail -20 "$OBJ/mk-mesa.log" >&2; exit 1; }
make -s -C "$M" ios MESA=1 RUST="${RUST:-}" IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" -j"$(nproc)"
TMPMK=$(mktemp /tmp/arcturus-mesa-libs.XXXXXX.mk)
trap 'rm -f "$TMPMK"' EXIT
printf 'include tools/compiler.mk\nprint:\n\t@echo $(ARCTURUS_ENGINE_IOS_MESA_LIBS)\n' > "$TMPMK"
MESA_LIBS=$(make -s -C "$M" -f "$TMPMK" IOS_ARCH=$IOS_ARCH XNUDEPS="$XNUDEPS" print)
# the plug-in's parts, a file each, side by side
PARTS=$(mktemp -d)
trap 'rm -rf "$TMPMK" "$PARTS"' EXIT
# (ARCTURUS_IMAGE_ROOT=DIR: where the plug-in finds the small image, when it is not /darwin)
ROOT_DEF=()
[ -z "${ARCTURUS_IMAGE_ROOT:-}" ] || ROOT_DEF=("-DHM_IMAGE_ROOT=\"$ARCTURUS_IMAGE_ROOT\"")
pids=()
for part in "$M"/metal/plugin/*.m "$M/metal/ca_paths.c" "$M/metal/ca_quads.c"; do
	# shellcheck disable=SC2086
	$DYN "${ROOT_DEF[@]}" -I"$M/include" -I"$M/metal" -c -o "$PARTS/$(basename "$part").o" "$part" &
	pids+=($!)
	while [ "$(jobs -rp | wc -l)" -ge "$(nproc)" ]; do sleep 0.05; done
done
for pid in "${pids[@]}"; do wait "$pid"; done           # (set -e: the first that does not compile ends this)
# shellcheck disable=SC2086  # (DYN and MESA_LIBS are lists of words)
# (-S: no table of where each object file was on this machine)
$DYN -Wl,-S -bundle -framework Foundation -framework IOKit -framework IOSurface -framework Metal -lobjc \
	-o "$OBJ/ArcturusEngine" "$PARTS"/*.o "$M/out/ios/libarcturus-engine.a" $MESA_LIBS -lc++
pac_strip "$OBJ/ArcturusEngine"
"$LDID" -S "$OBJ/ArcturusEngine"
SIZE=$(wc -c < "$OBJ/ArcturusEngine" | tr -d " ")    # (stat differs between a Mac's and GNU's, and either may come first)
echo "  ArcturusEngine: $(file -b "$OBJ/ArcturusEngine" | cut -c1-60), $SIZE bytes"
