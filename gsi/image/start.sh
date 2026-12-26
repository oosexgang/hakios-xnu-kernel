#!/system/bin/sh
# Darwin GSI: run by init (darwin.rc) once /data is there. The machine (darwin-launcher) with the phone's panel, touch
# screen and keys; its console is /data/local/tmp/darwin/console.log, the run before it console.1.log (adb shell can
# read them). The system powering off powers the phone off; its restarting restarts darwin-launcher; a crash of darwin-launcher starts it again.
umask 022
H=/system/darwin
LOG=/data/local/tmp/darwin
mkdir -p $LOG
chmod 0755 $LOG
# The processors the machine is given: every online one but one, which is left to Android's own services (the audio
# and camera servers, SurfaceFlinger and the composer), at least 4 and at most 8 -- as Darwin on a phone of its own runs
# (cpus=7 on redwood). Only the big ones, as before (4 on redwood), were too few: the widgets' extensions went past their
# watchdog's time and were killed, and the home screen's widgets stayed white or showed a picture of days before.
cpus=$(($(grep -c ^processor /proc/cpuinfo) - 1))
[ $cpus -lt 4 ] && cpus=4
[ $cpus -gt 8 ] && cpus=8
# reims-vgpu's views of the machine's memory are mappings of their own, one or more for each piece a process maps, and so
# are kgsl's for Arcturus Engine (one for each run of a buffer's pages: 29000 eight minutes after a start on redwood):
# past Linux's default of 65530 a mapping is refused and what the GPU reads is not there (the host's log says so). As init
# would, on a system that lets it (this domain is permissive; a refusal leaves the default, and the log says it).
echo 1048576 > /proc/sys/vm/max_map_count 2> /dev/null
echo "start.sh: vm.max_map_count $(cat /proc/sys/vm/max_map_count)" >> $LOG/start.log
# A vendor caps its processors' clocks while Android boots and lifts the caps once Android says it has booted
# (sys.boot_completed), which this system never says: on a Dimensity 9300+ they stayed at 1.8, 2.4 and 2.2 GHz of 2.0,
# 2.85 and 3.4 (touch_boost and fpsgo set them at boot). Each policy's limit back at its processors' own, once; the
# kernel's thermal limits are requests of their own and stay. cpu.log shows a cap that comes back.
for p in /sys/devices/system/cpu/cpufreq/policy*; do
	m=$(cat $p/cpuinfo_max_freq 2> /dev/null) || continue
	was=$(cat $p/scaling_max_freq)
	[ "$was" -lt "$m" ] && echo $m > $p/scaling_max_freq 2> /dev/null
	echo "start.sh: ${p##*/} max $was, now $(cat $p/scaling_max_freq), of $m" >> $LOG/start.log
done
# What the phone's processors do while the machine starts -- their clocks against their limits, the load, the hottest
# thermal zone, the cpuset this runs in, and at 3 minutes what takes the time, the processors darwin-launcher's threads
# last ran on and the kernel's pressure stall figures where it keeps them -- every 10 s for 10 minutes, into cpu.log: a
# phone on which it starts much slower than on another says why there. (Nothing pins darwin-launcher: on a Snapdragon
# 778G, darwin-launcher on its four big processors alone took 331 s to its first frame against 174 s on all eight, and
# in Android's top-app groups it drew none in 5 minutes; Linux spreads its threads best.)
(
	for f in /proc/self/cpuset /proc/self/cgroup; do echo "$f: $(tr '\n' ' ' < $f 2> /dev/null)"; done
	for p in /sys/devices/system/cpu/cpufreq/policy*; do
		echo "$p: cpus $(cat $p/related_cpus) $(cat $p/scaling_governor) min $(cat $p/scaling_min_freq) max $(cat $p/scaling_max_freq) of $(cat $p/cpuinfo_max_freq)"
	done
	n=0
	while [ $n -lt 60 ]; do
		line="$(cut -d' ' -f1 /proc/uptime) s: load $(cut -d' ' -f1-3 /proc/loadavg), online $(cat /sys/devices/system/cpu/online), kHz"
		for p in /sys/devices/system/cpu/cpufreq/policy*; do line="$line $(cat $p/scaling_cur_freq)/$(cat $p/scaling_max_freq)"; done
		hot=0
		for t in /sys/class/thermal/thermal_zone*/temp; do
			c=$(cat $t 2> /dev/null) || continue
			case $c in '' | *[!0-9]*) continue ;; esac
			[ $c -gt $hot ] && hot=$c
		done
		echo "$line, hottest zone $((hot / 1000)) C"
		if [ $n -eq 18 ]; then
			top -b -n 1 -m 15 2> /dev/null
			for pid in $(pidof darwin-launcher darwin-gpud); do
				echo "$pid $(cat /proc/$pid/comm): $(grep -E '^(Threads|Cpus_allowed_list)' /proc/$pid/status | tr '\t\n' '  ')"
				echo "  threads by the processor they last ran on: $(ps -T -o PSR= -p $pid 2> /dev/null | sort -n | uniq -c | tr -s ' \n' '  ')"
				echo "  threads by state: $(ps -T -o S= -p $pid 2> /dev/null | sort | uniq -c | tr -s ' \n' '  ')"
				for t in /proc/$pid/task/*; do
					[ "$(cut -d' ' -f3 $t/stat 2> /dev/null)" = D ] && echo "  waiting thread ${t##*/}: $(cat $t/wchan 2> /dev/null)"
				done | head -20
			done
			for f in /proc/pressure/cpu /proc/pressure/memory /proc/pressure/io; do
				[ -r $f ] && echo "$f: $(tr '\n' ' ' < $f)"
			done
		fi
		sleep 10
		n=$((n + 1))
	done
) > $LOG/cpu.log 2>&1 &
# Metal: the boot-arg metal=1, its GPU darwin-gpud on the phone's Vulkan (in /system/bin/, where the linker gives it the
# system's libraries and their APEXes; mkgsi.sh). With $LOG/nometal there (adb shell
# touch /data/local/tmp/darwin/nometal), no GPU (-N): CoreAnimation draws on the processors, as before. So too where the
# image was made without darwin-gpud (GSI_GPU=none, gsi/files.list): decided here once, for all that asks below.
gpu="-g /system/bin/darwin-gpud"
nogpu=
[ -e $LOG/nometal ] && nogpu=1
if [ ! -x /system/bin/darwin-gpud ]; then
	nogpu=1
	echo "start.sh: this image has no darwin-gpud: CoreAnimation on the processors" >> $LOG/start.log
fi
# Its Vulkan driver: the phone's own, or where that is below metal2vulkan's floor (an Adreno 740's of Android 13),
# Mesa's Turnip from /system/lib64/ (mkgsi.sh). $LOG/gpu-turnip takes Turnip first, $LOG/gpu-vendor the phone's own
# alone. reims-vgpu's warnings, each kind once, go to the console with darwin-launcher's: the driver taken and why, what
# it lacks.
export REIMS_VGPU_LOG=warn
if [ -e $LOG/gpu-turnip ]; then
	export REIMS_VGPU_RT_DRIVER=shipped
	echo "start.sh: the GPU's driver: Turnip first ($LOG/gpu-turnip)" >> $LOG/start.log
elif [ -e $LOG/gpu-vendor ]; then
	export REIMS_VGPU_RT_DRIVER=system
	echo "start.sh: the GPU's driver: the phone's own ($LOG/gpu-vendor)" >> $LOG/start.log
fi
# The vibration motor: darwin-hapticd plays Darwin's haptics on the phone's (Android's vibrator HAL, or what the HAL drives),
# from /system/bin/ too (the system's libbinder_ndk).
haptic="-v /system/bin/darwin-hapticd"
# The panel: a layer of SurfaceFlinger's first (darwin-launcher -F auto), the vendor's composer kept running -- the camera's HAL waits
# for its services (Qualcomm's CamX for vendor.display.config when a camera closes), and where the GPU is kgsl's the
# frames are shown from Android's buffer with no copy, as fast as from DRM's plane (doc/gsi/gsi-internals.md, "The
# display"). $LOG/display-drm: DRM's panel first, as before (darwin-launcher stops the composer then).
display="-F auto"
[ -e $LOG/display-drm ] && display=
# The sound: darwin-audiod plays what Darwin plays and records what it listens to through Android's AAudio, which is the
# audio server and the vendor's audio HAL under it (/system/bin/ too: the system's libaaudio).
audio="-a /system/bin/darwin-audiod"
# The cameras: darwin-camerad runs Android's through its camera NDK (the camera server and the vendor's HAL) and gives
# the kernel their pictures (/system/bin/ too).
camera="-k /system/bin/darwin-camerad"
# The GNSS receiver: darwin-gnssd drives Android's GNSS HAL (Java, run with app_process: /system/framework/).
gnss="-p /system/framework/darwin-gnssd.dex"
# The sensors: darwin-sensord reads Android's Sensors HAL (for now the light, for the automatic brightness).
sensors="-x /system/framework/darwin-sensord.dex"
# Bluetooth: darwin-btd initialises Android's Bluetooth HAL and carries HCI's packets between it and bluetoothd.
bt="-b /system/framework/darwin-btd.dex"
# (boot-arg sensors=1: Darwin's side makes its HID services of the motion sensors -- CoreMotion, the orientation, the
# compass, the proximity -- from what the kernel has; under the GSI that is darwin-sensord's, and no hub of the kernel's
# own is looked for)
sensors_arg=sensors=1
# The Wi-Fi: darwin-wifid brings the radio up through the vendor's Wi-Fi HAL and joins what Darwin asks through the vendor's
# wpa_supplicant (/system/bin/ too: the HAL is a binder service). A network in $LOG/wifi-network (its name, then its
# passphrase, a line each) is joined by itself whenever the radio is on. adb's shell cannot write there: one it wrote
# into /data/local/tmp/darwin-wifi.txt is moved there, readable by root alone
# (adb shell 'printf "%s\n%s\n" NAME PASSPHRASE > /data/local/tmp/darwin-wifi.txt').
wifi="-w /system/bin/darwin-wifid"
if [ -s /data/local/tmp/darwin-wifi.txt ]; then
	mv -f /data/local/tmp/darwin-wifi.txt $LOG/wifi-network
	chown 0:0 $LOG/wifi-network
	echo "start.sh: a network to join was given" >> $LOG/start.log
fi
chmod 0600 $LOG/wifi-network 2> /dev/null
[ -f $LOG/wifi-network ] && export DARWIN_WIFI_NETWORK=$LOG/wifi-network
# iOS itself: in the image, or, where the image was made without it (GSI_IOS=phone, doc/gsi/setup.md), in this /data, put
# there by darwin-installer from Apple's own server the first time -- before the data volume below takes the room that is left.
# It shows on the panel what it does, and what an installation cut short had is kept. (A volume and an identity made on a
# computer and put there over adb are as good.)
IOS=$H
if [ ! -s $H/system.apfs ]; then
	IOS=/data/darwin/ios
	mkdir -p $IOS
	chown 0:0 /data/darwin $IOS
	chmod 0700 /data/darwin $IOS
	while [ ! -s $IOS/system.apfs ] || [ ! -s $IOS/identity.idnt ]; do
		[ -f $LOG/install.log ] && mv -f $LOG/install.log $LOG/install.1.log
		$H/darwin-installer $H $IOS $LOG/wifi-network > $LOG/install.log 2>&1
		status=$?
		echo "start.sh: darwin-installer exited with $status" >> $LOG/start.log
		case $status in
		0) [ -f $LOG/wifi-network ] && export DARWIN_WIFI_NETWORK=$LOG/wifi-network ;;
		2) setprop sys.powerctl shutdown; exit 0 ;;
		*) sleep 5 ;;
		esac
	done
fi
# /private/var kept from one boot to the next, as on Darwin's phones (var_apfs=1, userland/init/init.c): an APFS volume the
# kernel writes itself (bsd/miscfs/apfs/apfs_rw.c: committed a second after a change, at every fsync and at a shutdown), here in
# a file of this /data that darwin-launcher gives it as /dev/ufs_darwin_var, the name init looks for (-D
# var:ufs_darwin_var=, gsi/drivers/gsi_disk.c). The first boot finds no container in the file and writes the empty one
# the small image carries (etc/var-apfs.tmpl, made by mkroot.sh at VAR_MB too); from then on iOS's data stays -- the
# keychain among it, as the phones' volume keeps it, so the file is root's alone. In memory instead, empty at every
# boot, every boot a first one (the lock screen after minutes, not after one), when /data has not the room for VAR_MB
# and VAR_ROOM_MB besides, or with $LOG/var-in-memory there (adb shell touch /data/local/tmp/darwin/var-in-memory).
# $LOG/var-anew has the next boot begin it anew (adb's shell is not root here and cannot remove the file).
# The file is as big as the room this /data has -- DSU's userdata, "Userdata size" in DSU Sideloader, dsuput -u --
# but VAR_KEEP_MB for the GSI's own, VAR_MB at least, and the kernel grows the container in it to the file as it
# mounts it (bsd/miscfs/apfs/apfs_rw.c, rw_grow). Its blocks are had when it is made (fallocate), so that what iOS writes
# has its room on the flash whatever else fills /data; sparse where that is refused. A /data with VAR_GROW_MB more
# room later has the file made bigger at the next start, and the container with it: iOS's data stays.
VAR_FILE=/data/darwin/var.apfs
VAR_MB=3072
VAR_ROOM_MB=256
VAR_KEEP_MB=1024
VAR_GROW_MB=512
var=
var_apfs=
# The data volume's file to $1 MB, its blocks had; $2 the bytes it had (0: it is new), put back when that is refused.
# (The shell's arithmetic is of 32 bits: sizes in MB, bytes only as text, divided by expr.)
var_size() {
	fallocate -l ${1}m $VAR_FILE 2>> $LOG/start.log && return 0
	if [ "$2" = 0 ]; then
		rm -f $VAR_FILE
	else
		truncate -s $2 $VAR_FILE
	fi
	return 1
}
if [ -e $LOG/var-anew ]; then
	rm -f $VAR_FILE $LOG/var-anew
	echo "start.sh: the data volume begun anew ($LOG/var-anew)" >> $LOG/start.log
fi
if [ ! -e $LOG/var-in-memory ]; then
	mkdir -p ${VAR_FILE%/*}
	chown 0:0 ${VAR_FILE%/*}
	chmod 0700 ${VAR_FILE%/*}
	set -- $(df -k /data | tail -1)
	var_free=$((${4:-0} / 1024))
	if [ ! -f $VAR_FILE ]; then
		if [ $var_free -ge $((VAR_MB + VAR_ROOM_MB)) ]; then
			var_mb=$((var_free - VAR_KEEP_MB))
			[ $var_mb -ge $VAR_MB ] || var_mb=$VAR_MB
			if var_size $var_mb 0; then
				echo "start.sh: the data volume's file made, $var_mb MB of the $var_free free" >> $LOG/start.log
			else
				dd if=/dev/zero of=$VAR_FILE bs=1048576 count=0 seek=$VAR_MB 2> /dev/null
				echo "start.sh: the data volume's file made, $VAR_MB MB, sparse (fallocate refused)" >> $LOG/start.log
			fi
		else
			echo "start.sh: /data has $var_free MB free, the data volume wants $VAR_MB and" \
			    "$VAR_ROOM_MB more: /private/var in memory" >> $LOG/start.log
		fi
	else
		# (as big as what it has on the flash and what is free make, VAR_KEEP_MB less)
		var_bytes=$(stat -c %s $VAR_FILE)
		var_have=$(expr $var_bytes / 1048576)
		set -- $(du -k $VAR_FILE)
		var_mb=$((${1:-0} / 1024 + var_free - VAR_KEEP_MB))
		if [ $var_mb -ge $((var_have + VAR_GROW_MB)) ]; then
			if var_size $var_mb $var_bytes; then
				echo "start.sh: the data volume's file made bigger, $var_have MB to $var_mb" \
				    "(the kernel grows the container in it)" >> $LOG/start.log
			else
				echo "start.sh: the data volume's file not made bigger: $var_mb MB refused" >> $LOG/start.log
			fi
		fi
	fi
	if [ -f $VAR_FILE ]; then
		chown 0:0 $VAR_FILE
		chmod 0600 $VAR_FILE
		var="-D var:ufs_darwin_var=$VAR_FILE"
		var_apfs=var_apfs=1
	fi
fi
# Arcturus Engine (arcturus): Metal's own driver for the phone's Adreno, which darwin-gpud gives the kernel
# through kgsl (gsi/gpud/kgsl.cpp, bsd/dev/gsi/gsi_kgsl.c), Metal's plug-in then Arcturus Engine's and the shaders
# compiled in the processes that draw -- those the small image carries compiled (mkroot.sh's ARCTURUS_SEED) not
# compiled again. Where kgsl has not the chip, or the GPU does not answer gpud's test, reims-vgpu's device as above, by
# itself -- or, from a gpud built without it (GSI_GPU=arcturus), the phone's OpenGL ES for CoreAnimation alone, here and
# wherever this file says reims-vgpu's. On redwood (a Snapdragon 778G), against reims-vgpu's: 24 frames a second while the home screen pages against
# 18, gpud's 2 % of a processor against 161 %, the lock screen 60 s after the start against 81. $LOG/noarcturus there
# (adb shell touch /data/local/tmp/darwin/noarcturus): reims-vgpu's always. Two runs with it in a row that ended in
# under 5 minutes, not by the system's own restart or power-off, and the next ones are reims-vgpu's until
# $LOG/arcturus-failed goes (adb shell rm, as root; or $LOG/arcturus-anew, which the next start takes away with it).
# Every A6XX Adreno is Arcturus Engine's (userland/arcturus/include/arcturus-engine/chip.hpp, Mesa's table): the
# A635 family of redwood's 642L verified, the others experimental -- gpud's log (console.log) says which the phone's
# is. On an experimental one, three hangs of the GPU in a run have gpud make $LOG/arcturus-hangs, and the next runs
# are reims-vgpu's until it goes as $LOG/arcturus-failed does. A chip of no row, or of the A7XX's, is reims-vgpu's.
# $LOG/vulkan there (adb shell touch /data/local/tmp/darwin/vulkan): the same engine through the phone's own Vulkan driver
# instead, whatever its GPU is (gsi/gpud/vulkan.cpp). Nobody has seen it draw on a phone yet, so nothing here takes it by
# itself. Its runs that failed are counted as Arcturus Engine's are.
ARC_FAILS=$LOG/arcturus-failed
ARC_HANGS=$LOG/arcturus-hangs
if [ -e $LOG/arcturus-anew ]; then
	rm -f $ARC_FAILS $ARC_HANGS $LOG/arcturus-anew
	echo "start.sh: Arcturus Engine tried anew ($LOG/arcturus-anew)" >> $LOG/start.log
fi
# (decided again before each run: two that failed in a row, and the next is reims-vgpu's)
gpu_mode() {
	arcturus=1
	unset DARWIN_GPU DARWIN_ARCTURUS_MARK DARWIN_KGSL_UNCOHERENT
	# ($H/arcturus: the image has Arcturus Engine's plug-in, GSI_GPU=arcturus or GSI_ARCTURUS=1; without it Metal would find none for kgsl's GPU)
	if [ -e $LOG/noarcturus ] || [ -n "$nogpu" ] || [ ! -e $H/arcturus ]; then
		arcturus=0
	elif [ "$(cat $ARC_FAILS 2> /dev/null || echo 0)" -ge 2 ]; then
		arcturus=0
		echo "start.sh: Arcturus Engine's last runs failed ($ARC_FAILS): reims-vgpu's device, or OpenGL ES" >> $LOG/start.log
	elif [ -e $ARC_HANGS ]; then
		arcturus=0
		echo "start.sh: the GPU hung under Arcturus Engine on an experimental chip ($ARC_HANGS: $(cat $ARC_HANGS)):" \
		    "reims-vgpu's device, or OpenGL ES" >> $LOG/start.log
	fi
	if [ $arcturus = 1 ]; then
		export DARWIN_GPU=arcturus DARWIN_ARCTURUS_MARK=$ARC_HANGS
		# ($LOG/kgsl-uncoherent: the GPU's memory without I/O coherence, the A610's, on any Adreno: doc/gsi/gsi-internals.md)
		[ -e $LOG/kgsl-uncoherent ] && export DARWIN_KGSL_UNCOHERENT=1
		vulkan=
		if [ -e $LOG/vulkan ] && ! grep -q '^vulkan' $H/arcturus; then
			echo "start.sh: $LOG/vulkan: this image's engine was built without Vulkan (RUST=1)" >> $LOG/start.log
		elif [ -e $LOG/vulkan ]; then
			vulkan=1
			export DARWIN_GPU=vulkan DARWIN_VULKAN_PIPELINES=$LOG/vulkan-pipelines
			unset DARWIN_ARCTURUS_MARK
		fi
		[ -n "$vulkan" ] && echo "start.sh: the GPU: Arcturus Engine through the phone's Vulkan driver ($LOG/vulkan)" >> $LOG/start.log
		[ -n "$vulkan" ] || echo "start.sh: the GPU: Arcturus Engine through kgsl, where kgsl has it and gpud's table the chip (the A635 family:" \
		    "console.log's \"kgsl: chip\"; $LOG/noarcturus: reims-vgpu's)" >> $LOG/start.log
	fi
}
# (cameracaptured shown the device too: Arcturus Engine shows it only to the processes it names, and without Metal the
# camera's capture graph throws "Output can't be nil" -- its video filter thumbnails' pipeline -- and the daemon aborts)
metal="metal=1 metal_procs=cameracaptured"
[ -n "$nogpu" ] && gpu=-N metal=
# The phone's heat: darwin-launcher stops the vendor's thermal daemon (redwood's held the big cores to 1651 and 1862 of 2400 MHz with
# the board at 41-44 C) and holds the cores back by the SoC's own sensors from 70 C, as Darwin on a phone of its own
# (gsi/host/thermal.c; doc/gsi/gsi-internals.md, "Heat"), giving it all back when it ends. $LOG/thermal-android
# there
# (adb shell touch /data/local/tmp/darwin/thermal-android): Android's, as before.
while :; do
	[ -f $LOG/console.log ] && mv -f $LOG/console.log $LOG/console.1.log
	gpu_mode
	thermal=
	[ -e $LOG/thermal-android ] && thermal=thermal=0
	# (more of the kernel's arguments, read before each run, for a test: as root, adb shell
	# 'echo wallpaper_raster=0 > /data/local/tmp/darwin/bootargs'; rm it for none)
	extra=$(cat $LOG/bootargs 2> /dev/null)
	began=$(cut -d. -f1 /proc/uptime)
	$H/darwin-launcher -c $cpus $display $gpu $haptic $audio $camera $gnss $sensors $bt $wifi -I $IOS/identity.idnt -r $H/flashboot.apfs -R $H/root26-ios.apfs -d system=$IOS/system.apfs \
	    $var $H/kernel.gsi debug=0xa -v root_apfs=gsi_system launchd_unsecure_cache=1 $sensors_arg $metal $var_apfs $thermal \
	    $extra > $LOG/console.log 2>&1
	status=$?
	echo "start.sh: darwin-launcher exited with $status" >> $LOG/console.log
	# (Arcturus Engine's runs that failed early, one after the other: a run that lasted or ended as the system ended it
	# clears the count)
	if [ $arcturus = 1 ]; then
		up=$(($(cut -d. -f1 /proc/uptime) - began))
		if [ $status != 0 ] && [ $status != 82 ] && [ $up -lt 300 ]; then
			echo $(($(cat $ARC_FAILS 2> /dev/null || echo 0) + 1)) > $ARC_FAILS
			echo "start.sh: a run with Arcturus Engine ended with $status after $up s" >> $LOG/start.log
		else
			rm -f $ARC_FAILS
		fi
	fi
	case $status in
	0) setprop sys.powerctl shutdown; exit 0 ;;
	82) ;;
	*) sleep 5 ;;
	esac
done
