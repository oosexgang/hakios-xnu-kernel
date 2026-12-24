#!/usr/bin/env bash
# iOS by one command, from the system image already in the phone's own partition "darwin" (doc/graphics/metal-plugin.md,
# "Building and booting"): the loader started (from Android or from the phone's fastboot), the RAM part of the flash
# boot sent (flashboot.apfs), then the kernel with the small image (root26-darwin.apfs), running until the phone is
# restarted. The phone itself always starts Android: iOS is this command, Android is a restart.
#
#   tools/ios.sh [--save] [--secs N] [--60]
#
#   --save    iOS's data on the phone, as on an iPhone: /private/var is the data volume in darwin from 12 GiB to its end
#             (var_apfs=1 ufs_write=1: the one place the kernel may write, past the system image; the empty volume
#             is written the first time from the small image's /etc/var-apfs.tmpl, made for the partition's size by
#             tools/apfs/mkvarapfs.py). Settings shows its size and what is free. Without it /private/var is in
#             memory, a fresh one each boot, and nothing is written to the phone.
#   --secs N  the kernel returns after N seconds and its log is fetched (a test run); default: never
#   --60      the panel at 60 Hz instead of 120 (cooler)
#
# ROOT=FILE another small image (default $IOS/root26-darwin.apfs); IOS as for the builds (build.config.darwin27).
# On macOS bench wants GNU's stat and LLVM's tools: Homebrew's are put first on PATH when they are there.
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
for d in /opt/homebrew/opt/coreutils/libexec/gnubin /opt/homebrew/opt/llvm/bin /opt/homebrew/bin; do
	[ -d "$d" ] && PATH="$d:$PATH"
done
export PATH
IOS=${IOS:-$(cd "$R/.." && pwd)/ios27}
ROOT=${ROOT:-$IOS/root26-darwin.apfs}
SAVE='' SECS=0 HZ=120
while [ $# -gt 0 ]; do
	case "$1" in
	--save) SAVE=1 ;;
	--secs) SECS=$2; shift ;;
	--60) HZ=60 ;;
	*) echo "ios.sh: $1: --save, --secs N or --60" >&2; exit 2 ;;
	esac
	shift
done
for f in "$IOS/flashboot.apfs" "$ROOT"; do
	[ -f "$f" ] || { echo "ios.sh: no $f (userland/darwin/userland/root26-darwin.sh makes it)" >&2; exit 1; }
done
# (the flash boot: init mounts the darwin partition as the root, read through the loader's block service (ufs=2) from
# a core of the kernel's own; the window server told the panel's rate, GMEM binning, the thermal limiter in charge from 80 C: at 120 Hz
# without it the chip passed 83 C and the kernel hung, and at its default 70 C it held the cores to 1.1-1.9 GHz and
# the frames fell from 116 a second to 77)
ARGS="gpu=1 metal=1 root_apfs=ufs_darwin ufs=2 bootcpu=7 fb_hz=$HZ metal_gmem_binning=1"
ARGS="$ARGS atm_diagnostic_config=0x20000000 thermal=2 th_trip=800 th_clear=740"
# (the data volume through the kernel's own UFS driver, ufs_native=1: through the loader each request waited up to 2 ms
# and the first start on an empty volume sat on the Apple logo for minutes)
[ -n "$SAVE" ] && ARGS="$ARGS var_apfs=1 ufs_write=1 ufs_native=1"

cd "$R"
case "$(tools/bench state 2>/dev/null | head -1)" in
loader*) tools/bench fresh ;;
*) tools/bench enter && tools/bench ramdisk "$IOS/flashboot.apfs" ;;
esac
if [ "$SECS" = 0 ]; then
	echo "ios.sh: iOS starting${SAVE:+, its data kept on the phone}; no time limit: a restart (hold power) brings Android back"
else
	echo "ios.sh: iOS starting${SAVE:+, its data kept on the phone}; the kernel returns after $SECS s with its log"
fi
BENCH_RAMDISK="$ROOT" BENCH_CMDLINE="$ARGS" BENCH_SECS="$SECS" BENCH_FOLLOW="${BENCH_FOLLOW-}" exec tools/bench run
