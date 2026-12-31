#!/usr/bin/env bash
# The Metal plug-in as the phone's image has it (metal/plugin/), built for this Mac over the engine and run: once with the
# engine's fake GPU, once with the processor's device (arcturus_plugin_test.m beside this says what that does and does not
# show). macOS only.
#
#   tests/plugin/arcturus-plugin-test.sh [DIR]     objects and logs in DIR, kept; a directory of its own otherwise
#   RUST=1 ...                                           with the core's parts in Rust (`make check RUST=1`; rust/README.md)
#   MESA=1 ...                                           with the compiler, and what needs it checked (`make check MESA=1`)
#
# SPDX-License-Identifier: MIT
set -euo pipefail
cd "$(dirname "$0")/../.."
[ "$(uname)" = Darwin ] || { echo "arcturus-plugin-test: needs macOS (its Metal stands in for Darwin's)"; exit 0; }
if [ $# -gt 0 ]; then
	out=$1
	mkdir -p "$out"
else
	out=$(mktemp -d)
	trap 'rm -rf "$out"' EXIT
fi
# (which sanitizers' programs run under here: in the kernel's tree, its tests' own way to ask)
sanitize=()
if [ -x ../../tests/sanitizers.sh ]; then
	read -r -a sanitize <<< "$(../../tests/sanitizers.sh clang)"
fi
# (the warnings left out are of the Mac's newer Metal headers beside iOS 16.5's.)
# The plug-in shows its device to the programs it lists, this one among them here, and keeps its stages where the phone does
flags=(-O1 -g "${sanitize[@]}" -Iinclude -I. -Imetal)
mesa=()
plugin=(-Wall -Wno-unused-parameter -Werror -Wno-deprecated-declarations -Wno-objc-multiple-method-names -Wno-objc-protocol-property-synthesis
	'-DHM_SHOWN="plugin_test"' "-DHM_CACHE_DIR=\"$out/cache\"")
mkdir -p "$out/cache"
rust=()
if [ -n "${RUST:-}" ]; then
	flags+=(-DARCTURUS_ENGINE_RUST)
	rust=(out/rust/release/libarcturus_core.a)
	make -s --no-print-directory "${rust[@]}"
fi

libraries=()
if [ -n "${MESA:-}" ]; then
	# (NIR's sets of modes are held in an enum of single ones: C, and no fault of what includes its header)
	if [ ${#sanitize[@]} -gt 0 ]; then mesa+=(-fno-sanitize=enum); fi
	read -r -a found <<< "$(make -s --no-print-directory mesa-flags MESA=1)"
	for flag in "${found[@]}"; do
		case $flag in
		-l* | -L* | *.a | -Wl,* | -framework) libraries+=("$flag") ;;
		*) mesa+=("$flag") ;;
		esac
	done
fi

object() { printf '%s/%s.o' "$out" "${1//\//-}"; }	# (cpu/render.cpp and adreno/render.cpp are two)
compile() {	# SOURCE: into its object, by its language; what does not compile fails the whole
	case $1 in
	*.cpp) clang++ -std=c++17 -Wall -Wextra -Werror "${flags[@]}" ${mesa[@]+"${mesa[@]}"} -c "$1" -o "$(object "$1")" ;;
	*) clang "${plugin[@]}" "${flags[@]}" -c "$1" -o "$(object "$1")" ;;
	esac
}
objects=()
pids=()
for source in $(make -s --no-print-directory sources) metal/plugin/*.m metal/ca_paths.c metal/ca_quads.c tests/plugin/arcturus_plugin_test.m; do
	compile "$source" &
	pids+=($!)
	objects+=("$(object "$source")")
	while [ "$(jobs -rp | wc -l)" -ge "$(sysctl -n hw.ncpu)" ]; do sleep 0.05; done
done
for pid in "${pids[@]}"; do wait "$pid"; done
clang++ "${flags[@]}" "${objects[@]}" ${rust[@]+"${rust[@]}"} ${libraries[@]+"${libraries[@]}"} -framework Foundation -framework Metal -framework IOKit -framework IOSurface -lobjc \
	-Wl,-U,_darwin_bench_mark -o "$out/plugin_test"

status=0
for device in FAKE PROCESSOR; do
	echo "with ARCTURUS_ENGINE_$device=1:"
	if ! env "ARCTURUS_ENGINE_$device=1" UBSAN_OPTIONS=halt_on_error=1 "$out/plugin_test" > "$out/$device.log" 2>&1; then
		status=1
		grep -av '^ok' "$out/$device.log" || true     # (what failed, and what the plug-in said of it)
	fi
	grep -a '^arcturus-plugin-test:' "$out/$device.log" || { echo "arcturus-plugin-test: it did not reach its end"; status=1; }
done
exit $status
