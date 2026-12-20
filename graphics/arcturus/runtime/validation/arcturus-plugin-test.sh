#!/bin/sh
# The Metal plug-in's objects on this Mac (plugin/tests/arcturus_plugin_test.m says what that does and does not show), under the
# address sanitizer, with every .metallib under DIR read as a library (an extracted system: hackios-xnu-kernel's sysimage/rootfs).
# macOS only.
# usage: plugin/tests/arcturus-plugin-test.sh [DIR]
#        GPU=1 plugin/tests/arcturus-plugin-test.sh [DIR]   the plug-in as built with arcturus-engine (ARCTURUS_ENGINE_GPU): this tree's
#                                                        core linked in, which finds no kernel GPU on a Mac
# DARWIN_TREE= the hackios-xnu-kernel tree (default: beside this one), for its components/metal/tools/metallib.py; without it every .metallib is read.
set -e
cd "$(dirname "$0")/../.."
[ "$(uname)" = Darwin ] || { echo "metal-plugin-test: needs macOS (its Metal stands in for Darwin's)"; exit 0; }
DARWIN_TREE=${DARWIN_TREE:-../hakios-xnu-kernel}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
gpu=
if [ -n "$GPU" ]; then
	# the core for this Mac, as `make test` builds it, under the same sanitizer
	for f in src/pm4.cpp src/gpu.cpp src/command.cpp src/compute.cpp src/texture.cpp src/render.cpp src/link.cpp src/compiler.cpp src/metallib.cpp src/c_api.cpp \
		src/compile_adreno.cpp src/cpu_compile.cpp src/cpu_exec.cpp src/cpu_texture.cpp src/cpu_device.cpp src/cpu_render.cpp src/fake_gpu.cpp; do
		clang++ -std=c++17 -O1 -g -fsanitize=address -Wall -Wextra -Werror -Iinclude -c "$f" -o "$tmp/$(basename "$f" .cpp).o"
	done
	gpu="-DARCTURUS_ENGINE_GPU -Iinclude $tmp/*.o -lc++"
	# with the core's fake GPU (ArcturusEngine.m's gpu()): command buffers and blits are tried too
	export ARCTURUS_ENGINE_FAKE=1
fi
clang -O1 -g -fsanitize=address -Wall -Wno-unused-parameter -Iruntime -framework Foundation -framework Metal -lobjc \
	runtime/validation/arcturus_plugin_test.m runtime/ArcturusEngine.m runtime/darwin_metallib.c $gpu -o "$tmp/metal_test"
files=
if [ -n "$1" ]; then
	# the MTLB ones (the GPU driver's own runtime libraries are another format: hackios-xnu-kernel's tools/metallib-test.sh)
	find "$1" -name '*.metallib' -type f > "$tmp/metallibs"
	while IFS= read -r f; do
		if [ ! -f "$DARWIN_TREE/tools/metallib.py" ] || python3 "$DARWIN_TREE/tools/metallib.py" list "$f" >/dev/null 2>&1; then
			files="$files $f"
		fi
	done < "$tmp/metallibs"
fi
"$tmp/metal_test" $files 2>&1 | grep -v '^.*ArcturusEngine: ' || true
"$tmp/metal_test" $files >/dev/null 2>&1
if [ -n "$GPU" ]; then
	# and with the processor's device, the one for a phone whose GPU the engine does not drive
	echo "with the processor:"
	ARCTURUS_ENGINE_PROCESSOR=1 "$tmp/metal_test" 2>&1 | grep 'this processor\|command buffer\|blits' || true
	ARCTURUS_ENGINE_PROCESSOR=1 "$tmp/metal_test" >/dev/null 2>&1
fi
