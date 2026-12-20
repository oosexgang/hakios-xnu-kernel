#!/usr/bin/env bash
# Build kernel/loader/Arcturus (when requested) and package out/target/product/<codename>/.
#
#   scripts/package.sh [--device redwood] [--defconfig phone_arcturus] [--mode auto|open|full] [--build-all]
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
for d in /opt/homebrew/opt/llvm/bin /opt/homebrew/opt/bison/bin /opt/homebrew/opt/flex/bin /opt/homebrew/bin; do
	[ -d "$d" ] && PATH="$d:$PATH"
done
export PATH

DEVICE=${DEVICE:-redwood}
BUILD_ALL=''
PASS_ARGS=()
while [ $# -gt 0 ]; do
	case "$1" in
	--build-all) BUILD_ALL=1 ;;
	--device|-d)
		DEVICE=${2:?missing device after $1}
		PASS_ARGS+=("$1" "$2")
		shift
		;;
	*) PASS_ARGS+=("$1") ;;
	esac
	shift
done

if [ -n "$BUILD_ALL" ]; then
	echo "package.sh: building loader, kernel, Arcturus Engine, and helper..."
	"$R/arch/arm64/boot/build.sh"
	"$R/kernel/build.sh"
	make -C "$R/graphics/arcturus" helper
fi

PY=python3
for candidate in python3.14 python3.13 python3.12 /opt/homebrew/bin/python3.12; do
	if command -v "$candidate" > /dev/null 2>&1; then
		PY=$candidate
		break
	fi
done

exec "$PY" "$R/tools/package.py" --device "$DEVICE" "${PASS_ARGS[@]}"
