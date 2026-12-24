#!/usr/bin/env bash
# Darwin GSI: kernel.gsi, the image of the kernel the launcher loads (a static Mach-O), linked from the library
# makedefs/build.sh makes, into OUT (default gsi/host/build):
#
#   MACHINE_CONFIG=GSI makedefs/build.sh RC_ProjectName=xnu_libraries XNU_LibAllFiles=1 XNU_LibFlavour=GSI
#   gsi/host/link.sh [OUT]
#
# XNU_SRC and XNUDEPS as for makedefs/build.sh (makedefs/env.sh). Nothing of Android's is needed for it.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../../makedefs/env.sh
source "$HERE/../../makedefs/env.sh"
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)
OBJ=$XNU_SRC/BUILD/obj/${KERNEL_CONFIG}_ARM64_GSI
LIB=$OBJ/libmach.$(printf '%s' "$KERNEL_CONFIG" | tr '[:upper:]' '[:lower:]').gsi.a
[ -f "$LIB" ] || { echo "link.sh: no $LIB: build the kernel first" >&2; exit 1; }

# The kernel's image: linked as the phones' kernels are (the segments in their order and with their protections),
# at 0x20_0000_4000 in the kernel's window, entered at gsi_start. The prelinked-kext sections IOKit looks for are
# there, empty: this kernel has no kexts.
L=()
for s in "__HIB,__text,__TEXT_EXEC,__hib_text" "__HIB,__const,__DATA_CONST,__hib_const" \
	"__HIB,__cstring,__DATA_CONST,__hib_const" "__HIB,__literal8,__DATA_CONST,__hib_const" \
	"__HIB,__literal16,__DATA_CONST,__hib_const"; do
	L+=("-Wl,-rename_section,$s")
done
L+=(-Wl,-rename_segment,__HIB,__HIBDATA)
for s in __const __percpu __data; do L+=("-Wl,-sectalign,__DATA,$s,0x4000"); done
for s in "__DATA,__mod_init_func,__DATA_CONST,__mod_init_func" "__DATA,__mod_term_func,__DATA_CONST,__mod_term_func" \
	"__DATA,__const,__DATA_CONST,__const" "__KLD,__const,__KLDDATA,__const" "__KLD,__cstring,__KLDDATA,__cstring" \
	"__TEXT,__text,__TEXT_EXEC,__text" "__TEXT,__StaticInit,__TEXT_EXEC,__StaticInit" "__TEXT,__stubs,__TEXT_EXEC,__stubs"; do
	L+=("-Wl,-rename_section,$s")
done
L+=(-Wl,-segment_order,__TEXT:__DATA_CONST:__LINKEDIT:__TEXT_EXEC:__KLD:__LASTDATA_CONST:__LAST:__KLDDATA:__DATA:__HIBDATA:__BOOTDATA)
L+=(-Wl,-segprot,__TEXT,r--,r-- -Wl,-segprot,__TEXT_EXEC,r-x,r-x -Wl,-segprot,__DATA_CONST,r--,r--)
for s in __PLK_LINKEDIT,__data __PLK_LLVM_COV,__llvm_covmap __PLK_DATA_CONST,__data __PRELINK_DATA,__data \
	__PLK_TEXT_EXEC,__text; do
	L+=("-Wl,-sectcreate,$s,/dev/null")
done
L+=(-Wl,-segprot,__KLD,r-x,r-x -Wl,-segprot,__KLDDATA,rw-,rw-)
L+=(-Wl,-sectcreate,__PRELINK_INFO,__info,/dev/null -Wl,-segprot,__PRELINK_TEXT,r-x,r-x)
L+=(-Wl,-sectcreate,__PRELINK_TEXT,__text,/dev/null)
# (room for a53fix's trampolines, below: zeros, in the code's segment)
head -c 65536 /dev/zero > "$OUT/a53fix.zero"
L+=(-Wl,-sectcreate,__TEXT_EXEC,__a53fix,"$OUT/a53fix.zero" -Wl,-sectalign,__TEXT_EXEC,__a53fix,0x4000)
"$XNUDEPS/host/bin/xnu-clang++" -arch arm64 -nostdlib -Wl,-pagezero_size,0x0 -Wl,-static -Wl,-no_pie \
	-Wl,-image_base,0x2000004000 -Wl,-e,_gsi_start "${L[@]}" \
	"-Wl,-force_load,$LIB" "-L$XNU_SDK_PATH/usr/local/lib/kernel" -lfirehose_kernel -lpthread_kext \
	"-Wl,-alias_list,$OBJ/all-alias.exp" -o "$OUT/kernel.gsi"
rm -f "$OUT/a53fix.zero"
# the kernel's code kept off the Cortex-A53's errata 843419 and 835769, which ld64 and Apple's clang do not avoid (a
# host's program: a53fix.c, with the kernel's own gsi_lse.h)
"${HOSTCC:-cc}" -O2 -Wall -Wextra -Werror -o "$OUT/a53fix" "$HERE/a53fix.c"
"$OUT/a53fix" "$OUT/kernel.gsi"
rm -f "$OUT/a53fix"
echo "link.sh: $OUT/kernel.gsi ($(($(wc -c < "$OUT/kernel.gsi"))) bytes)"
