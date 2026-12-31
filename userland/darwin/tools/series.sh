#!/usr/bin/env bash
# userland/darwin/tools/series.sh TAG "EXTRA ARGS" [...] : the phone taken to its fastboot from wherever it is (park), enter tried again until
# it works, and the phone parked in its fastboot again at the end
cd "$(dirname "$0")/../../.." || exit
export PATH=/opt/homebrew/opt/coreutils/libexec/gnubin:/opt/homebrew/bin:$PATH
BASE="gpu=1 metal=1 root_apfs=ufs_darwin ufs=2 bootcpu=7 fb_hz=120 metal_gmem_binning=1 atm_diagnostic_config=0x20000000 thermal=2 th_trip=800 th_clear=740 gpu_log=1 touch_lat=1 metal_procs=SpringBoard out_mb=64"
# The phone into its own fastboot from wherever it is, without a hand: its bootloader waits there for good, where our
# loader's watchdog resets the phone after 180 s without a word from this machine (a build or an analysis between two
# series) and the phone then came up where nothing on USB answers. loader: reboot-bootloader, which lands in Android on
# this phone; Android: adb reboot bootloader (USB debugging on).
park() {
	local said=
	for i in $(seq 1 7200); do
		s=$(timeout 15 tools/bench state 2>&1 | tail -1)
		case "$s" in
		fastboot*) return 0 ;;
		loader-busy*) sleep 2 ;;
		loader*) timeout 20 fastboot reboot-bootloader > /dev/null 2>&1; sleep 10 ;;
		android:*) adb reboot bootloader; sleep 10 ;;
		unauthorized*|android-noadb*) [ -z "$said" ] && { said=1; echo "PHONE NEEDS A HAND ($(date +%T)): $s"; }; sleep 3 ;;
		*) sleep 2 ;;
		esac
		[ "$i" = 60 ] && [ -z "$said" ] && echo "WAITING FOR FASTBOOT ($(date +%T)): ${s%%:*}"
	done
	return 1
}
wait_fb() { park; }
# (series.sh park: that alone, the phone left in its fastboot for the next series)
[ "$1" = park ] && { park && echo "the phone is parked in its fastboot"; exit; }
while [ $# -ge 2 ]; do
	tag=$1 extra=$2; shift 2
	ok=0
	for try in 1 2 3 4 5 6 7 8 9 10; do
		wait_fb || break
		sleep 3
		echo "=== $tag: $extra ($(date +%T)), try $try"
		BENCH_HOME=fastboot tools/bench enter && BENCH_HOME=fastboot tools/bench ramdisk ~/ios27/flashboot.apfs && { ok=1; break; }
		echo "$tag: enter failed, waiting again"
	done
	[ $ok = 1 ] || { echo "$tag: never entered"; continue; }
	before=$(ls -t logs/*-run.log | head -1)
	BENCH_HOME=fastboot BENCH_SECS=${SECS:-240} BENCH_RAMDISK=${RAMDISK:-$HOME/ios27/root26-fps.apfs} \
		BENCH_CMDLINE="$BASE $extra" tools/bench run | grep -E "^result|^kernel"
	log=$(ls -t logs/*-run.log | head -1)
	[ "$log" = "$before" ] && { echo "$tag: no new run log"; continue; }
	echo "$tag -> $log"
	cp "$log" "logs/exp-$tag.log"
	python3 userland/darwin/tools/frames.py "$log" 2>&1 | grep -v "^ *heat" | tail -8
	[ -n "$SHOT" ] && BENCH_HOME=fastboot tools/bench screenshot "logs/shot-$tag.png"
	BENCH_HOME=fastboot tools/bench out logs/out.raw > /dev/null && python3 userland/darwin/tools/bench-out.py logs/out.raw ~/ios27/obj/metal-cache-seed --stages
done
park && echo "the phone is parked in its fastboot"
echo "=== series done"
