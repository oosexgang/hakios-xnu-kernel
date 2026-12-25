#!/usr/bin/env bash
# Whether Arcturus Engine can draw with a phone's own Vulkan driver, before anything is installed on it: the engine's test
# scenes on that driver, held to what a Mac's GPU made of them (gsi/gpud/vulkan.cpp). For any Android phone with adb, as it
# is: no root, nothing flashed, nothing left behind.
#
#   gsi/try-gpu.sh scenes OUT          the scenes written down, on a Mac: `make compare MESA=1 RUST=1` in userland/arcturus/ first
#   gsi/try-gpu.sh SCENES [REPORT]     on the phone; the report on the screen, and in REPORT
#
# GPUD=FILE: a darwin-gpud that is built already (default: gsi/gpud/build.sh makes one, which takes the NDK). ADB= another
# adb (ADB="adb -s SERIAL"). The report names the phone's model, its GPU and its driver, and nothing of whose it is.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ADB=${ADB:-adb}
die() { echo "try-gpu: $*" >&2; exit 1; }
usage() { sed -n '2,/^set /{/^set /d;s/^# \{0,1\}//;p;}' "${BASH_SOURCE[0]}"; exit "${1:-0}"; }

case ${1:-} in
"") usage 2 >&2 ;;
-h | --help) usage ;;
scenes)
	[ -n "${2:-}" ] || usage 2 >&2
	compare=$HERE/../userland/arcturus/out/host-mesa-rust/compare
	[ -x "$compare" ] || die "no $compare: make compare MESA=1 RUST=1 in userland/arcturus/"
	# (what a phone with few features cannot be asked is said to differ, and is not in the file)
	ARCTURUS_ENGINE_THROUGH_VULKAN=1 ARCTURUS_ENGINE_CAPTURE=$2 "$compare" > "$2.log" || true
	[ -s "$2" ] || die "nothing was written: $2.log"
	tail -n 1 "$2.log"
	exit
	;;
esac
SCENES=$1 REPORT=${2:-/dev/null}
[ -f "$SCENES" ] || die "no $SCENES"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
if [ -z "${GPUD:-}" ]; then
	REIMS='' "$HERE/gpud/build.sh" "$work"
	GPUD=$work/darwin-gpud.stripped
fi
[ -f "$GPUD" ] || die "no $GPUD"
# shellcheck disable=SC2086  # (ADB is words)
adb_() { $ADB "$@" < /dev/null; }
[ "$(adb_ get-state 2> /dev/null)" = device ] || die "no phone: adb devices"
[ "$(adb_ shell getprop ro.product.cpu.abi | tr -d '\r')" = arm64-v8a ] || die "a phone whose processors are not arm64"
[ "$(adb_ shell getprop ro.build.version.sdk | tr -d '\r')" -ge 30 ] || die "a phone with an Android before 11"
AT=/data/local/tmp/arcturus-try
adb_ shell mkdir -p $AT
adb_ push "$GPUD" $AT/darwin-gpud > /dev/null
adb_ push "$SCENES" $AT/scenes > /dev/null
{
	echo "$(adb_ shell getprop ro.product.model | tr -d '\r'), $(adb_ shell getprop ro.board.platform | tr -d '\r'), Android $(adb_ shell getprop ro.build.version.release | tr -d '\r')"
	adb_ shell "chmod 755 $AT/darwin-gpud; $AT/darwin-gpud --try $AT/scenes 2>&1; echo ended with \$?" | tr -d '\r'
} | tee "$REPORT"
adb_ shell rm $AT/darwin-gpud $AT/scenes
adb_ shell rmdir $AT
