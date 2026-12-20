#!/usr/bin/env bash
# Darwin OpenCore (boot/opencore): read a Snapdragon phone over ADB or use its device profile,
# build its EFI folder + OpenDuet UEFI + boot.img with this checkout's kernel and loader, and boot from RAM.
#
#   tools/opencore.sh                       interactive flow: dump, build, check, boot
#   tools/opencore.sh COMMAND [ARGS]        any OpenCore subcommand (tools/opencore.sh --help)
#
# OPENCORE=DIR: override the OpenCore checkout path (defaults to <repo>/boot/opencore).
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
OC=${OPENCORE:-$R/boot/opencore}
if [ ! -x "$OC/opencore" ]; then
	echo "opencore.sh: missing $OC/opencore" >&2
	exit 1
fi
exec "$OC/opencore" --darwin "$R" "$@"
