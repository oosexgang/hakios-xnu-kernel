#!/usr/bin/env bash
# The built GSI onto the phone at the other end of adb, where gsid will not put it (doc/gsi/gsi.md, "Onto a phone").
#
#   gsi/install.sh check           what the phone is and what stands in the way, all of it at once. Only reads
#   gsi/install.sh put             check; then the image into DSU's place (dsuput), its SHA-256 compared. Does not reboot
#   gsi/install.sh boot            reboot into the GSI, once: the reboot after it is the phone's own system again
#   gsi/install.sh logs [DIR]      its logs into DIR (./gsi-logs): in the GSI all of them, in the phone's own system the
#                                  kernel's of the last boots. They name the networks around: not for a public report
#   gsi/install.sh remove          the GSI and its data off the phone
#
# What is written is dsuput's: files in /data/gsi and /metadata/gsi, nothing of a partition the phone boots from. The phone
# needs root (its adb's, or su), to be unlocked, and a /data that is not on device-mapper; where it is, DSU Sideloader
# installs the same image. ADB="adb -s SERIAL" picks one of several phones, IMAGE= and DSUPUT= other files than the build's,
# USERDATA_MB= (4096; 24576 with GSI_IOS=phone, whose iOS goes there) the room iOS has.
set -euo pipefail
GSI=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DARWIN_TREE=$(cd "$GSI/.." && pwd)
export DARWIN_TREE
# shellcheck source=../SETUP/build.config.gsi
source "$DARWIN_TREE/SETUP/${GSI_BUILD_CONFIG:-build.config.gsi}"
if [ "$GSI_IOS" = phone ]; then
	IMAGE=${IMAGE:-$GSI_OUT/5-image/system.img} USERDATA_MB=${USERDATA_MB:-24576}
fi
IMAGE=${IMAGE:-$GSI_OUT/5-image/darwin-gsi.img}
DSUPUT=${DSUPUT:-$GSI_OUT/2-host/dsuput}
USERDATA_MB=${USERDATA_MB:-4096}
read -r -a ADB <<< "${ADB:-adb}"
THERE=/data/local/tmp/dsuput

die() { echo "install.sh: $*" >&2; exit 1; }
say() { echo "install.sh: $*"; }
wrong=0
bad() { echo "  NO   $*"; wrong=$((wrong + 1)); }
good() { echo "  ok   $*"; }
note() { echo "  --   $*"; }

SU=
# as_root COMMAND: on the phone, its standard input ours, its status ours. COMMAND has no single quotes
as_root() { if [ -n "$SU" ]; then "${ADB[@]}" shell -T "su -c '$1'"; else "${ADB[@]}" shell -T "$1"; fi; }

find_phone() {
	local state
	command -v "${ADB[0]}" > /dev/null || die "no ${ADB[0]}: Android's platform-tools have it"
	state=$("${ADB[@]}" get-state 2>&1 | tr -d '\r') || true
	case $state in
	device) ;;
	*unauthorized*) die "the phone asks whether this computer may debug it: say yes on its screen" ;;
	*"more than one"*) die "more than one phone: ADB=\"adb -s SERIAL\" (adb devices lists them)" ;;
	recovery | sideload) die "the phone is in its recovery: start its own system" ;;
	*) die "no phone answers adb: the cable, and USB debugging in its developer options" ;;
	esac
	if [ "$("${ADB[@]}" shell -T id -u < /dev/null 2> /dev/null | tr -d '\r')" != 0 ]; then
		SU=su
		[ "$(as_root "id -u" < /dev/null 2> /dev/null | tr -d '\r')" = 0 ] ||
			die "no root: su on the phone said no, or there is none (Magisk and KernelSU ask on the screen, and list adb's shell)"
	fi
}

# What the phone is, a line NAME=VALUE each. Its shell counts in 32 bits, so nothing is worked out there.
ask_phone() {
	as_root sh <<'PHONE' | tr -d '\r'
p() { echo "$1=$(getprop "$2")"; }
p model ro.product.model
p device ro.product.device
p android ro.build.version.release
p vendor ro.vendor.build.version.sdk
p state ro.boot.verifiedbootstate
p locked ro.boot.flash.locked
p running ro.gsid.image_running
p crypto ro.crypto.state
echo "machine=$(uname -m)"
echo "linux=$(uname -r)"
echo "page=$(getconf PAGESIZE 2> /dev/null)"
grep -qw paca /proc/cpuinfo && echo pac=1
grep -qw atomics /proc/cpuinfo && echo lse=1
while read -r id parent dev root at rest; do
	case $at in
	/data) echo "data=$dev"; echo "fs=${rest##* - }"; [ -e "/sys/dev/block/$dev/dm" ] && echo dm=1 ;;
	/metadata) echo metadata=1 ;;
	esac
done < /proc/self/mountinfo
echo "room=$(stat -f -c "%s %a %b" /data)"
[ -e /dev/block/by-name/userdata ] && echo userdata=1
[ -e /metadata/gsi/dsu/install_status ] && echo installed=1
[ -e /metadata/gsi/dsu/booted ] && echo booted=1
echo "battery=$(cat /sys/class/power_supply/battery/capacity 2> /dev/null)"
echo "power=$(cat /sys/class/power_supply/battery/status 2> /dev/null)"
echo "gpu=$(cat /sys/class/kgsl/kgsl-3d0/gpu_model 2> /dev/null)"
echo end=1
PHONE
}

is_number() { case $1 in '' | *[!0-9]*) return 1 ;; esac; }
size_of() { wc -c < "$1" | tr -d ' '; }

check() {   # [put]: with it, a GSI already there is in the way too
	local model='' device='' android='' vendor='' state='' locked='' running='' crypto='' machine='' linux='' page='' pac='' lse='' data='' fs='' dm='' \
		metadata='' room='' userdata='' installed='' booted='' battery='' power='' gpu='' end='' name value
	while IFS='=' read -r name value; do
		case $name in
		model | device | android | vendor | state | locked | running | crypto | machine | linux | page | pac | lse | data | fs | dm | metadata | room | \
			userdata | installed | booted | battery | power | gpu | end) printf -v "$name" %s "$value" ;;
		esac
	done < <(ask_phone)
	[ -n "$end" ] || die "the phone did not answer to the end: nothing is known of it"
	echo "$model ($device), Android $android, Linux $linux${gpu:+, $gpu}"

	if [ "$running" = 1 ] || [ -n "$booted" ]; then bad "a DSU system is what runs now: reboot into the phone's own first"; else good "its own system runs"; fi
	if [ "$locked" = 0 ] || [ "$state" = orange ]; then good "the bootloader is unlocked"; else bad "the bootloader is locked (${state:-its state unknown}): it does not start a GSI signed by somebody else"; fi
	if [ "$machine" = aarch64 ]; then good "64-bit ARM${lse:+ with atomics of ARMv8.1}"; else bad "$machine: only 64-bit ARM"; fi
	[ -n "$lse" ] || note "no ARMv8.1 atomics (LSE): iOS runs, slower"
	if [ -z "$page" ] || [ "$page" = 4096 ]; then :; else bad "pages of $page bytes: the kernel is made for 4096"; fi

	local major=${linux%%.*} minor=${linux#*.}
	minor=${minor%%[!0-9]*}
	if ! is_number "$major" || ! is_number "$minor"; then bad "Linux $linux: not a version"
	elif [ -n "$pac" ] && [ $((major * 1000 + minor)) -lt 5013 ]; then bad "Linux $major.$minor on processors with pointer authentication: 5.13 is the first that lets a process turn its keys off"
	elif [ $((major * 1000 + minor)) -lt 5004 ]; then note "Linux $major.$minor: 5.4 is the oldest a GSI was seen on"
	else good "Linux $major.$minor"; fi
	if is_number "$vendor" && [ "$vendor" -ge 31 ]; then good "a vendor partition of API $vendor"; else bad "a vendor partition of API ${vendor:-unknown}: 31 (Android 12) at least"; fi

	if [ -n "$metadata" ]; then good "/metadata, from which the phone's init learns of a GSI"; else bad "no /metadata mounted: the phone's init would not look for a GSI"; fi
	if [ -n "$dm" ]; then bad "/data is on device-mapper (encrypted beneath its files): DSU Sideloader installs the image on this phone, not this"
	elif [ -z "$data" ] || [ -z "$userdata" ]; then bad "/data or its partition is not where it is looked for"
	else
		case $fs in
		"f2fs "* | "ext4 "*) good "/data is ${fs%% *}, straight on its partition${crypto:+ ($crypto)}" ;;
		*) bad "/data is ${fs%% *}: neither f2fs nor ext4" ;;
		esac
	fi

	# the image's room, its userdata's, and what dsuput leaves /data: a twentieth of it, 2 GB at least
	local block free total size=0 want spare
	[ ! -f "$IMAGE" ] || size=$(size_of "$IMAGE")
	read -r block free total <<< "$room"
	if ! is_number "$block" || ! is_number "$free" || ! is_number "$total"; then bad "/data does not say how much room it has"
	else
		spare=$((block * total / 20)) want=$((size + (USERDATA_MB << 20)))
		[ "$spare" -gt $((2 << 30)) ] || spare=$((2 << 30))
		if [ -n "$installed" ]; then note "/data has $((block * free >> 20)) MB free besides the GSI there is"
		elif [ $((block * free)) -ge $((want + spare)) ]; then good "/data has $((block * free >> 20)) MB free, $(((want + spare) >> 20)) are needed"
		else bad "/data has $((block * free >> 20)) MB free, $(((want + spare) >> 20)) are needed: $((want >> 20)) for the GSI and $((spare >> 20)) left over"; fi
	fi
	if [ -z "$installed" ]; then good "no other DSU system"
	elif [ "${1:-}" = put ]; then bad "a DSU system is there already: gsi/install.sh remove takes it off, with its data"
	else note "a DSU system is installed (gsi/install.sh boot, or remove)"; fi
	if ! is_number "$battery"; then note "the battery does not say how full it is"
	elif [ "$battery" -ge 30 ] || { [ "$battery" -ge 10 ] && [ "$power" = Charging ]; }; then good "the battery is at $battery%"
	else bad "the battery is at $battery%: charge it to 30 first"; fi

	if [ ! -f "$IMAGE" ]; then bad "$IMAGE: no image; gsi/build.sh makes it"
	elif [ "$size" = 0 ] || [ $((size % 4096)) != 0 ]; then bad "$IMAGE: $size bytes, not whole blocks: a build cut short"
	else good "${IMAGE##*/}, $((size >> 20)) MB"; fi
	[ -f "$DSUPUT" ] || bad "$DSUPUT: not there; gsi/build.sh host makes it"
	[ "$wrong" = 0 ] || die "$wrong in the way; nothing was changed"
}

put() {
	local want had said
	find_phone
	check put
	say "the image's SHA-256, before it is sent"
	want=$(shasum -a 256 "$IMAGE" 2> /dev/null || sha256sum "$IMAGE") want=${want%% *}
	if [ -f "$IMAGE.sha256" ]; then
		had=$(cat "$IMAGE.sha256") had=${had%% *}
		[ "$want" = "$had" ] || die "$IMAGE is not what the build made ($IMAGE.sha256): nothing was changed"
	fi
	"${ADB[@]}" push "$DSUPUT" "$THERE" > /dev/null || die "dsuput could not be sent"
	as_root "chmod 0755 $THERE" < /dev/null
	say "sending it, $(($(size_of "$IMAGE") >> 20)) MB: minutes. Do not unplug the phone (dsuput takes back what is half done)"
	said=$(as_root "$THERE -u $USERDATA_MB - $(size_of "$IMAGE")" < "$IMAGE" 2>&1 | tr -d '\r' | tee /dev/stderr) ||
		die "dsuput did not finish; what it said is above"
	case $said in *"the next boot boots the GSI"*) ;; *) die "dsuput did not say that it finished" ;; esac
	case $said in
	*"sha256 $want"*) ;;
	*)
		as_root "$THERE -r" < /dev/null || true
		die "what arrived is not the image that was sent: it was taken off again"
		;;
	esac
	say "it is there, whole. gsi/install.sh boot starts it"
}

boot() {
	find_phone
	as_root "$THERE -e" < /dev/null || die "it was not made ready to boot; the phone stays as it is"
	"${ADB[@]}" reboot
	say "the phone starts the GSI. The next reboot, or its power key held, is its own system again"
}

logs() {
	local to=${1:-gsi-logs} from name n=0
	find_phone
	mkdir -p "$to"
	for from in /data/local/tmp/darwin/start.log /data/local/tmp/darwin/console.log /data/local/tmp/darwin/console.1.log \
		/metadata/darwin/boot.log /metadata/darwin/boot.log.1; do
		name=${from##*/}
		if as_root "cat $from" < /dev/null > "$to/$name.part" 2> /dev/null && [ -s "$to/$name.part" ]; then
			mv -f "$to/$name.part" "$to/$name"
			say "$to/$name, $(size_of "$to/$name") bytes"
			n=$((n + 1))
		else
			rm -f "${to:?}/${name:?}.part"
		fi
	done
	[ "$n" != 0 ] || die "no log of the GSI's on the phone: it did not start, or not as far as its init"
	[ -f "$to/console.log" ] || say "no console.log: that is in the GSI's own /data, to be had while the GSI runs"
}

remove() {
	find_phone
	as_root "[ -x $THERE ]" < /dev/null || {
		[ -f "$DSUPUT" ] || die "$DSUPUT: not there, and not on the phone"
		"${ADB[@]}" push "$DSUPUT" "$THERE" > /dev/null
		as_root "chmod 0755 $THERE" < /dev/null
	}
	as_root "$THERE -r" < /dev/null || die "dsuput did not take it off"
}

case ${1:-} in
check)
	find_phone
	check
	say "nothing is in the way; nothing was changed"
	;;
put | boot | remove) "$1" ;;
logs) logs "${2:-}" ;;
*) sed -n '4,9s/^# \{0,1\}//p' "${BASH_SOURCE[0]}" >&2; exit 2 ;;
esac
