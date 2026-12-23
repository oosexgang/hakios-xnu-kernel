#!/bin/bash
# Darwin arch/um: kbase_drm.c's tests on the host (kbase_test.c, a kbase of its own behind /dev/mali0).
#   MESA_SRC=... arch/um/gpud/kbase/test.sh
# MESA_SRC is the Mesa tree panvk.sh builds (its include/drm-uapi); libdrm's xf86drm.h from the host.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
MESA_SRC=${MESA_SRC:-$HOME/darwin/mesa-26.3.2}
OUT=${OUT:-$(mktemp -d)}
${CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined \
	-I"$HERE" -I"$MESA_SRC/include" $(pkg-config --cflags libdrm) \
	"$HERE/kbase_drm.c" "$HERE/kbase_test.c" -lpthread -o "$OUT/kbase_test"
"$OUT/kbase_test"
