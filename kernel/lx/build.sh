#!/bin/bash
# Build the driver of the phone's Wi-Fi radio for our kernel: ath11k (WCN6750/WCN6855) or ath12k
# (WCN7850), Qualcomm's drivers as they are in Linux, unmodified, on FreeBSD's LinuxKPI headers and
# our layer (kernel/lx; with kernel/lx/ath12k for ath12k).
#
#   WIFI_DRIVER=ath11k|ath12k    which driver object to build (default: ath11k)
#   usage: [WIFI_DRIVER=ath12k] kernel/lx/build.sh [fetch]
set -e
VERSION=7.0.14
SHA256=de9999b784d2293f00d39c62d8f92a08ab8a54bc4e80ffd250a0c09cb07a0f98
WIFI_DRIVER=${WIFI_DRIVER:-ath11k}
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/../.." && pwd)
# shellcheck source=../env.sh
source "$ROOT/kernel/env.sh"

case "$WIFI_DRIVER" in
ath11k|ath12k) ;;
*) echo "lx/build.sh: unknown WIFI_DRIVER=$WIFI_DRIVER (want ath11k or ath12k)" >&2; exit 1 ;;
esac

B=$XNUDEPS/build/$WIFI_DRIVER
A=$XNUDEPS/build/ath11k
ATH=drivers/net/wireless/ath
mkdir -p "$B"
cd "$B"

if [ "$(cat src/.release 2>/dev/null)" != "$VERSION $SHA256" ]; then
	if [ "$WIFI_DRIVER" = ath12k ] && [ ! -f linux-$VERSION.tar.xz ] && [ -f "$A/linux-$VERSION.tar.xz" ]; then
		ln -s "$A/linux-$VERSION.tar.xz" .
	fi
	[ -f linux-$VERSION.tar.xz ] || curl -sL --fail -o linux-$VERSION.tar.xz \
		https://cdn.kernel.org/pub/linux/kernel/v${VERSION%%.*}.x/linux-$VERSION.tar.xz
	echo "$SHA256  linux-$VERSION.tar.xz" | sha256sum -c --quiet
	rm -rf src unpacked
	mkdir unpacked
	tar xJf linux-$VERSION.tar.xz -C unpacked --strip-components=1 linux-$VERSION/$ATH/$WIFI_DRIVER \
		linux-$VERSION/$ATH/spectral_common.h
	if [ "$WIFI_DRIVER" = ath12k ]; then
		files="unpacked/$ATH/ath12k/*.[ch] unpacked/$ATH/ath12k/wifi7/*.[ch] unpacked/$ATH/spectral_common.h"
	else
		files="unpacked/$ATH/ath11k/*.[ch] unpacked/$ATH/spectral_common.h"
	fi
	for f in $files; do
		case "$(head -6 "$f")" in
		*"SPDX-License-Identifier: BSD-3-Clause-Clear"*) ;;
		*"Permission to use, copy, modify, and/or distribute this software"*) ;;
		*) echo "lx/build.sh: $f does not carry the licence expected" >&2; exit 1 ;;
		esac
	done
	mkdir src
	mv unpacked/$ATH/$WIFI_DRIVER src/$WIFI_DRIVER
	mv unpacked/$ATH/spectral_common.h src/
	rm -rf unpacked
	echo "$VERSION $SHA256" > src/.release
fi
if [ "$WIFI_DRIVER" = ath12k ] && [ -f src/ath12k/qmi.c ] && grep -q 'MLO is disabled hence skip QMI MLO cap' src/ath12k/qmi.c; then
	# qmi-mlo: WCN7850 2026 fw asserts in cmnos_thread_patch.c:1240 without MLO host_cap TLVs (ios-hyper edit #4)
	python3 -c 'import pathlib; p=pathlib.Path("src/ath12k/qmi.c"); t=p.read_text(); old="\tif (!ag->mlo_capable) {\n\t\tath12k_dbg(ab, ATH12K_DBG_QMI,\n\t\t\t   \"MLO is disabled hence skip QMI MLO cap\");\n\t\treturn 0;\n\t}\n\n"; assert old in t; new="\t/* qmi-mlo: always advertise MLO caps for WCN7850 firmware. */\n\tprintk(KERN_INFO \"lx12: host_cap MLO: device_id=%u group_id=%u num_devices=%u num_radios=%u max_mlo_peer=%u\\n\", ab->device_id, ag->id, ag->num_devices, ab->qmi.num_radios, ab->hw_params->max_mlo_peer);\n\n"; p.write_text(t.replace(old, new, 1))'
fi
[ "$1" = fetch ] && { echo "lx/build.sh: $WIFI_DRIVER of Linux $VERSION: $B/src/$WIFI_DRIVER"; exit 0; }
W=$ROOT/kernel/lx

FREEBSD=15.1
FREEBSD_SHA256=cf5762da53fd52e1eaf0f9ceee9bf58cbe314c821031d0d9ffa76823185a89e1
FSYS="compat/linuxkpi sys arm64/include net net80211 netinet netinet6 vm kern tools libkern ddb
	security fs/pseudofs crypto opencrypto geom bsm isa cam rpc xdr x86/include ofed/include
	dev/pci dev/ofw dev/fdt dev/acpica dev/usb dev/iicbus dev/backlight
	contrib/ck/include contrib/dev/acpica/include contrib/libnv"
EXTRA_PATCHES=
[ "$WIFI_DRIVER" = ath12k ] && EXTRA_PATCHES="$W/ath12k/patches/*.patch"
PATCHES=$(cat "$W"/patches/*.patch $EXTRA_PATCHES 2>/dev/null | sha256sum | cut -d' ' -f1)
if [ "$(cat freebsd/.release 2>/dev/null)" != "$FREEBSD $FREEBSD_SHA256 $PATCHES" ]; then
	if [ "$WIFI_DRIVER" = ath12k ] && [ ! -f freebsd-$FREEBSD-src.txz ] && [ -f "$A/freebsd-$FREEBSD-src.txz" ]; then
		ln -s "$A/freebsd-$FREEBSD-src.txz" .
	fi
	[ -f freebsd-$FREEBSD-src.txz ] || curl -sL --fail -o freebsd-$FREEBSD-src.txz \
		https://download.freebsd.org/releases/amd64/$FREEBSD-RELEASE/src.txz
	echo "$FREEBSD_SHA256  freebsd-$FREEBSD-src.txz" | sha256sum -c --quiet
	rm -rf freebsd gen obj
	mkdir freebsd
	tar xJf freebsd-$FREEBSD-src.txz -C freebsd --strip-components=2 usr/src/COPYRIGHT \
		$(for d in $FSYS; do echo usr/src/sys/$d; done)
	for p in "$W"/patches/*.patch $EXTRA_PATCHES; do
		[ -f "$p" ] && patch -s --no-backup-if-mismatch -d freebsd -p1 < "$p"
	done
	echo "$FREEBSD $FREEBSD_SHA256 $PATCHES" > freebsd/.release
fi
S=$B/freebsd/sys

if [ ! -d gen ]; then
	mkdir gen
	(
		cd gen
		ln -s $S/arm64/include machine
		for m in kern/device_if.m kern/bus_if.m dev/pci/pci_if.m dev/pci/pci_iov_if.m dev/pci/pcib_if.m \
			dev/iicbus/iicbus_if.m dev/iicbus/iicbb_if.m dev/backlight/backlight_if.m dev/usb/usb_if.m \
			dev/ofw/ofw_bus_if.m; do
			awk -f $S/tools/makeobjops.awk $S/$m -h
		done
		for o in h p q; do awk -f $S/tools/vnode_if.awk $S/kern/vnode_if.src -$o; done
		for o in $(grep -rhoE "opt_[a-z0-9_]+\.h" $S | sort -u) lkpi_iic_if.h; do : > $o; done
		printf '#define INET 1\n#define INET6 1\n' > opt_inet.h
		printf '#define INET6 1\n' > opt_inet6.h
		printf '#define SMP 1\n' > opt_global.h
	)
fi

export IPHONEOS_DEPLOYMENT_TARGET=16.5
CC="clang -target arm64-apple-darwin"
LD=$XNUDEPS/host/bin/ld64
for h in lx qmi; do
	[ -f "$XNU_SRC/bsd/sys/board/$h.h" ] || { echo "lx/build.sh: the kernel tree has no bsd/sys/board/$h.h (kernel/build.sh first)" >&2; exit 1; }
done

INC_EXTRA=
[ "$WIFI_DRIVER" = ath12k ] && INC_EXTRA="-I$W/ath12k/include"
CFLAGS="-mkernel -mgeneral-regs-only -fno-builtin -fno-common -ffreestanding -fno-strict-aliasing
	-funsigned-char -nostdinc -std=gnu17 -O2 -g -w -ferror-limit=0
	-D__FreeBSD__=15 -D_KERNEL -DKLD_MODULE -DHAVE_KERNEL_OPTION_HEADERS -include opt_global.h
	$INC_EXTRA -I$W/include -Igen -I$S -I$S/contrib/ck/include
	-I$S/compat/linuxkpi/common/include -I$S/compat/linuxkpi/dummy/include
	-include $S/compat/linuxkpi/common/include/linux/kconfig.h -DLINUXKPI_VERSION=70000"

if [ "$WIFI_DRIVER" = ath12k ]; then
	DRIVER="core hal wmi mac reg htc qmi dp dp_tx dp_rx dp_htt dp_peer debug ce peer dbring dp_mon fw p2p"
	WIFI7="core wmi ce hw hal_tx hal_rx dp_rx dp_tx dp dp_mon hal hal_qcn9274 hal_wcn7850 hal_qcc2072"
	LX="base 80211 wpa"
	W12=$W/ath12k
	DFLAGS="-Isrc/ath12k -Isrc -I$W12/include -DLX_COHERENT_APART=0x100000 -DLX_POOL_PIECE=0x400000 -DLX_POOL_MB=72 -DLX_POOL_RINGS_MB=8
		-include $W/include/lx_prelude.h -include $W12/include/lx12_prelude.h -DCONFIG_ATH12K_DEBUG -DKBUILD_MODNAME=\"ath12k\""
else
	DRIVER="core hal qmi ce hw fw htc wmi mac reg peer dp dp_rx dp_tx hal_rx hal_tx dbring p2p"
	WIFI7=
	DFLAGS="-Isrc/ath11k -Isrc -include $W/include/lx_prelude.h -DCONFIG_ATH11K_AHB -DCONFIG_ATH11K_DEBUG
		-DKBUILD_MODNAME=\"ath11k\""
fi
DFLAGS="$DFLAGS -DLX_HAKIOS_LX_H=\"$XNU_SRC/bsd/sys/board/lx.h\" -DLX_HAKIOS_QMI_H=\"$XNU_SRC/bsd/sys/board/qmi.h\""

mkdir -p obj out
rm -f obj/*.err
compile() {
	local src=$1 obj=$2
	shift 2
	if [ -f "$obj" ] && [ -f "$obj.d" ] && [ -z "$(find $(sed -e 's/^[^:]*://' -e 's/\\$//' "$obj.d") "$0" -newer "$obj" 2>/dev/null | head -1)" ]; then
		return
	fi
	$CC $CFLAGS "$@" -MMD -MF "$obj.d" -c "$src" -o "$obj" 2> "$obj.err" || rm -f "$obj"
}

if [ "$WIFI_DRIVER" = ath12k ]; then
	for f in $DRIVER; do compile src/ath12k/$f.c obj/ath12k_$f.o $DFLAGS & done
	for f in $WIFI7; do compile src/ath12k/wifi7/$f.c obj/ath12k_wifi7_$f.o $DFLAGS -Isrc/ath12k/wifi7 & done
	for f in $LX; do compile "$W/src/lx_$f.c" obj/lx_$f.o $DFLAGS -I$W/src -I$W12/src & done
	for f in "$W12"/src/*.c; do [ -f "$f" ] && compile "$f" obj/lx12_$(basename "$f" .c).o $DFLAGS -I$W/src -I$W12/src & done
	wait
	OBJECTS=$(for f in $DRIVER; do echo obj/ath12k_$f.o; done; for f in $WIFI7; do echo obj/ath12k_wifi7_$f.o; done
		for f in $LX; do echo obj/lx_$f.o; done; for f in "$W12"/src/*.c; do [ -f "$f" ] && echo obj/lx12_$(basename "$f" .c).o; done)
else
	for f in $DRIVER; do compile src/ath11k/$f.c obj/ath11k_$f.o $DFLAGS & done
	for f in "$W"/src/*.c; do [ -f "$f" ] && compile "$f" obj/lx_$(basename "$f" .c).o $DFLAGS -I$W/src & done
	wait
	OBJECTS=$(for f in $DRIVER; do echo obj/ath11k_$f.o; done; for f in "$W"/src/*.c; do echo obj/lx_$(basename "$f" .c).o; done)
fi

bad=
for f in obj/*.err; do
	[ -s "$f" ] && [ ! -f "${f%.err}" ] && { echo "--- $(basename "$f" .o.err)"; grep -m6 -A3 "error:" "$f"; bad=1; }
done
[ -z "$bad" ] || exit 1

KERNEL="memcmp memcpy memmove memset strcmp strncmp strlen strchr strrchr strlcpy strlcat bzero
	snprintf vsnprintf __stack_chk_fail __stack_chk_guard"
$LD -r -arch arm64 $OBJECTS -o out/all.o 2> out/ld.err || { cat out/ld.err; exit 1; }
llvm-nm -u --format=just-symbols out/all.o | sed 's/^_//' | sort > out/undefined.txt
: > out/stubs.txt
: > out/stubs.s
missing=
for s in $(cat out/undefined.txt); do
	case " $(echo $KERNEL) " in *" $s "*) continue ;; esac
	case $s in
	lx_os_*|qmi_*|hakios_qmi_*|section\$*) continue ;;
	ath11k_*|__ath11k_*|ath12k_*|__ath12k_*) ;;
	*) echo "lx/build.sh: nothing defines $s" >&2; missing=1; continue ;;
	esac
	echo $s >> out/stubs.txt
	printf '\t.globl _%s\n_%s:\n\tadrp x0, 1f@PAGE\n\tadd x0, x0, 1f@PAGEOFF\n\tb _lx_stub\n\t.cstring\n1:\t.asciz "%s"\n\t.text\n\t.p2align 2\n' \
		$s $s $s >> out/stubs.s
done
[ -z "$missing" ] || exit 1
$CC -c out/stubs.s -o out/stubs.o
printf '_lx_prepare\n_lx_start\n_lx_stop\n_lx_transmit\n' > out/exported.txt
$LD -r -arch arm64 -exported_symbols_list out/exported.txt out/all.o out/stubs.o -o out/$WIFI_DRIVER.o 2> out/ld.err ||
	{ cat out/ld.err; exit 1; }
rm -f out/all.o
echo "lx/build.sh: out/$WIFI_DRIVER.o: $(llvm-size out/$WIFI_DRIVER.o | awk 'NR == 2 { print $1 + $2 }') bytes of code and data from" \
	"$(echo $DRIVER $WIFI7 | wc -w) of the driver's files; $(wc -l < out/stubs.txt) functions of the others are stubs (out/stubs.txt);" \
	"asks the kernel for $(llvm-nm -u --format=just-symbols out/$WIFI_DRIVER.o | grep -vc 'section\$') names"
