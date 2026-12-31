#!/usr/bin/env bash
# The small image (/darwin) for an iOS 26/27 boot towards SpringBoard, and the launchd jobs.
#
# The image is made here from the first generation's sources (userland/darwin/userland/env.sh: US): its init and stage0,
# our arm64e libraries (inj26.sh, in $OBJ), the template of /private/var (userland/darwin/tools/unpack.sh's var.skel)
# and the phone's own firmware (firmware/BOARD/fw/, never published). The jobs are made from iOS's own
# plists (US/mkjobs.py: the named jobs as they are, every other job with Mach services on demand only) into
# $IOS/jobs26, for the system image (LAUNCHDAEMONS=$IOS/jobs26 mkimage26.py): iOS 26's launchd takes a job
# for a system service only when its plist is on the system volume.
# Writes $IOS/root26-darwin.apfs, $IOS/jobs26, $OBJ/stage0 (the system image's /sbin/launchd) and $IOS/flashboot.apfs
# (the RAM part of a boot whose system image is on the flash).
# JOBS="label ..." replaces the named jobs; OSLOG as for mkjobs.py; RC_JOBS=FILE: what com.darwin.demo runs.
# SHARE=1: an image that is going to somebody else, without the Wi-Fi network and this machine's ssh keys.
# (pipefail: mkapfs.py's output goes through tail, which would otherwise hide a failed image)
set -eo pipefail
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
# shellcheck source=../../../tools/compat.sh
source "$RN/../../tools/compat.sh"
T=$IOS/root26-darwin-tree
JOBS=${JOBS-"
	com.apple.notifyd com.apple.cfprefsd.xpc.daemon com.apple.cfprefsd.xpc.daemon.system com.apple.logd
	com.apple.syslogd com.apple.distnoted.xpc.daemon com.apple.diagnosticd com.apple.fseventsd
	com.apple.containermanagerd com.apple.containermanagerd.system com.apple.runningboardd
	com.apple.backboardd com.apple.mobile.usermanagerd com.apple.mobilegestalt.xpc com.apple.lsd
	com.apple.powerd com.apple.analyticsd com.apple.logd_helper
	com.apple.iconservices.iconservicesagent com.apple.pluginkit.pkd
	com.apple.SpringBoard
	com.apple.wifid
	com.apple.mobile.lockdown
"}
# (wifid: iOS's Wi-Fi daemon, which Settings shows Wi-Fi through; the kernel answers its Apple80211 requests,
# bsd/dev/board/apple80211.c. Where there is no radio it starts, finds none and waits.)
# (lockdownd: the keeper of the device's name -- Settings > General > About's name is set through it, it writes the
# system configuration's ComputerName, which bluetoothd follows and names its radio by; it has no Mach service, only
# its sockets, so it is named here rather than left to mkjobs.py --rest. devname_test sets and reads the name.)
[ -f "$OBJ/libdarwin.dylib" ] || { echo "root26-darwin.sh: no libraries in $OBJ: userland/darwin/userland/inj26.sh first" >&2; exit 1; }
[ -s "$IOS/var.skel" ] || { echo "root26-darwin.sh: no $IOS/var.skel: userland/darwin/tools/unpack.sh makes it" >&2; exit 1; }

# --- our programs ------------------------------------------------------------------------------------
# process 1 and the job runner (init), and the system image's /sbin/launchd (stage0, which mounts this
# image on /darwin and starts init): static, without libc or dyld (libmini)
CC="xnu-clang -arch arm64 -Os -static -nostdlib -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wextra"
LD="-Wl,-e,_start -Wl,-pagezero_size,0x100000000"
$CC -I"$RN/../../userland/libmini" -c "$RN/../../userland/libmini/mini.c" -o "$OBJ/mini.o"
$CC -c "$RN/../../userland/libmini/start.S" -o "$OBJ/start.o"
RUSTC_BIN=${RUSTC:-$(command -v rustc || true)}
CARGO_BIN=${CARGO:-$(command -v cargo || true)}
if [ -z "$RUSTC_BIN" ] && [ -x "$RN/../../../../rust/bin/rustc" ]; then
	RUSTC_BIN=$RN/../../../../rust/bin/rustc
	CARGO_BIN=$RN/../../../../rust/bin/cargo
elif [ -z "$RUSTC_BIN" ] && [ -x "$RN/../../../../../rust/bin/rustc" ]; then
	RUSTC_BIN=$RN/../../../../../rust/bin/rustc
	CARGO_BIN=$RN/../../../../../rust/bin/cargo
fi
RUST_VENDOR=""
if [ -n "$RUSTC_BIN" ]; then
	RUST_VENDOR=$("$RUSTC_BIN" --print sysroot)/lib/rustlib/src/rust/library/vendor
fi
VARSTORE_RUST_FLAGS="" VARSTORE_RUST_LIB=""
TOBENCH_RUST_FLAGS="" TOBENCH_RUST_LIB=""
NETCTL_RUST_FLAGS="" NETCTL_RUST_LIB=""
if [ -n "$CARGO_BIN" ] && [ -d "$RUST_VENDOR" ] && [ -f "$RN/../../../rust/Cargo.toml" ]; then
	IPHONEOS_DEPLOYMENT_TARGET=16.0 PATH="$(dirname "$CARGO_BIN"):$PATH" RUSTC="$RUSTC_BIN" \
		"$CARGO_BIN" build --offline --release --no-default-features \
		--manifest-path "$RN/../../../rust/Cargo.toml" --target-dir "$OBJ/rust" \
		--target aarch64-apple-ios -Z build-std=core \
		--config 'source.crates-io.replace-with="rust-src"' --config "source.rust-src.directory=\"$RUST_VENDOR\"" \
		-p hakios-varstore -p hakios-tobench
	VARSTORE_RUST_FLAGS="-DHAKIOS_RUST"
	VARSTORE_RUST_LIB="$OBJ/rust/aarch64-apple-ios/release/libhakios_varstore.a"
	TOBENCH_RUST_FLAGS="-DHAKIOS_RUST"
	TOBENCH_RUST_LIB="$OBJ/rust/aarch64-apple-ios/release/libhakios_tobench.a"
	RUST_NET_TARGET=arm64e-apple-ios
	[ "${DARWIN_LLD:-0}" = 1 ] && RUST_NET_TARGET=aarch64-apple-ios
	IPHONEOS_DEPLOYMENT_TARGET=16.0 PATH="$(dirname "$CARGO_BIN"):$PATH" RUSTC="$RUSTC_BIN" \
		"$CARGO_BIN" build --offline --release \
		--manifest-path "$RN/../../../rust/Cargo.toml" --target-dir "$OBJ/rust" \
		--target "$RUST_NET_TARGET" -Z build-std=core,alloc,std,panic_abort \
		--config 'source.crates-io.replace-with="rust-src"' --config "source.rust-src.directory=\"$RUST_VENDOR\"" \
		-p hakios-netctl
	NETCTL_RUST_FLAGS="-DHAKIOS_RUST"
	NETCTL_RUST_LIB="$OBJ/rust/$RUST_NET_TARGET/release/libhakios_netctl.a"
fi
for prog in init stage0 child var_store to_bench; do
	EXTRA_FLAGS="" EXTRA_LIBS=""
	if [ "$prog" = var_store ]; then
		EXTRA_FLAGS="$VARSTORE_RUST_FLAGS"
		EXTRA_LIBS="$VARSTORE_RUST_LIB"
	elif [ "$prog" = to_bench ]; then
		EXTRA_FLAGS="$TOBENCH_RUST_FLAGS"
		EXTRA_LIBS="$TOBENCH_RUST_LIB"
	fi
	$CC -I"$RN/../../userland/libmini" $EXTRA_FLAGS $LD -o "$OBJ/$prog" "$RN/../../userland/init/$prog.c" $EXTRA_LIBS "$OBJ/mini.o" "$OBJ/start.o"
done
# what the default job list asks the network (net_test waitaddr), as the libraries are: arm64e, pacstrip
$DYN $NETCTL_RUST_FLAGS -fobjc-arc -framework Foundation -framework SystemConfiguration -framework Network -o "$OBJ/net_test" "$US/src/net_test.m" $NETCTL_RUST_LIB
pac_strip "$OBJ/net_test"
# touches, buttons and notifications for job lists (RC_JOBS=...; usage in its source): a swipe up unlocks, as a finger does
$DYN -o "$OBJ/rwtouch" "$US/src/rwtouch.c"
pac_strip "$OBJ/rwtouch"
# the read-write APFS volume tried through the system calls against a model (userland/src/apfsrw_test.c)
$DYN -o "$OBJ/apfsrw_test" "$US/src/apfsrw_test.c"
pac_strip "$OBJ/apfsrw_test"
# DarwinMali as a program sees it, where the phone's GPU is a Mali (DARWIN_GPU=mali): buffers, a surface, the program's own
# pages, the round trip (userland/src/mali_test.c; "mali_test now" from a shell, or boot-arg gsi_mali_usertest=1 and a job)
$DYN -Wno-four-char-constants -framework CoreFoundation -framework IOKit -framework IOSurface -o "$OBJ/mali_test" \
	"$US/src/mali_test.c"
pac_strip "$OBJ/mali_test"
# XTRA, Qualcomm's predicted orbits, fetched for the modem's GNSS receiver and given to the kernel (userland/darwin/userland/xtra_fetch.m)
$DYN -fobjc-arc -framework Foundation -o "$OBJ/xtra_fetch" "$RN/userland/xtra_fetch.m"
pac_strip "$OBJ/xtra_fetch"
# the system's sleep from a shell (userland/darwin/userland/pm_test.c: what keeps it awake, sleep now, a wake asked for)
$DYN -Wall -Wextra -framework CoreFoundation -framework IOKit -o "$OBJ/pm_test" "$RN/userland/pm_test.c"
pac_strip "$OBJ/pm_test"
# a core's clock, timer reads, load latency by working-set size, copy bandwidth, objc_msgSend (userland/darwin/userland/cpu_test.c)
$DYN -lobjc -o "$OBJ/cpu_test" "$RN/userland/cpu_test.c"
pac_strip "$OBJ/cpu_test"
# the flashlight as an application reaches it, through AVFlashlight (rc.jobs.torch; userland/darwin/userland/torch_test.c)
$DYN -framework CoreFoundation -lobjc -o "$OBJ/torch_test" "$RN/userland/torch_test.c"
pac_strip "$OBJ/torch_test"
# the microphone as an application records from it, through AVAudioRecorder (userland/components/audio/record_test.c: SECONDS; no
# sound is played), with the entitlement TCC asks of a recorder
$DYN -framework CoreFoundation -framework Foundation -framework AVFAudio -lobjc -o "$OBJ/record_test" "$RN/../../userland/components/audio/record_test.c"
pac_strip "$OBJ/record_test"
"$LDID" -S"$RN/../../userland/components/audio/record_test.entitlements" "$OBJ/record_test"
# the device's name as Settings > General > About sets it, through lockdownd, and read back from its keepers
# (userland/darwin/userland/devname_test.c: devname_test [NAME]), with the entitlements lockdownd asks of a client that sets it and
# configd of one that reads it
$DYN -framework CoreFoundation -framework SystemConfiguration -o "$OBJ/devname_test" "$RN/userland/devname_test.c"
pac_strip "$OBJ/devname_test"
"$LDID" -S"$RN/userland/devname_test.entitlements" "$OBJ/devname_test"
# Bluetooth LE as an application reaches it, through CoreBluetooth (userland/darwin/userland/blue_test.m: blue_test adv | scan |
# connect UUID), with the entitlement TCC asks of it
$DYN -fobjc-arc -framework Foundation -framework CoreBluetooth -o "$OBJ/blue_test" "$RN/userland/blue_test.m"
pac_strip "$OBJ/blue_test"
"$LDID" -S"$RN/userland/blue_test.entitlements" "$OBJ/blue_test"
# the system's log as it is written (userland/darwin/userland/oslog/oslog.m: oslog [PREDICATE]; oslog --boot, a line of rc.jobs, with
# boot-arg oslog=NAME,...): XPC services and extensions are heard only this way, their stderr goes nowhere
$DYN -fobjc-arc -framework Foundation -o "$OBJ/oslog" "$RN/userland/oslog/oslog.m"
pac_strip "$OBJ/oslog"
"$LDID" -S"$RN/userland/oslog/oslog.entitlements" "$OBJ/oslog"

# --- the tree ----------------------------------------------------------------------------------------
rm -rf "$T"
mkdir -p "$T/sbin" "$T/bin" "$T/etc" "$T/lib" "$T/share" "$T/LaunchDaemons"
mkdir -p "$T/dev" "$T/mnt"         # (it is the first root where the system is on the phone's storage: boot-arg root_apfs)
cp "$OBJ/init" "$T/sbin/init"
cp "$OBJ/child" "$T/bin/child"           # (init execs it and collects its exit status: one of its checks)
# /private/var between boots (userland/init/var_store.c): init unpacks the last one with boot-arg var_store=1, and the
# job list's first line saves it when the run ends (ufs_write=1 lets it write darwin past the system's volumes)
cp "$OBJ/var_store" "$T/bin/var_store"
# files for the bench through /dev/darwin-out, boot-arg out_mb=N (userland/init/to_bench.c; "bench out" on the host)
cp "$OBJ/to_bench" "$T/bin/to_bench"
cp "$OBJ/net_test" "$T/bin/net_test"
cp "$OBJ/devname_test" "$T/bin/devname_test"
cp "$OBJ/oslog" "$T/bin/oslog"
cp "$OBJ/blue_test" "$T/bin/blue_test"
# EXTRA_BIN="FILE ...": more programs of ours for a job list (a probe), into /darwin/bin, through pacstrip as the others
for f in ${EXTRA_BIN:-}; do
	pac_strip "$f" "$T/bin/$(basename "$f")"
	chmod 755 "$T/bin/$(basename "$f")"
done
cp "$OBJ/rwtouch" "$T/bin/rwtouch"
cp "$OBJ/cpu_test" "$T/bin/cpu_test"
cp "$OBJ/apfsrw_test" "$T/bin/apfsrw_test"
"$LDID" -S "$T/bin/apfsrw_test"
cp "$OBJ/mali_test" "$T/bin/mali_test"
"$LDID" -S "$T/bin/mali_test"
cp "$OBJ/torch_test" "$T/bin/torch_test"
cp "$OBJ/xtra_fetch" "$T/bin/xtra_fetch"
cp "$OBJ/pm_test" "$T/bin/pm_test"
"$LDID" -S "$T/bin/pm_test"
cp "$OBJ/record_test" "$T/bin/record_test"
if [ -f "$OBJ/darwin-anisetted" ]; then
	cp "$OBJ/darwin-anisetted" "$T/bin/darwin-anisetted"
	chmod 755 "$T/bin/darwin-anisetted"
	cp "$IOS_REPO/userland/components/apple-id/authstore/org.hackios.anisetted.plist" \
		"$T/LaunchDaemons/org.hackios.anisetted.plist"
fi
# the SSH server and its shell, when userland/darwin/userland/ssh.sh has built them (rc.jobs.ssh starts the server); the keys of
# this machine's ../ssh/ with them, unless SHARE=1 (an image for somebody else: no host key of ours in it). dropbear
# refuses keys whose file or directory anyone but their owner may write: 600 and 700
for p in dropbear scp sh; do
	[ -f "$OBJ/$p" ] && cp "$OBJ/$p" "$T/bin/$p"
done
if [ -z "$SHARE" ] && [ -d "$OBJ/ssh-keys" ] && [ -f "$T/bin/dropbear" ]; then
	mkdir -p "$T/etc/ssh"
	cp "$OBJ/ssh-keys/authorized_keys" "$OBJ/ssh-keys/dropbear_ed25519_host_key" "$T/etc/ssh/"
	chmod 700 "$T/etc/ssh"
	chmod 600 "$T/etc/ssh/"*
	echo "  ssh: the server, its shell and this machine's keys"
fi
# Metal's compiled stages from an earlier boot (userland/darwin/tools/metal-cache-pull.sh takes them off a running phone into
# $OBJ/metal-cache-seed): /private/var starts empty at every boot here, and without them every pipeline and every
# specialisation of CoreAnimation's uber shader is compiled again the first time a frame needs it, mid-gesture. The
# plug-in looks in /darwin/share/darwin-metal-cache after its own cache (DarwinMetalCA.m: HM_CACHE_SEED); a stage of
# another build of the compiler is never taken (its name has the build in it), only room.
SEED=${GPU_CACHE_SEED:-${ARCTURUS_CACHE_SEED:-${METAL_CACHE_SEED:-$OBJ/metal-cache-seed}}}
if [ -d "$SEED" ] && { [ -n "$(ls "$SEED"/*.stage 2> /dev/null)" ] || [ -n "$(ls "$SEED"/*.kernel 2> /dev/null)" ]; }; then
	if [ -n "${GPU_PLUGIN:-}" ] && [ -f "$GPU_PLUGIN" ]; then
		mkdir -p "$T/share/gpu-cache"
		cp "$SEED"/*.stage "$T/share/gpu-cache/" 2> /dev/null || true
		cp "$SEED"/*.kernel "$T/share/gpu-cache/" 2> /dev/null || true
		echo "  GPU: $(ls "$SEED"/*.stage "$SEED"/*.kernel 2>/dev/null | wc -l) compiled cache entries from an earlier boot ($(du -sh "$SEED" | cut -f1))"
	else
		mkdir -p "$T/share/arcturus-engine-cache"
		cp "$SEED"/*.stage "$T/share/arcturus-engine-cache/" 2> /dev/null || true
		cp "$SEED"/*.kernel "$T/share/arcturus-engine-cache/" 2> /dev/null || true
		echo "  Arcturus: $(ls "$SEED"/*.stage "$SEED"/*.kernel 2>/dev/null | wc -l) compiled cache entries from an earlier boot ($(du -sh "$SEED" | cut -f1))"
	fi
fi
cp "$OBJ"/*.dylib "$T/lib/"
# (the test tweak's filter beside it: a scenario copies both into /var/jb/usr/lib/TweakInject, userland/components/tweaks/tweak_test.c)
cp "$RN/../../userland/components/tweaks/tweak_test.plist" "$T/lib/darwin-tweaktest.plist"
cp "$US/rc.launchd" "$T/etc/rc"
# /etc/hosts: pin the App Store catalog hosts to their IPv4. amp-api is served ONLY by Fastly (146.75.x);
# the device, offered the IPv6 h3 edge first, sends a SYN that never comes back and the Today feed stays
# empty (task status 0). Forcing the IPv4 A record here skips the IPv6/HTTPS-record path so the device
# connects over plain TCP/HTTP2, the way the host reaches it. is*-ssl (image CDN) is Apple's own 17.253.x.
cat > "$T/etc/hosts" <<'HOSTS'
127.0.0.1	localhost
255.255.255.255	broadcasthost
::1		localhost
146.75.119.6	amp-api.apps.apple.com
146.75.119.6	amp-api-edge.apps.apple.com
146.75.119.6	amp-api-search-edge.apps.apple.com
17.253.39.131	is1-ssl.mzstatic.com
17.253.39.131	is2-ssl.mzstatic.com
17.253.39.133	is3-ssl.mzstatic.com
17.253.39.134	is4-ssl.mzstatic.com
17.253.39.131	is5-ssl.mzstatic.com
HOSTS
# (init reads it back and looks for "Darwin" at its start: one of its checks)
python3 -c "import plistlib, sys; m = plistlib.load(open(sys.argv[1], 'rb')); print('Darwin with iOS', m['ProductVersion'], m['ProductBuildVersion'], 'user space, Darwin')" \
	"$IOS/BuildManifest.plist" > "$T/etc/motd"
# 300000 bytes, byte i = (i*31 + (i>>8)) & 0xff; init verifies it through read() and mmap()
python3 -c "import sys; sys.stdout.buffer.write(bytes((i*31 + (i>>8)) & 0xff for i in range(300000)))" > "$T/share/pattern.bin"
# the template of /private/var, which init makes at every boot; the time zone's links point at the data the
# system ships (the template's go in a circle until the time zone daemon has run), in this machine's zone
cp "$IOS/var.skel" "$T/etc/var.skel"
# the empty data volume on the flash (var_apfs=1): what init writes into /dev/rufs_darwin_var the first time
# (tools/apfs/mkvarapfs.py: apfsprogs' mkapfs, the blocks it writes; MKAPFS=, or the one on the PATH). Its size is
# darwin's from block 3145728 (bsd/dev/board/storage/ufs.c, UFS_VAR_FIRST) to its end, as the board's storage { } has it; VAR_BLOCKS=
# another. A volume smaller than the stretch works, and Settings shows it as the phone's free space.
MKAPFS=${MKAPFS:-$(command -v mkapfs || echo mkapfs)}
board_dts="$IOS_REPO/userland/boards/${BOARD:-none}/board.dts"
if [ -z "${VAR_BLOCKS:-}" ] && [ -f "$board_dts" ]; then
	first=$(sed -n 's/.*first-lba = <\([0-9]*\)>.*/\1/p' "$board_dts")
	last=$(sed -n 's/.*last-lba = <\([0-9]*\)>.*/\1/p' "$board_dts")
	[ -n "$first" ] && [ -n "$last" ] && VAR_BLOCKS=$((last - first + 1 - 3145728))
fi
VAR_BLOCKS=${VAR_BLOCKS:-2097147}
if [ -x "$MKAPFS" ]; then
	python3 "$IOS_REPO/tools/apfs/mkvarapfs.py" "$T/etc/var-apfs.tmpl" "$VAR_BLOCKS" "$MKAPFS"
else
	echo "root26-darwin.sh: no mkapfs ($MKAPFS): no empty data volume in the image (var_apfs=1 keeps the memory filesystem)" >&2
fi
zone=$(timedatectl show -p Timezone --value 2> /dev/null || readlink /etc/localtime 2> /dev/null | sed 's#.*/zoneinfo/##' || true)
zone=${zone:-UTC}
sed_inplace -e 's|^l\t/usr/share/zoneinfo\t/private/var/db/timezone/zoneinfo$|l\t/usr/share/zoneinfo.default\t/private/var/db/timezone/zoneinfo|' \
	-e "s|^l\t/var/db/timezone/zoneinfo/[^\t]*\t/private/var/db/timezone/localtime\$|l\t/var/db/timezone/zoneinfo/$zone\t/private/var/db/timezone/localtime|" "$T/etc/var.skel"
# ... and our files there (US/var): those under mobile/ are the user mobile's. The setup assistant is marked
# done the way iOS 26's SetupAssistant and SpringBoard read it (with iOS 16.5's file unlocking started
# Setup.app, whose screen the software renderer cannot draw)
cp -r "$US/var" "$T/var"
# SETUP=1 (the default): no purplebuddy state at all, so a new data volume starts with the setup assistant as an
# iPhone does -- with boot-arg setup=1, which lets SpringBoard show it (inject26.c); SETUP=0: marked done, as before
if [ "${SETUP:-1}" = 1 ]; then
	rm -f "$T/var/mobile/Library/Preferences/com.apple.purplebuddy.plist"
else
python3 - "$T/var/mobile/Library/Preferences/com.apple.purplebuddy.plist" <<'PY'
import datetime, plistlib, sys
p = sys.argv[1]
d = plistlib.load(open(p, 'rb'))
d.update(SetupDone=True, SetupFinishedAllSteps=True, SetupVersion=99, ForceNoBuddy=True,
         SetupState='SetupUsingAssistant', SetupLastExit=datetime.datetime(2026, 10, 1))
plistlib.dump(d, open(p, 'wb'), fmt=plistlib.FMT_BINARY)
PY
fi
printf 'd\t755\t0\t0\t/private/var/root/Library/Preferences/ByHost\nd\t755\t501\t501\t/private/var/mobile/Library/Preferences/ByHost\n' >> "$T/etc/var.skel"
(cd "$T/var" && find . -type f | sed 's|^\./||' | sort) | while read -r f; do
	case $f in mobile/*) owner=501 ;; *) owner=0 ;; esac
	printf 'f\t644\t%s\t%s\t/private/var/%s\t/var/%s\n' $owner $owner "$f" "$f"
done >> "$T/etc/var.skel"
printf 'd\t700\t501\t501\t/private/var/mobile/tmp\n' >> "$T/etc/var.skel"
# darwin-metal's cache of compiled stages (DarwinMetalCA.m: HM_CACHE_DIR), written by every process that draws with
# the GPU, kept across boots by var_store. The plug-in's own mkdir fails in the window server, which may not write in
# /private/var/db: without this line its cache went to /var/tmp, empty at every boot, and backboardd compiled its 200
# and more stages anew each time -- most of its processor time in ir3 while the interface moved (darwin_prof=backboardd,
# 25.11: ir3_legalize, merge_sets_interfere, ir3_spill at the top). Root's, open to all and sticky: each user keeps
# its stages in a directory of its own inside it, HM_CACHE_DIR/UID, 0700 (hm_shared_cache_parent)
printf 'd\t1777\t0\t0\t/private/var/db/gpu-cache\n' >> "$T/etc/var.skel"
printf 'd\t1777\t0\t0\t/private/var/db/arcturus-engine-cache\n' >> "$T/etc/var.skel"
printf 'd\t1777\t0\t0\t/private/var/db/darwin-metal-cache\n' >> "$T/etc/var.skel"
# the libraries the kernel inserts (kern.exec_inject, set by init): LIBRARY NAME..., one line each; @apps is
# every application (below)
# (libdarwin-mad: mobileactivationd answers "Activated" (userland/components/apple-id/src/inject_mad.c), so neither SpringBoard
# nor Setup asks for Apple's activation server, which this phone cannot pass; libdarwin-setup: Setup without its Wi-Fi
# pane while the phone has no Wi-Fi, userland/darwin/userland/inject_setup.c)
cat > "$T/etc/inject.conf" <<'CONF'
/darwin/lib/libdarwin.dylib backboardd containermanagerd containermanagerd_system
/darwin/lib/libdarwin-sb.dylib SpringBoard
/darwin/lib/libdarwin-statusbar.dylib @apps
/darwin/lib/libdarwin-tweaks.dylib Preferences
/darwin/lib/libdarwin-app.dylib Sileo
/darwin/lib/libdarwin-setup.dylib Setup
CONF
if [ -f "$T/lib/libdarwin-cellular.dylib" ]; then
	echo "/darwin/lib/libdarwin-cellular.dylib CommCenter SpringBoard Preferences AppStore Setup" >> "$T/etc/inject.conf"
fi
echo "/darwin/lib/libdarwin-mad.dylib mobileactivationd" >> "$T/etc/inject.conf"
# (GSI_IOS=phone's image is the one given to others: without these unless AUTHSTORE=1 asks for them)
if [ "${GSI_IOS:-image}" = phone ]; then AUTHSTORE=${AUTHSTORE:-0}; else AUTHSTORE=${AUTHSTORE:-1}; fi
if [ "$AUTHSTORE" = 1 ]; then
	echo "/darwin/lib/libdarwin-authstore.dylib akd accountsd appleaccountd cdpd cloudd bird cloudphotod photolibraryd ProtectedCloudKeySyncing com.apple.sbd apsd identityservicesd amsengagementd installd installcoordinationd absd passd nehelper Preferences Setup Passwords" >> "$T/etc/inject.conf"
	printf 'd\t700\t0\t0\t/private/var/db/hackios-auth\nd\t700\t0\t0\t/private/var/db/hackios-auth/adi\nd\t700\t0\t0\t/private/var/db/hackios-auth/fp\nd\t755\t0\t0\t/private/var/containers/Bundle/Application\n' >> "$T/etc/var.skel"
fi
# (libdarwin-tweaks: the package manager's tweaks, in Settings, where a tweak's own pane belongs; SpringBoard's
# library opens it by itself. libdarwin-app: what killed Sileo, the prefix's application. As on 16.5.)
# INJECT_MORE="LIBRARY NAME ...": one more line of etc/inject.conf, as it is (a library of $OBJ under /darwin/lib, for a probe)
[ -z "${INJECT_MORE:-}" ] || echo "$INJECT_MORE" >> $T/etc/inject.conf
# LAYERS="NAME ...": these applications write down their layer tree on the notification com.darwin.layers
[ -z "${LAYERS:-}" ] || echo "/darwin/lib/libdarwin-layers.dylib $LAYERS" >> $T/etc/inject.conf
# WAITSTACK_SB=1: libdarwin.dylib in SpringBoard as well, for its thread sampler (boot-arg waitstack=sb, inject.c)
[ -z "${WAITSTACK_SB:-}" ] || echo "/darwin/lib/libdarwin.dylib SpringBoard" >> "$T/etc/inject.conf"
# the phone's own firmware, where it was taken from that phone (firmware/BOARD/fw/: the GPU's, the Wi-Fi
# DSP's, the network to join), uncompressed in the image: the drivers read it where it lies in memory
PLAIN=()
if [ -n "$BOARD" ] && [ -d "$IOS_REPO/firmware/$BOARD/fw" ]; then
	cp -r "$IOS_REPO/firmware/$BOARD/fw" "$T/fw"
	# the network the radio is to join (its name, then its passphrase) is a secret, as userland/userland/build.sh
	# treats it: left out with SHARE=1, and otherwise readable by its owner alone
	rm -f "$T/fw/network"
	if [ -f "$IOS_REPO/firmware/$BOARD/fw/network" ]; then
		if [ -z "${SHARE:-}" ]; then
			install -m 0600 "$IOS_REPO/firmware/$BOARD/fw/network" "$T/fw/network"
		else
			echo "  SHARE=1: fw/network left out"
		fi
	fi
	PLAIN=(--plain fw)
	echo "  firmware of $BOARD: $(find "$T/fw" -type f | wc -l) files"
else
	echo "root26-darwin.sh: no phone's firmware in the image (board: ${BOARD:-none}; firmware/BOARD/fw/): no GPU, no Wi-Fi" >&2
fi
# the audio server's output device (inj26.sh): arm64e, in place of 16.5's arm64 one, which the audio server cannot load;
# the system image links /System/Library/Audio/Plug-Ins/HAL/DarwinAudio.driver to it (mkimage26.py)
mkdir -p "$T/lib/DarwinAudio.driver"
cp "$OBJ/DarwinAudio" "$T/lib/DarwinAudio.driver/DarwinAudio"
cp "$RN/../../userland/components/audio/audio_plugin.plist" "$T/lib/DarwinAudio.driver/Info.plist"
# Arcturus Engine plug-in (userland/darwin/userland/arcturus.sh): installed as /darwin/lib/ArcturusEngine.bundle, with
# DarwinMetal.bundle symlinked to it so flashed system images (/System/Library/Extensions/DarwinMetal.bundle)
# resolve directly to ArcturusEngine.
if [ -n "${GPU_PLUGIN:-}" ] && [ -f "$GPU_PLUGIN" ]; then
	mkdir -p "$T/lib/DarwinMetal.bundle/Gpu.bundle"
	cp "$GPU_PLUGIN" "$T/lib/DarwinMetal.bundle/Gpu.bundle/Gpu"
	chmod 0755 "$T/lib/DarwinMetal.bundle/Gpu.bundle/Gpu"
	cp "${GPU_PLIST:-$IOS_REPO/../hxnu-rel/gpu/metal/Gpu.plist}" "$T/lib/DarwinMetal.bundle/Gpu.bundle/Info.plist"
	echo "  GPU driver: lib/DarwinMetal.bundle/Gpu.bundle"
elif [ -f "$OBJ/ArcturusEngine" ]; then
	mkdir -p "$T/lib/ArcturusEngine.bundle"
	cp "$OBJ/ArcturusEngine" "$T/lib/ArcturusEngine.bundle/ArcturusEngine"
	cp "$IOS_REPO/userland/arcturus/metal/ArcturusEngine.plist" "$T/lib/ArcturusEngine.bundle/Info.plist"
	ln -sfn ArcturusEngine.bundle "$T/lib/DarwinMetal.bundle"
	echo "  Arcturus Engine: lib/ArcturusEngine.bundle (DarwinMetal.bundle -> ArcturusEngine.bundle)"
elif [ -f "$OBJ/DarwinMetal" ]; then
	mkdir -p "$T/lib/DarwinMetal.bundle"
	cp "$OBJ/DarwinMetal" "$T/lib/DarwinMetal.bundle/DarwinMetal"
	cp "$IOS_REPO/userland/arcturus/metal/ArcturusEngine.plist" "$T/lib/DarwinMetal.bundle/Info.plist"
	echo "  the Metal plug-in: lib/DarwinMetal.bundle"
fi

# mkjobs.py looks for the cryptexes beside the root filesystem, as ios165/ has them
S=$IOS/jobsrc
rm -rf "$S"; mkdir -p "$S"
ln -s "$IOS/rootfs" "$S/rootfs"
ln -s "$IOS/cryptex/os" "$S/cryptex"
ln -s "$IOS/cryptex/app" "$S/cryptex-app"

J=$IOS/jobs26
rm -rf "$J"
mkdir -p "$J"
cp "$US/launchd/demo.plist" "$J/"
# iOS 26's launchd, on a normal boot, refuses to start a job whose program is not a platform binary
# ("unexpected exec of non-platform binary: /darwin/sbin/init"); the kernel's AMFI stand-in takes a
# signature marked ad hoc (CodeDirectory flag CS_ADHOC) for one. Our programs are either unsigned or
# signed by ldid -S, which leaves the flags 0: every Mach-O here is signed again with -Cadhoc, keeping the
# entitlements it has.
ENT=$(mktemp)
python3 - "$T" <<'PY' | while read -r f; do
import os, struct, sys
for d, _, names in os.walk(sys.argv[1]):
    for n in names:
        p = os.path.join(d, n)
        if os.path.islink(p) or not os.path.isfile(p):
            continue
        with open(p, 'rb') as f:
            h = f.read(4)
        if len(h) == 4 and struct.unpack('<I', h)[0] == 0xfeedfacf:
            print(p)
PY
	"$LDID" -e "$f" > "$ENT" 2>/dev/null || : > "$ENT"
	if [ -s "$ENT" ]; then "$LDID" -Cadhoc -S"$ENT" "$f"; else "$LDID" -Cadhoc -S "$f"; fi
	echo "  signed ad hoc: ${f#$T/}"
done
rm -f "$ENT"
# The audio server (audiomxd, Darwin 26's) with its output device above: volume, the slider in Control Center and the
# sound of a timer depend on it. bluetoothd stays enabled: without it audiomxd asks for com.apple.bluetooth.xpc
# thousands of times a second.
# shellcheck disable=SC2086  # (JOBS is a list of labels)
# locationd is allowed out of mkjobs.py's DENY: without its job Location Services never start (the toggle in
# Settings does nothing, no app gets a position), and mkimage26 only puts /usr/libexec/locationd (40 MB) in the
# image when a job names it. Its Mach services stay on demand (--rest), so it runs only when an app asks.
MODEM_ALLOW=""
[ "${MODEM:-1}" != 0 ] && MODEM_ALLOW="CommCenter"
(cd "$US" && ALLOW="audio bluetooth locationd $MODEM_ALLOW ${ALLOW:-}" ./mkjobs.py --rest "$S/rootfs" "$J" $JOBS)
for job in "$J"/*audiomxd* "$J"/*bluetoothd* "$J"/*CommCenter*; do
	if [ -e "$job" ]; then echo "  job $(basename "$job")"; fi
done
# backboardd's job keeps com.apple.libEDR.Notification: libdarwin.dylib starts libEDR's server inside backboardd
# (inject.c edr_server_start), as CoreBrightness does on an iPhone and cannot here (it has no display to run).
# Taken out of the job before that server existed: launchd kept the port, queued every request, and CoreAnimation
# waited out libEDR's timeout (about 40 s) holding the lock its display thread needs. Out of the job with no server,
# CoreAnimation asked libEDR for a client again each time it wanted the display's EDR state, 44 times a second.
# Jobs that cost the phone more than they give it: ScreenTimeAgent (Screen Time) keeps a core busy all the
# time on Darwin 27 here (ustacks=top: ~90 % of a core, touched or not) while the window server draws in
# software. Without the job its Mach services are unknown and their clients fail at once.
# PerfPowerServices is refused by the kernel (its busy loop does not work here). Do not leave its
# Mach services advertised: PLClientLogger's synchronous permission request otherwise waits forever.
# (airplayd stays: it died as it started for want of its audio plug-in, AirPlayHalogen.driver, which the system
# image now has (select-system.py AUDIO); without the job audiomxd looked its service up in a loop, a core and a
# half of audiomxd and launchd busy for nothing whenever anything looked for AirPlay routes.)
for job in com.apple.ScreenTimeAgent com.apple.PerfPowerServices; do
	rm -f "$J/$job.plist" && echo "  no job $job"
done
# The last migration: the first generation's var/ says 20F66 (16.5), so iOS 26 took itself for just updated
# and ran DataMigrator, a progress bar on the screen in place of the lock screen. It is this build's own.
#
# MIGRATION_FROM=BUILD writes that build instead, which makes the system think it has just been updated
# FROM it and run the migration once. That is not a cosmetic difference: the account types this phone has
# none of -- ZACCOUNTTYPE is empty on every boot, so no client is ever authorized for the iTunes type, so
# AMS has no account, so the App Store never leaves its first launch phase -- are made by accountsd's own
# ACDDatabaseInitializer, and nothing ever asks it for them here (measured: its
# updateDefaultContentIfNecessary: is never entered). A migration is what asks.
python3 - "$T/var/mobile/Library/Preferences/com.apple.migration.plist" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" "${MIGRATION_FROM:-}" <<'PY'
import plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
last = sys.argv[3] if len(sys.argv) > 3 and sys.argv[3] else build
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'LastSystemVersion': last, 'DMLastMigrationResults': {'success': True, 'buildVersion': last}}, f,
                  fmt=plistlib.FMT_BINARY)
PY
# Messages' banners: IMDPersistence posts no notification for a message while it believes a migration is under way,
# which it decides by kIMDPersistenceLastBuild in com.apple.imdsmsrecordstore against this build. Messages' own
# migration plug-in writes it after an install or an update, and none runs here, so this image's build is written
# for it. The domain is read for the current host: mobile's Preferences, and ByHost under the empty host id Darwin 26
# gives (as com.apple.migration is in userland/userland/build.sh), both written. After the idea of the OnePlus Nord 2
# port's 0277y (frxncyyy/ios-denniz), which found the check on its phone; not yet seen on ours.
python3 - "$T/var/mobile/Library/Preferences" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'PY'
import os, plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
os.makedirs(os.path.join(sys.argv[1], 'ByHost'), exist_ok=True)
for name in ('com.apple.imdsmsrecordstore.plist', 'ByHost/com.apple.imdsmsrecordstore..plist'):
    with open(os.path.join(sys.argv[1], name), 'wb') as f:
        plistlib.dump({'kIMDPersistenceLastBuild': build}, f, fmt=plistlib.FMT_BINARY)
print('root26-darwin.sh: Messages told its last build is ' + build)
PY
# (the walk that fills var.skel was earlier in this script: listed by hand)
for name in com.apple.imdsmsrecordstore.plist ByHost/com.apple.imdsmsrecordstore..plist; do
	rel=mobile/Library/Preferences/$name
	printf 'f\t600\t501\t501\t/private/var/%s\t/var/%s\n' "$rel" "$rel"
done >> "$T/etc/var.skel"
# APPSTORED_NO_MIGRATION=1: appstored says "[Migrate] [Daemon] Migrations needed" at every launch and
# then "Attempting to load bag"; two of its own Swift jobs then deadlock on one of its own unfair locks
# (measured: two threads in __os_unfair_lock_lock_slow whose frames land inside appstored itself), and
# the App Store's requests to it are cancelled one after another. Its own binary holds the other
# branch -- "[Daemon] No migration required for build: %{public}@" -- and what it compares against is
# LastOSBuildVersion in its preferences. Writing this build there is what takes that branch.
if [ -n "${APPSTORED_NO_MIGRATION:-}" ]; then
	python3 - "$T/var/mobile/Library/Preferences/com.apple.appstored.plist" \
	    "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'APPSTORED_PY'
import plistlib, sys
build = plistlib.load(open(sys.argv[2], 'rb'))['ProductBuildVersion']
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'LastOSBuildVersion': build}, f, fmt=plistlib.FMT_BINARY)
print('root26-darwin.sh: appstored is told it has already migrated for build ' + build)
APPSTORED_PY
	# the walk that fills var.skel happens earlier in this script, so this one is listed by hand
	printf 'f\t644\t501\t501\t/private/var/mobile/Library/Preferences/com.apple.appstored.plist\t/var/mobile/Library/Preferences/com.apple.appstored.plist\n' >> $T/etc/var.skel
fi

# The persona manifest. usermanagerd reads /private/var/keybags/persona.kb as it starts and aborts without
# it ("Daemon failed to load persona manifest."), and every daemon that asks it for the user's personas
# waits (runningboardd, so backboardd and SpringBoard). On an iPhone the file is left by the restore; this
# /private/var is new every boot. An empty manifest of the version Darwin 26 writes (1: a dictionary with
# UsePersonaManifestVersion, UsePersonaGenerationID and UserPersonaDictionary) has usermanagerd take its
# own way for a user without personas: "creating new set of default personas", in the kernel as well.
mkdir -p $T/var/keybags
python3 - "$T/var/keybags/persona.kb" <<'PY'
import plistlib, sys
manifest = {'UsePersonaManifestVersion': 1, 'UsePersonaGenerationID': 1, 'UserPersonaDictionary': {}}
with open(sys.argv[1], 'wb') as f:
    plistlib.dump(manifest, f, fmt=plistlib.FMT_BINARY)
PY
printf 'd\t700\t0\t0\t/private/var/keybags\nf\t600\t0\t0\t/private/var/keybags/persona.kb\t/var/keybags/persona.kb\n' >> $T/etc/var.skel
# Feature flags (/Library/Preferences/FeatureFlags is /private/var/preferences/FeatureFlags; Domain/NAME.plist,
# {feature: {Enabled: bool}}). MobileTimerFlags/core_data, on Darwin 26: off. With it, mobiletimerd keeps alarms
# and timers in a Core Data store that never finishes loading here, and answers every request "System isn't
# ready..." -- the Clock's start button and Control Center's timer do nothing. Off, it keeps them in its
# defaults, as before. On Darwin 27: on. There the timers have no other store: with core_data off
# -[MTTimerStorage coreDataReady] is always false, every request fails with MTTimerStorage error 4 and
# nothing is kept; on, the store loads (seen with 24B119: a 10-second timer ran and fired).
mkdir -p $T/var/preferences/FeatureFlags/Domain
python3 - "$T/var/preferences/FeatureFlags/Domain" "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" <<'PY'
import plistlib, sys
# (a version that cannot be read stops the build: taken for 26, Darwin 27's timers would have no store)
try:
    with open(sys.argv[2], 'rb') as f:
        major = int(plistlib.load(f)['ProductVersion'].split('.')[0])
except (OSError, KeyError, ValueError, plistlib.InvalidFileException) as e:
    raise SystemExit(f'root26-darwin.sh: the system version is not in {sys.argv[2]}: {e}')
flags = {'MobileTimerFlags': {'core_data': {'Enabled': major >= 27}}}
for domain, features in flags.items():
    with open(f'{sys.argv[1]}/{domain}.plist', 'wb') as f:
        plistlib.dump(features, f)
PY
printf 'd\t755\t0\t0\t/private/var/preferences/FeatureFlags\nd\t755\t0\t0\t/private/var/preferences/FeatureFlags/Domain\n' >> $T/etc/var.skel
for f in $T/var/preferences/FeatureFlags/Domain/*.plist; do
	printf 'f\t644\t0\t0\t/private/var/preferences/FeatureFlags/Domain/%s\t/var/preferences/FeatureFlags/Domain/%s\n' \
		"${f##*/}" "${f##*/}" >> $T/etc/var.skel
done
# PosterBoard: a first wallpaper that draws without Metal, the collections poster (src: userland/components/wallpaper/inject_poster.c)
echo "/darwin/lib/libdarwin-poster.dylib PosterBoard" >> $T/etc/inject.conf
# CollectionsPoster, the WallpaperKit extension that draws the collections poster (src: userland/components/wallpaper/inject_wallpaper.m)
echo "/darwin/lib/libdarwin-wallpaper.dylib CollectionsPoster" >> $T/etc/inject.conf
# BlueTool: the job bluetoothd asks to boot its controller, which here the kernel boots (bsd/dev/board/bt_wcn6750.c, bt=2):
# answered by the kernel's kern.darwin.bt_state (src: userland/darwin/userland/inject_bluetool.c)
echo "/darwin/lib/libdarwin-bluetool.dylib BlueTool" >> $T/etc/inject.conf
# SpringBoard: the Dynamic Island, round the camera's punch hole (boot-arg island=0: none; src: userland/components/island/inject_island.c)
echo "/darwin/lib/libdarwin-island.dylib SpringBoard" >> $T/etc/inject.conf
# SpringBoard: display mode changes that complete, there being no display driver to say so (src:
# userland/components/brightness/inject_backlight.c)
echo "/darwin/lib/libdarwin-backlight.dylib SpringBoard" >> $T/etc/inject.conf
# The brightness slider (Control Center in SpringBoard, Settings) and Auto-Brightness, to the kernel's
# hw.backlight; backboardd for CoreBrightness's own side (src: userland/components/brightness/inject_brightness.c). It does
# nothing where the kernel has no backlight (boot-arg backlight=0).
echo "/darwin/lib/libdarwin-brightness.dylib SpringBoard backboardd Preferences" >> $T/etc/inject.conf
# cameracaptured, iOS 27's camera daemon: the flashlight's server given the kernel's flashlight (src:
# userland/components/camera/src/inject_capture.c). It does nothing where the kernel has none (boot-arg torch=3).
echo "/darwin/lib/libdarwin-capture.dylib cameracaptured" >> $T/etc/inject.conf
# Camera.app: its preview's picture given a size where AVFoundation leaves it none (userland/components/camera/src/inject_camera_app.c)
echo "/darwin/lib/libdarwin-camapp.dylib Camera" >> $T/etc/inject.conf
# locationd: its Mescal signer refused before it asks fairplayd, which never answers here and would hold one of
# locationd's silos, and every client behind it, for good (src: userland/components/location/inject_locationd.c)
echo "/darwin/lib/liblocationd-silo.dylib locationd" >> $T/etc/inject.conf
# gpsd, the GNSS daemon locationd's GPS provider talks to: our GNSS device in place of libolaf, whose receiver is
# on the iPhone 11 baseband's PCIe and is not here (src: userland/components/location/gnss_device.cpp). Without it gpsd's PCIe
# open fails, its queue watchdog ends it after ~70 s and launchd restarts it, for ever.
echo "/darwin/lib/libdarwin-gnss.dylib gpsd" >> $T/etc/inject.conf
# locationd itself (src: userland/components/location/inject_locationd_gnss.c): without it, it dies on clients that are gone before
# their registration, talks to gpsd in a protocol gpsd does not serve, and blocks every client behind its
# harvest controller's send to fairplayd, which exits as soon as it starts here.
echo "/darwin/lib/libdarwin-locationd.dylib locationd" >> $T/etc/inject.conf
# Weather and the programs of its bundle that link WeatherCore (and the two others that do): the state Weather
# saves written in the order it is read, so it reads back at launch (userland/darwin/userland/inject_weather.c; WeatherCore's
# part in every one of them, Weather's own only in Weather)
echo "/darwin/lib/libdarwin-weather.dylib Weather WeatherWidget WeatherIntents WeatherAppIntents WeatherDiagnosticExtension WeatherPoster Fitness" >> $T/etc/inject.conf
# STOREFRONT=1: the App Store's SAP (Mescal) signature from sapd on the phone, and a storefront answered, so the
# storefront-token request is signed and amp-api returns the catalog (userland/components/apple-id/src/inject_store.c, inject_mescal.m).
# STORE_FROM_VAR=1 puts the store library in /var instead, with a copy of it in var.skel so it is always
# there at the first exec. /var is writable and kept across runs, so the library can be replaced over SSH
# between two launches of the App Store -- a change to it then costs a rebuild of one dylib and a kill, not
# a new image and a new boot (the difference is about eight minutes a question).
if [ -n "${STOREFRONT:-}" ]; then
	if [ -n "${STORE_FROM_VAR:-}" ]; then
		mkdir -p $T/var/darwin
		cp "$OBJ/libdarwin-store.dylib" $T/var/darwin/libdarwin-store.dylib
		printf 'd\t755\t0\t0\t/private/var/darwin\n' >> $T/etc/var.skel
		printf 'f\t644\t0\t0\t/private/var/darwin/libdarwin-store.dylib\t/var/darwin/libdarwin-store.dylib\n' >> $T/etc/var.skel
		echo "/var/darwin/libdarwin-store.dylib ${STORE_PROCS:-appstored amsaccountsd AppStore accountsd jetpackassetd}" >> $T/etc/inject.conf
	else
		echo "/darwin/lib/libdarwin-store.dylib ${STORE_PROCS:-appstored amsaccountsd AppStore accountsd jetpackassetd}" >> $T/etc/inject.conf
	fi
	# ... and every process that signs with AMS Mescal, not only the App Store: Weather and its widget (their
	# forecast requests are Mescal-signed the same way), WeatherKit's auth service (Maps' weather badge:
	# WeatherKit in Maps asks com.apple.weatherkit.authservice for its token, and the service's AMS request
	# for it is Mescal-signed; Maps itself signs nothing), and the media and store clients whose own CoreFP
	# returns -42184 here -- the signature goes to sapd in all of them. The library activates only where the
	# AMS Mescal classes are present (userland/components/apple-id/src/inject_mescal.m), so a name here that has no AMS does nothing.
	# (amsaccountsd/accountsd/jetpackassetd already carry libdarwin-store, which covers their signing, so they
	# are not listed again here.)
	# EVERY background daemon that links AppleMediaServices, found by scanning the rootfs for the dependency:
	# of the executables that link it, these are ALL the daemons (not one left out), plus the media apps. The
	# rest of the AMS linkers are settings bundles and UI/engagement extensions that do not sign, and would not
	# fit in the kernel's 4 KB exec_inject buffer. The library activates only where the AMS Mescal classes are
	# present (userland/components/apple-id/src/inject_mescal.m), so a daemon that links AMS for other reasons but has no Mescal
	# class gets the library loaded yet takes no hook. IMPORTANT: loading the library is NOT free -- its
	# constructor still runs at dlopen during the host's launch. In locationd this DEADLOCKS startup: a
	# stackshot (24.11) showed libdarwin-mescal.dylib loaded in locationd (image 0x103480000, UUID
	# 02345c7a...) with ALL of locationd's service threads blocked on user locks (kThreadWaitUserLock), so
	# locationd never serviced a single client request (every CLLocationManager query hung) and GPS could not
	# work. locationd signs gs-loc by a different path (NOT the AMSMescalSession sapd hook), so it never needed
	# this inject. => locationd is REMOVED from the list below. demod/momentsd are kept (no observed hang); if
	# a non-signing daemon ever hangs the same way, drop it here too.
	echo "/darwin/lib/libdarwin-mescal.dylib appstored itunesstored itunescloudd storekitd storekitagent gamed musicd videosubscriptionsd bookassetd bookdatastored promotedcontentd sportsd watchlistd attributionkitd appinstallationmetricsd managedappdistributiond askpermissiond mediasetupd appconduitd appmanagedfeaturesd companiond demod momentsd networkserviceproxy AppStore MobileStore Music Books News Podcasts Weather WeatherWidget com.apple.weatherkit.authservice" >> $T/etc/inject.conf
	# sapd ON THE PHONE: the SAP/Mescal signer the inject above POSTs to at 127.0.0.1:8099. It is ipatool's
	# engine -- Apple's macOS CoreFP run in a Unicorn x86 emulator -- cross-built for ios/arm64 on Linux
	# (tools/sapd/build-ios.sh). The binary (8.6 MB) and its SAP asset cache (37 MB) are
	# too big for this RAM ramdisk: the loader stages kernel+ramdisk in one shot and its download buffer is
	# 62 MB (fastboot max-download-size 0x03f00000), which the base ramdisk already nearly fills. So they ride
	# on the darwin flash partition instead -- mkimage26.py places them at /usr/local/sapd and
	# /usr/local/sapd-home (set SAPD_DIR to the build output when building the system image) -- and rc.jobs here
	# only starts sapd from there, read-only, under HOME=/usr/local/sapd-home (readCache never writes when the
	# files are present). sapd does the small SAP setup handshake with Apple (fpinit/mzstatic) over the phone's
	# own Wi-Fi. No host. (If the system image was built without SAPD_DIR, the start line below just finds no
	# binary and the store falls back to signing on the device, as before.)
	SAPD_RC=1
	# fairplayd.H2 declines to serve FairPlay here and exits at once, so an AMS thread blocks for ever on a
	# FairPlay MIG RPC and the whole App Store bootstrap stalls behind it. Inside fairplayd.H2 this takes the
	# com.apple.fairplayd service over and answers every routine with a MIG error, so each AMS FairPlay call
	# fails fast and the catalog proceeds (userland/components/apple-id/first-generation/inject_fairplay.c; DARWIN_FP_WATCH_ONLY=1 reverts to watching).
	echo "/darwin/lib/libdarwin-fairplay.dylib fairplayd.H2" >> $T/etc/inject.conf
	# STORE_CONF="KEY=VALUE;KEY=VALUE": the store library's switches, in the file it reads on the phone
	# (/var/darwin-store.conf). They have to be there before the daemons start, and /var is new every
	# boot, so the file comes from the image. DARWIN_MAKE_TYPES=1 is the one that matters: with it
	# accountsd builds its default content -- 55 account types, the iTunes Store among them -- which this
	# phone has never had, and without which no client is authorized for a type and AMS has no account.
	if [ -n "${STORE_CONF:-}" ]; then
		mkdir -p $T/var
		printf '%s\n' "$STORE_CONF" | tr ';' '\n' > $T/var/darwin-store.conf
		printf 'f\t644\t0\t0\t/private/var/darwin-store.conf\t/var/darwin-store.conf\n' >> $T/etc/var.skel
	fi
fi
# SIGNIN=1: and the keychain class that Apple ID sign-in cannot store here (userland/components/apple-id/src/inject_kc.c). Apart
# from a sign-in it changes nothing, so it is its own knob.
if [ -n "${SIGNIN:-}" ]; then
	echo "/darwin/lib/libdarwin-kc.dylib akd accountsd itunesstored appstored AppStore" >> $T/etc/inject.conf
fi
# The kernel matches executable names, not the build template's @apps token.
python3 - "$T/etc/inject.conf" "$IOS/rootfs" <<'PY'
import pathlib, plistlib, sys
conf, root = map(pathlib.Path, sys.argv[1:])
names = set()
for base in ('Applications', 'private/var/staged_system_apps'):
    for info in (root / base).glob('*.app/Info.plist'):
        with info.open('rb') as f:
            info = plistlib.load(f)
            name = info.get('CFBundleExecutable') if 'hidden' not in info.get('SBAppTags', []) else None
        if name and ' ' not in name:        # (names are separated by blanks in kern.exec_inject)
            names.add(name)
# (none found is a root file system that is not there: an image without the status bar in any application)
if not names:
    raise SystemExit(f'root26-darwin.sh: no applications in {root}/Applications: @apps would name none')
lines = []
for line in conf.read_text().splitlines():
    words = line.split()
    if '@apps' in words:
        words = [word for word in words if word != '@apps'] + sorted(names)
    lines.append(' '.join(words))
text = '\n'.join(lines) + '\n'
if len(text.encode()) >= 4096:
    raise SystemExit(f'inject.conf exceeds kern.exec_inject capacity ({len(text.encode())} >= 4096)')
conf.write_text(text)
PY
# SETTINGS_NUDE=1: Preferences gets none of our injected libraries, to tell a white Settings screen that is
# our doing from one that is the system's. Done after @apps is expanded, so it strips the explicit name too.
if [ -n "${SETTINGS_NUDE:-}" ]; then
	sed_inplace -E 's/ Preferences( |$)/\1/g' "$T/etc/inject.conf"
	sed_inplace '/\.dylib[[:space:]]*$/d' "$T/etc/inject.conf"
	echo "root26-darwin.sh: Preferences gets none of our libraries (SETTINGS_NUDE)"
fi
# chronod's CoreDuet store cannot create its missing parent directories in the fresh RAM /var.
printf 'd\t755\t501\t501\t/private/var/mobile/Library/CoreDuet\nd\t755\t501\t501\t/private/var/mobile/Library/CoreDuet/Knowledge\n' >> $T/etc/var.skel
# CONSOLE_LOG="NAME ...": these programs get libdarwin-console.dylib (standard error on the console; with
# boot-arg exec_env=NAME,...:OS_ACTIVITY_DT_MODE=1 their os_log as well)
if [ -n "${CONSOLE_LOG:-}" ]; then
	echo "/darwin/lib/libdarwin-console.dylib $CONSOLE_LOG" >> $T/etc/inject.conf
fi
# PRIVATE_LOG=1: os_log's private arguments shown (com.apple.system.logging's Enable-Private-Data): what "<private>" hides,
# for a diagnostic image only
if [ -n "${PRIVATE_LOG:-}" ]; then
	mkdir -p $T/var/preferences/Logging
	python3 - "$T/var/preferences/Logging/com.apple.system.logging.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'Enable-Private-Data': True}, f)
PY
	printf 'f\t644\t0\t0\t/private/var/preferences/Logging/com.apple.system.logging.plist\t/var/preferences/Logging/com.apple.system.logging.plist\n' >> $T/etc/var.skel
fi
# LOGGING_DEBUG="SUBSYSTEM ...": os_log of those subsystems at every level, Debug included (on the console
# with boot-arg exec_env=NAME:OS_ACTIVITY_DT_MODE=1); /Library/Preferences is /private/var/preferences
for subsystem in ${LOGGING_DEBUG:-}; do
	mkdir -p $T/var/preferences/Logging/Subsystems
	python3 - "$T/var/preferences/Logging/Subsystems/$subsystem.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'wb') as f:
    plistlib.dump({'DEFAULT-OPTIONS': {'Level': {'Enable': 'Debug', 'Persist': 'Debug'}}}, f)
PY
	printf 'f\t644\t0\t0\t/private/var/preferences/Logging/Subsystems/%s.plist\t/var/preferences/Logging/Subsystems/%s.plist\n' \
		"$subsystem" "$subsystem" >> $T/etc/var.skel
done
# what is running, at the start and twice later (net_test waits out its 60 s with no Wi-Fi);
# RC_JOBS=FILE: that file instead (e.g. gestures by rwtouch)
if [ -n "${RC_JOBS:-}" ]; then
	cp "$RC_JOBS" $T/etc/rc.jobs
else
TO_BENCH_DIRS="/private/var/db/arcturus-engine-cache /private/var/tmp/arcturus-engine-cache"
[ -n "${GPU_PLUGIN:-}" ] && [ -f "$GPU_PLUGIN" ] && TO_BENCH_DIRS="/private/var/db/gpu-cache /private/var/tmp/gpu-cache"
cat > $T/etc/rc.jobs <<EOF
# iOS 26/27: towards SpringBoard
/bin/ps -A
# (the shaders' stages the GPU driver compiles, for the next image: tools/ios/run.sh takes them off the phone after the
#  run, SEED above. With boot-arg out_mb=N; without, this says so and ends)
/darwin/bin/to_bench --watch 30 $TO_BENCH_DIRS &
# (with wifi=1: en0 configured by configd's own Wi-Fi service, or else DHCP asked for it; without, nothing)
/darwin/bin/net_test wifi
/darwin/bin/net_test waitaddr en0 60
/bin/ps -A
/darwin/bin/net_test waitaddr en0 60
/bin/ps -A
EOF
fi
# (first: /private/var saved as the run ends, with boot-arg var_store=1; without it var_store ends at once)
# (then the package manager's prefix made ready, as 16.5's job lists did: prep.sh runs usr/libexec/firmware, which puts
#  "firmware 27.2" and the cy+ packages into dpkg's database -- what most tweaks depend on ("Depends: firmware (>= 15.0)"),
#  and which no job of iOS 27 ran, so apt called every such package not installable -- and registers the prefix's own
#  applications; with the image made JB=0 there is no /var/jb, the exec fails and nothing else changes)
# (the job runner, init.c run_command, is not a shell: a line is words and an optional final "&", with ">> FILE"
#  the one redirect; no "[ -x ]", no env prefix. sapd is a plain program whose output is appended to /var; it
#  sets its own HOME to /usr/local/sapd-home, since the runner forces HOME=/var/mobile. The system image places
#  sapd on the flash with SAPD_DIR, so the line is harmless when it is absent: exec fails and the store falls back.
#  xtra_fetch waits, at a minute's pace, for the modem's GNSS receiver, which is there with modem=1 alone.)
{ echo "/darwin/bin/var_store watch &"; echo "/var/jb/bin/sh /var/jb/prep.sh &"; [ -f "$T/bin/darwin-anisetted" ] && [ "$AUTHSTORE" = 1 ] && echo "/darwin/bin/darwin-anisetted >> /var/hackios-anisetted.log &"; [ -n "${SAPD_RC:-}" ] && echo "/usr/local/sapd >> /var/sapd.log &"; echo "/darwin/bin/xtra_fetch >> /var/xtra.log &"; cat $T/etc/rc.jobs; } > $T/etc/rc.jobs.new && mv $T/etc/rc.jobs.new $T/etc/rc.jobs
# For a system image whose /sbin/launchd is Apple's (mkimage26.py --ram; boot-args darwin_vol=md1 var_apfs=ramfs): nothing of
# ours runs before it. The kernel mounts this image on /darwin and makes /private/var from etc/var.skel (early_boot.c),
# logd's markers with it, and launchd takes Apple's job list from xpc/launchd.plist here (stockjobs.py). JOBS_QUIET=1: what
# the jobs print goes where Apple's list says, not to the console. One job of ours beside them hands the shaders compiled
# in this run to the host, as the last line of rc.jobs does. JOBS_ENV="LABEL NAME=VALUE ...": more of a job's environment.
# JOBS_MORE="NAME ...": more of launchd/'s jobs (com.darwin.gestures: the same gestures in every run, for measuring).
: > "$T/etc/empty"
for d in db/diagnostics db/diagnostics/timesync db/uuidtext; do
	printf 'f\t644\t272\t272\t/private/var/%s/.migrated\t/etc/empty\n' "$d"
done >> "$T/etc/var.skel"
mkdir -p "$T/xpc"
JOB_OPTS=()
set -- ${JOBS_ENV:-}
while [ $# -ge 2 ]; do JOB_OPTS+=(--env "$1" "$2"); shift 2; done
for j in ${JOBS_MORE:-}; do JOB_OPTS+=(--job "$US/launchd/$j.plist"); done
STOCK_AUTH_JOB=()
[ ! -f "$T/LaunchDaemons/org.hackios.anisetted.plist" ] || STOCK_AUTH_JOB=(--job "$IOS_REPO/userland/components/apple-id/authstore/org.hackios.anisetted.plist")
python3 "$RN/tools/stockjobs.py" $([ -n "${JOBS_QUIET:-}" ] || echo --console) ${JOB_OPTS[@]+"${JOB_OPTS[@]}"} ${STOCK_AUTH_JOB[@]+"${STOCK_AUTH_JOB[@]}"} --job "$US/launchd/com.darwin.shaders.plist" \
	"$IOS/rootfs" "$T/xpc/launchd.plist" | tail -n 1
# The image is what somebody would be handed to run this on a second phone, and two of the things put in it
# are secrets: the Wi-Fi network's name and passphrase, and this machine's ssh keys. One small file each in
# an image of megabytes: said here, and the image is then readable by its owner alone.
secrets=
[ -f "$T/fw/network" ] && secrets="$secrets fw/network (the name and passphrase of your Wi-Fi)"
[ -f "$T/etc/ssh/dropbear_ed25519_host_key" ] && secrets="$secrets /etc/ssh/dropbear_ed25519_host_key (a private key)"
(
	if [ -n "$secrets" ]; then umask 077; fi
	python3 "$IOS_REPO/tools/apfs/mkapfs.py" -z "${PLAIN[@]}" -o "$IOS/root26-darwin.apfs" darwin="$T" | tail -1
)
if [ -n "$secrets" ]; then
	chmod 600 "$IOS/root26-darwin.apfs"
	echo "root26-darwin.sh: this image carries:$secrets"
	echo "root26-darwin.sh: do not pass it on as it is; SHARE=1 builds the same image without them."
fi
ls -la "$IOS/root26-darwin.apfs"

# The RAM part of a boot whose system image is on the phone's flash (boot-arg root_apfs=DEV): the kernel's first
# root, the resident RAM disk md0 -- stage0 as /sbin/launchd, which mounts this small image on /darwin, and the
# mount points it and init use. init gives it up for the system image on the flash (userland/init/init.c,
# flash_root), and it stays under that one's /private/preboot.
F=$IOS/flashboot-tree
rm -rf "$F"
mkdir -p "$F/sbin" "$F/darwin" "$F/dev" "$F/flash"
cp "$OBJ/stage0" "$F/sbin/launchd"
python3 "$IOS_REPO/tools/apfs/mkapfs.py" -o "$IOS/flashboot.apfs" Boot="$F" | tail -1
# (said again last: the warning above scrolls by in the middle of the build, and an image without the GPU's firmware
# boots to the software renderer, a run's worth of measurements of nothing)
if [ ${#PLAIN[@]} = 0 ]; then
	echo "root26-darwin.sh: NO FIRMWARE in this image (board: ${BOARD:-none}; export DARWIN_DEVICES?): no GPU, no Wi-Fi" >&2
fi
