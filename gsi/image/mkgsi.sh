#!/usr/bin/env bash
# Darwin GSI: a GSI that DSU installs (doc/gsi/gsi-internals.md, "The GSI"). Google's Android GSI with the machine
# added: init starts darwin-launcher (darwin.rc) and not Android's framework, whose zygote and boot animation are taken
# out, and whose SurfaceFlinger is kept disabled: darwin-launcher starts it, for a layer that shows the machine's
# display, only on a phone without a DRM device (gsi/host/display.c, gsi/daemons/sfshow).
#
#   gsi/image/mkgsi.sh BASE OUT DIR
#
# BASE: the GSI's system.img (Google's aosp_arm64 zip, of the Android release the phone's vendor is or newer: its
# SELinux mapping files must have the vendor's version). OUT: the image to make. DIR: the machine, the files files.list
# names, each layer's together (gsi/build.sh makes the layers and this directory: build/gsi/machine). One marked
# `may' there that DIR has not is left out: an image without darwin-gpud has no GPU, and start.sh runs the machine so.
#
# The image is changed in place with debugfs, no root: its AVB footer erased, grown to hold the files, its shared
# blocks unshared, and at the end signed again -- a hashtree footer under AVB_KEY (a key made for the build if none is
# given), with the build properties of Google's. First-stage init mounts a DSU's system through that footer's vbmeta
# alone: without one, a phone whose dm-verity is on does not mount it at all, while an unlocked bootloader takes a key
# it does not know (doc/gsi/gsi-internals.md, "The GSI"). Every file gets the owner, mode and SELinux label
# Android's file_contexts would give it. The SELinux domain darwin is added to plat_sepolicy.cil, which init then
# compiles with the vendor's policy at boot -- with secilc.c in place of Android's compiler (secilc.aosp now), so that
# what a vendor's policy names and this system lacks does not stop the boot.
#
# DARWIN_DEBUG=1: for a phone tried by someone without a root shell on it, who reports back (for a while; not for a
# release): the kernel's log on the panel from early in the boot until darwin-launcher takes it, and again when init
# reboots the phone; into pstore at that reboot (`adb bugreport` from the phone's own system takes it); and a copy in
# /data/local/tmp/darwin/boot.log that adb's shell reads (klog.c -s -p -m).
#
# UPDATE=1: BASE is an image this script made, and OUT that image with DIR's machine in it again -- each machine file
# whose bytes differ from the image's, start.sh, darwin.rc and darwin.cil's part of the policy -- and Android's changes
# as BASE has them. OUT starts as a copy of BASE, reflinked where the filesystem can, so it takes the room of what changes
# only, not of the whole image again (system.apfs alone is gigabytes); and what changed between the two images is those
# files' blocks and the footer (gsi/image/mkpatch.py). An image made before SurfaceFlinger was kept has no
# surfaceflinger.rc, and a phone without a DRM device no picture from it: GOOGLE=system.img, Google's image it was made
# from, gives it back as a new image has it (disabled, darwin-launcher starting it).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
die() { echo "mkgsi.sh: $*" >&2; exit 1; }
[ $# -eq 3 ] || die "usage: mkgsi.sh BASE OUT DIR"
BASE=$1 OUT=$2 DIR=$3
# shellcheck source=../../tools/compat.sh
source "$HERE/../../tools/compat.sh"
# files.list: a line LIST[n], "FILE PATH MODE UID GID LABEL", for each file DIR has, and their names in FILES
LIST=() FILES=() ABSENT=()
while read -r layer f path mode uid gid lab need; do
	case $layer in '' | '#'*) continue ;; esac
	case $need in
	image | phone)
		# (what the image with iOS in it has, or the one without: GSI_IOS)
		if [ "$need" != "${GSI_IOS:-image}" ]; then
			ABSENT+=("$path")
			continue
		fi
		;;
	esac
	if [ -f "$DIR/$f" ]; then
		LIST+=("$f $path $mode $uid $gid $lab")
		FILES+=("$f")
	elif [ "$need" = may ]; then
		ABSENT+=("$path")
		echo "mkgsi.sh: no $f in $DIR: an image without it"
	else
		die "$DIR/$f is missing (gsi/build.sh $layer makes it)"
	fi
done < "$HERE/../files.list"
for t in debugfs resize2fs e2fsck avbtool openssl; do command -v $t > /dev/null || die "$t is needed"; done
# (what differs between Linux's command line and a Mac's: a file's bytes, a copy that shares its blocks where the file
# system can, a file edited in place)
size_of() { echo $(($(wc -c < "$1"))); }
clone() { cp --reflink=auto "$1" "$2" 2> /dev/null || cp -c "$1" "$2" 2> /dev/null || cp "$1" "$2"; }
edit() { local file=$1; shift; perl -pi "$@" "$file"; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
KEY=${AVB_KEY:-$work/avb.pem}
[ -n "${AVB_KEY:-}" ] || openssl genrsa -out "$KEY" 4096 2> /dev/null || die "openssl could not make a key"
bits=$(openssl rsa -in "$KEY" -noout -text 2> /dev/null | sed -n '1s/.*(\([0-9]*\) bit.*/\1/p')
[ -n "$bits" ] || die "$KEY is not an RSA key"
# One machine, one image: every time in it Google's image's (2009, as Android's own builds have), and the hashtree's salt
# the key's, so that two images differ where their files do and nowhere else (mkpatch.py)
export E2FSPROGS_FAKE_TIME=1230768000 E2FSCK_TIME=1230768000
salt=$(openssl rsa -in "$KEY" -pubout 2> /dev/null | sha256sum | cut -d' ' -f1)
# what Google's footer says of the build, for the new one
mapfile -t props < <(avbtool info_image --image "$BASE" 2> /dev/null |
	sed -n "s/^ *Prop: \(com\.android\.build\.system\.[a-z_]*\) -> '\(.*\)'$/--prop\n\1:\2/p")

clone "$BASE" "$OUT"
avbtool erase_footer --image "$OUT" 2> /dev/null || true

label() { printf '%s\0' "$1" > "$work/label.$2"; }
label u:object_r:system_file:s0 system
label u:object_r:system_lib_file:s0 lib
label u:object_r:sepolicy_file:s0 sepolicy
ex() { debugfs -R "$1" "$OUT" 2> /dev/null; }
# put FILE PATH MODE UID GID LABEL: a new file of the image
put() {
	cat >> "$work/cmds" << EOF
rm $2
write $1 $2
sif $2 mode $3
sif $2 uid $4
sif $2 gid $5
ea_set -f $work/label.$6 $2 security.selinux
EOF
}
# surfaceflinger.rc as the image has it: disabled -- init does not start SurfaceFlinger with its class, darwin-launcher
# does where the phone has no DRM device
sf_rc() { # RC IMAGE
	[ "$(grep -c '^service surfaceflinger ' "$1")" = 1 ] || die "$2: its surfaceflinger.rc has no single service"
	edit "$1" -e 's{^(service surfaceflinger .*)$}{$1\n    # Darwin: started by darwin-launcher only where the phone has no DRM device (gsi/host/display.c)\n    disabled}'
}
# build.prop's adb: without a key (the bootloader is unlocked: adbd honours ro.adb.secure then), and as root --
# ro.secure 0, so that adbd keeps root and takes its root_seclabel, su (darwin.cil lets it, the user build's policy
# giving su nothing)
adb_props() { # BUILD_PROP
	edit "$1" -e 's/^ro\.adb\.secure=.*/ro.adb.secure=0/; s/^ro\.secure=.*/ro.secure=0/;'
	grep -q '^ro.secure=' "$1" || printf 'ro.secure=0\n' >> "$1"
}
# the image's darwin.rc, from HERE's (with the boot log on the panel where DARWIN_DEBUG=1)
darwin_rc() {
	cp "$HERE/darwin.rc" "$work/darwin.rc"
	if [ "${DARWIN_DEBUG:-0}" = 1 ]; then
		grep -q '^service darwin-kmsg /system/bin/darwin-klog -f ' "$work/darwin.rc" || die "darwin.rc: no darwin-kmsg to debug"
		edit "$work/darwin.rc" -e 's{^(service darwin-kmsg /system/bin/darwin-klog) -f }{$1 -s -p -m /data/local/tmp/darwin/boot.log -f }'
		echo "mkgsi.sh: debug: the boot log on the panel, into pstore, and in /data/local/tmp/darwin/boot.log"
	fi
}
sign() {
	debugfs -w -f "$work/cmds" "$OUT" > "$work/debugfs.log" 2>&1
	if grep -iE 'error|cannot|not found|no free' "$work/debugfs.log" | grep -v '^rm: File not found' | grep -q .; then
		grep -iE 'error|cannot|not found|no free' "$work/debugfs.log" >&2
		die "debugfs could not change $OUT"
	fi
	e2fsck -fn "$OUT" > "$work/fsck" 2>&1 || { cat "$work/fsck" >&2; die "$OUT does not check clean"; }
	avbtool add_hashtree_footer --image "$OUT" --partition_name system --hash_algorithm sha256 \
		--algorithm SHA256_RSA$bits --key "$KEY" --salt "$salt" --do_not_generate_fec "${props[@]}" || die "avbtool could not sign $OUT"
}
: > "$work/cmds"

# Ensure /dev/ion keeps its ion_device label on 5.4/vendor kernels where AOSP 17 dropped it from plat_file_contexts. (hacki-oss-distributions)
fix_ion_context() {
	local label
	label=$(ex 'stat /system/etc/selinux/plat_file_contexts' | sed -n 's/.*security\.selinux.*= *"\([^"\\]*\).*/\1/p')
	ex 'cat /system/etc/selinux/plat_file_contexts' > "$work/plat_file_contexts"
	if [ -s "$work/plat_file_contexts" ] && ! grep -qE '^/dev/ion([[:space:]]|$)' "$work/plat_file_contexts" &&
	    grep -qw 'ion_device' "$work/plat_sepolicy.cil"; then
		printf '\n# Darwin GSI: legacy /dev/ion for vendor HALs on 5.4 kernels (hacki-oss-distributions)\n/dev/ion\tu:object_r:ion_device:s0\n' >> "$work/plat_file_contexts"
		put "$work/plat_file_contexts" /system/etc/selinux/plat_file_contexts 0100644 0 0 system
		if [ -n "$label" ]; then
			label "$label" platfc
			echo "ea_set -f $work/label.platfc /system/etc/selinux/plat_file_contexts security.selinux" >> "$work/cmds"
		fi
		echo "mkgsi.sh: /system/etc/selinux/plat_file_contexts: added /dev/ion -> ion_device ($label)"
	fi
}

if [ "${UPDATE:-0}" = 1 ]; then
	ex 'cat /system/etc/selinux/plat_sepolicy.cil' > "$work/plat_sepolicy.cil"
	grep -q '^(typepermissive darwin)' "$work/plat_sepolicy.cil" || die "$BASE is no image of this script's"
	# (the policy up to darwin.cil's first line, which the image's ends with, then HERE's)
	first=$(head -1 "$HERE/darwin.cil")
	at=$(grep -nxF -- "$first" "$work/plat_sepolicy.cil" | tail -1 | cut -d: -f1)
	[ -n "$at" ] || die "$BASE: its policy has no darwin.cil to replace"
	head -n $((at - 1)) "$work/plat_sepolicy.cil" > "$work/policy" && cat "$HERE/darwin.cil" >> "$work/policy"
	fix_ion_context
	darwin_rc
	# (an image made before the kernel was named `kernel`)
	if [ -n "$(ex 'stat /system/darwin/kernel.gsi' | grep -o 'Type: regular')" ]; then
		echo "rm /system/darwin/kernel.gsi" >> "$work/cmds"
		echo "mkgsi.sh: /system/darwin/kernel.gsi goes (now /system/darwin/kernel)"
	fi
	# (an image made before darwin-gpud moved to /system/bin/ has it in /system/darwin/ too)
	if [ -n "$(ex 'stat /system/darwin/darwin-gpud' | grep -o 'Type: regular')" ]; then
		echo "rm /system/darwin/darwin-gpud" >> "$work/cmds"
		echo "mkgsi.sh: /system/darwin/darwin-gpud goes (now /system/bin/darwin-gpud)"
	fi
	# (an image made before adb was root's: build.prop's ro.secure)
	ex 'cat /system/build.prop' > "$work/build.prop"
	if grep -q '^ro.secure=1' "$work/build.prop"; then
		adb_props "$work/build.prop"
		put "$work/build.prop" /system/build.prop 0100$(ex 'stat /system/build.prop' | sed -n 's/.*Mode: *0*\([0-7]\{3\}\) .*/\1/p') 0 0 system
		echo "mkgsi.sh: /system/build.prop: adb as root (ro.secure=0)"
	fi
	# FILE PATH MODE UID GID LABEL, each put where its bytes are not the image's
	n=0
	while read -r f path mode uid gid lab; do
		[ "$(ex "cat $path" | sha256sum | cut -d' ' -f1)" = "$(sha256sum < "$f" | cut -d' ' -f1)" ] && continue
		put "$f" "$path" "$mode" "$uid" "$gid" "$lab"
		echo "mkgsi.sh: $path changes"
		n=$((n + 1))
	done << EOF
$(for l in "${LIST[@]}"; do echo "$DIR/$l"; done)
$HERE/start.sh /system/darwin/start.sh 0100755 0 2000 system
$work/darwin.rc /system/etc/init/darwin.rc 0100644 0 0 system
$work/policy /system/etc/selinux/plat_sepolicy.cil 0100644 0 0 sepolicy
EOF
	# (what DIR no longer has and the image may be without: a GPU's host left behind would be started with no plug-in)
	for path in ${ABSENT[0]+"${ABSENT[@]}"}; do
		[ -n "$(ex "stat $path" | grep -o 'Type: regular')" ] || continue
		echo "rm $path" >> "$work/cmds"
		echo "mkgsi.sh: $path goes"
		n=$((n + 1))
	done
	# (an image made before SurfaceFlinger was kept has no surfaceflinger.rc -- its binary it has: a phone without DRM
	# shows nothing on it -- which GOOGLE's gives back)
	if [ -z "$(ex 'stat /system/etc/init/surfaceflinger.rc' | grep -o 'Type: regular')" ]; then
		if [ -n "${GOOGLE:-}" ]; then
			debugfs -R 'cat /system/etc/init/surfaceflinger.rc' "$GOOGLE" > "$work/surfaceflinger.rc" 2> /dev/null
			[ -s "$work/surfaceflinger.rc" ] || die "GOOGLE=$GOOGLE has no surfaceflinger.rc"
			[ -n "$(ex 'stat /system/bin/surfaceflinger' | grep -o 'Type: regular')" ] || die "$BASE has no SurfaceFlinger"
			sf_rc "$work/surfaceflinger.rc" "$GOOGLE"
			put "$work/surfaceflinger.rc" /system/etc/init/surfaceflinger.rc 0100644 0 0 system
			echo "mkgsi.sh: /system/etc/init/surfaceflinger.rc back, GOOGLE's (disabled)"
			n=$((n + 1))
		else
			echo "mkgsi.sh: $BASE has no SurfaceFlinger (made before it was kept): a phone without a DRM device gets" \
			    "no picture from it; GOOGLE=system.img (Google's it was made from) gives it back"
		fi
	fi
	sign
	echo "mkgsi.sh: $OUT: $(( $(size_of "$OUT") / 1048576 )) MB, $BASE with $n files of $DIR's machine"
	exit 0
fi

# grown by what is added and 256 MB, in steps of 512 MB: a new build of the kernel or darwin-launcher leaves the image's
# size, and where everything is in it, as they were -- what changed between two images is a few blocks
# (doc/gsi/gsi-internals.md)
bytes=0
for f in "${FILES[@]}"; do bytes=$((bytes + $(size_of "$DIR/$f"))); done
add=$(( (bytes / 1048576 + 256 + 511) / 512 * 512 ))
now=$(( $(size_of "$OUT") / 1048576 ))
e2fsck -fy -E unshare_blocks "$OUT" > /dev/null 2>&1 || true
resize2fs "$OUT" $(( now + add ))M > /dev/null 2>&1 || die "resize2fs $OUT failed"
e2fsck -fy -E unshare_blocks "$OUT" > /dev/null 2>&1 || true
e2fsck -fn "$OUT" > "$work/fsck" 2>&1 || { cat "$work/fsck" >&2; die "$OUT does not check clean after growing"; }

ex 'cat /system/build.prop' > "$work/build.prop"
ex 'dump /system/bin/secilc '"$work/secilc.aosp" > /dev/null
ex 'cat /system/etc/selinux/plat_sepolicy.cil' > "$work/plat_sepolicy.cil"
ex 'cat /system/etc/init/hw/init.rc' > "$work/init.rc"
ex 'cat /system/etc/init/netbpfload.rc' > "$work/netbpfload.rc"
ex 'cat /system/etc/init/surfaceflinger.rc' > "$work/surfaceflinger.rc"
[ -s "$work/build.prop" ] && [ -s "$work/plat_sepolicy.cil" ] || die "$BASE is not an Android system image"
grep -q '^(typepermissive darwin)' "$work/plat_sepolicy.cil" && die "$BASE has Darwin in it already"

# adb without a key (the bootloader is unlocked: adbd honours ro.adb.secure then), on USB from the start, and as root
adb_props "$work/build.prop"
printf '\n# Darwin (gsi/image)\npersist.sys.usb.config=adb\n' >> "$work/build.prop"
cat "$HERE/darwin.cil" >> "$work/plat_sepolicy.cil"
printf '%s' '# Darwin: no zygote, so no Android framework (gsi/image/mkgsi.sh)' > "$work/zygote.rc"
printf '\n' >> "$work/zygote.rc"
# the kernel's log into /metadata/darwin from before apexd-bootstrap on, the first step a GSI's APEXes can fail
[ "$(grep -c '^    exec_start apexd-bootstrap$' "$work/init.rc")" = 1 ] || die "$BASE: its init.rc does not start apexd-bootstrap as expected"
# No Android networking: bpfloader (the Tethering module's netbpfload) is not run -- Android 17's wants Linux 5.10 and
# reboots the phone on older kernels -- nor netd, which needs its programs and serves no framework here. What waits for
# bpf.progs_loaded goes too, or init would wait on it for ever.
for c in 'exec_start bpfloader' 'wait_for_prop bpf.progs_loaded 1' 'exec_start netd1shot' 'start netd'; do
	[ "$(grep -c "^    $c$" "$work/netbpfload.rc")" = 1 ] || die "$BASE: its netbpfload.rc has no single '$c'"
	edit "$work/netbpfload.rc" -e "s{^    \Q$c\E\$}{    # $c (Darwin: no Android networking)}"
done
sf_rc "$work/surfaceflinger.rc" "$BASE"
edit "$work/init.rc" -e 's{^(    exec_start apexd-bootstrap)$}{    # Darwin: the kernel log into /metadata/darwin from here on (darwin.rc, gsi/image/klog.c)\n    start darwin-kmsg\n$1}'

echo "mkdir /system/darwin" >> "$work/cmds"
echo "sif /system/darwin mode 040755" >> "$work/cmds"
echo "ea_set -f $work/label.system /system/darwin security.selinux" >> "$work/cmds"
for l in "${LIST[@]}"; do
	read -r f path mode uid gid lab <<< "$l"
	put "$DIR/$f" "$path" "$mode" "$uid" "$gid" "$lab"
done
put "$work/init.rc" /system/etc/init/hw/init.rc 0100644 0 0 system
put "$work/netbpfload.rc" /system/etc/init/netbpfload.rc 0100644 0 0 system
# The GSI's "reboot bootloader" when ro.vndk.version is not set -- VNDK is gone since Android 15, and Darwin needs none
if [ -n "$(ex 'stat /system/system_ext/etc/gsi/init.vndk-nodef.rc' | grep -o 'Type: regular')" ]; then
	printf '# Darwin: empty (it rebooted to the bootloader when ro.vndk.version is not set)\n' > "$work/vndk-nodef.rc"
	put "$work/vndk-nodef.rc" /system/system_ext/etc/gsi/init.vndk-nodef.rc 0100644 0 0 system
fi
put "$HERE/start.sh" /system/darwin/start.sh 0100755 0 2000 system
darwin_rc
put "$work/darwin.rc" /system/etc/init/darwin.rc 0100644 0 0 system
put "$work/secilc.aosp" /system/bin/secilc.aosp 0100700 0 0 system
put "$work/build.prop" /system/build.prop 0100$(ex 'stat /system/build.prop' | sed -n 's/.*Mode: *0*\([0-7]\{3\}\) .*/\1/p') 0 0 system
put "$work/plat_sepolicy.cil" /system/etc/selinux/plat_sepolicy.cil 0100644 0 0 sepolicy
fix_ion_context
for z in zygote32 zygote64 zygote64_32; do put "$work/zygote.rc" /system/etc/init/hw/init.$z.rc 0100644 0 0 system; done
echo "rm /system/etc/init/bootanim.rc" >> "$work/cmds"
put "$work/surfaceflinger.rc" /system/etc/init/surfaceflinger.rc 0100644 0 0 system

# An APEX whose payload is EROFS with more than LZ4_0PADDING (big pclusters and on: Linux 5.13 and later) does not
# mount on the kernels most phones have (5.4, 5.10), and apexd-bootstrap failing reboots the phone -- in Android 17's
# GSI com.android.virt, Android's VMs, of no use to Darwin. Such an APEX is left out, unless the system needs it.
apex_erofs() { # APEX: the EROFS incompatible features of its payload, 0 if it is no EROFS
	local apex=$1 w
	case $apex in *.capex) unzip -p "$apex" original_apex > "$work/inner.apex" && apex=$work/inner.apex ;; esac
	w=($( (unzip -p "$apex" apex_payload.img 2> /dev/null || true) | head -c 1112 | tail -c 88 | od -An -tu4 -v))
	if [ "${w[0]:-0}" = 3774210530 ]; then echo "${w[20]}"; else echo 0; fi
}
for dir in /system/apex /system/system_ext/apex /system/product/apex; do
	for a in $(ex "ls $dir" | tr -s ' ' '\n' | grep -E '\.c?apex$' || true); do
		ex "dump $dir/$a $work/apex" > /dev/null
		f=$(apex_erofs "$work/apex")
		if (( f & ~1 )); then
			case $a in com.android.runtime.* | com.android.i18n.* | com.android.tzdata.* | com.android.adbd.*)
				die "$dir/$a: its payload is EROFS with features $f, which older kernels do not mount, and it is needed" ;;
			esac
			echo "rm $dir/$a" >> "$work/cmds"
			echo "mkgsi.sh: left out $dir/$a (EROFS with features $f: Linux 5.13 and later)"
		fi
	done
done
rm -f "$work/apex" "$work/inner.apex"
sign
echo "mkgsi.sh: $OUT: $(( $(size_of "$OUT") / 1048576 )) MB, from $(basename "$BASE") with the machine of $DIR"
