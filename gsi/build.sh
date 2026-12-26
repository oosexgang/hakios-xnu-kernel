#!/usr/bin/env bash
# The GSI, a layer at a time (doc/gsi/gsi.md): iOS's user space on XNU as a Linux process, on the kernel and the
# vendor partition any arm64 Android phone has, as a system image DSU installs.
#
#   gsi/build.sh list                 the layers, what each makes, what is there
#   gsi/build.sh check [LAYER...]     what each still needs, all of it at once; nothing is built
#   gsi/build.sh [all]                every layer that is not made yet, then the image
#   gsi/build.sh verify               the finished image read back and compared with what went into it (gsi/image/verify.py)
#   gsi/build.sh LAYER...             these again, whatever is there (kernel image: a new kernel in the image)
#
#   base      0  Google's Android GSI, given (GSI_BASE=system.img): init, the HALs' side, adb
#   kernel    1  XNU as a Linux program: kernel.gsi
#   host      2  what runs it on Android and gives it the phone's hardware: darwin-launcher, darwin-stub, a daemon a device
#   gpu       3  Metal on the phone's GPU: darwin-gpud (GSI_GPU=arcturus, or gpud; none: the processors draw)
#   darwin    4  iOS's images, out of the IPSW you have: the RAM disk, the system, our small image, which iPhone it is
#   image     5  all of it into Google's image, signed: 5-image/darwin-gsi.img
#
# GSI_IOS=phone: an image without iOS in it, 5-image/system.img, whose layer 4 makes a recipe instead of the system: the phone
# gets iOS from Apple itself the first time it starts (doc/gsi/setup.md). It holds nothing of Apple's and can be given on.
#
# A layer is a file of layers/, which says what it needs, what it is made of and how; it takes nothing from another but the
# files that layer made, so any one can be replaced by files made elsewhere, put in its directory. What the image holds
# and which layer it comes from is files.list. The configuration is build.config.gsi, each value of it the environment's
# where it is set there. Nothing is downloaded and nothing touches a phone.
set -euo pipefail
GSI=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DARWIN_TREE=$(cd "$GSI/.." && pwd)
export GSI DARWIN_TREE
# shellcheck source=../tools/compat.sh
source "$DARWIN_TREE/tools/compat.sh"
# shellcheck source=../SETUP/build.config.gsi
source "$DARWIN_TREE/SETUP/${GSI_BUILD_CONFIG:-build.config.gsi}"
# shellcheck source=sdk.sh
source "$GSI/sdk.sh"

LAYERS=(base kernel host gpu darwin image)
die() { echo "gsi: $*" >&2; exit 1; }
case $GSI_IOS in image | phone) ;; *) die "GSI_IOS is image or phone, not \"$GSI_IOS\"" ;; esac
[ "${BASH_VERSINFO[0]}" -ge 4 ] || die "bash 4 or newer is needed (a Mac's own is 3.2: brew install bash)"
say() { echo "gsi: $*"; }

number_of() {
	local i
	for i in "${!LAYERS[@]}"; do [ "${LAYERS[i]}" != "$1" ] || { echo "$i"; return 0; }; done
	return 1
}
# dir_of LAYER: where its files go
dir_of() { echo "$GSI_OUT/$(number_of "$1")-$1"; }
# files_of LAYER [must|may]: the files of the image it makes, files.list's (what only GSI_IOS's other kind of image has: none)
files_of() {
	awk -v layer="$1" -v need="${2:-}" -v ios="$GSI_IOS" '
		$1 == layer { is = $8 == ios ? "must" : $8 }
		$1 == layer && (need == "" ? is == "must" || is == "may" : is == need) { print $2 }' "$GSI/files.list"
}
# (the image's name: the one with nothing of Apple's in it is to be given to others)
image_name() { if [ "$GSI_IOS" = phone ]; then echo system.img; else echo darwin-gsi.img; fi; }

# ---- what a layer's file is given; it defines
#
#   layer_about     a line: what it is
#   layer_needs     what must be there, by need and need_file below, each thing said, not only the first
#   layer_build     makes its files into $D, its directory
#   layer_off       (may be left out) the layer is not wanted: says why, returns 0
#
# need WHAT COMMAND...: the command must succeed; WHAT says what to do about it, and COMMAND's own words are shown
lacking=0
need() {
	local what=$1 said
	shift
	if ! said=$("$@" 2>&1); then
		echo "  needs $what${said:+ ($(printf '%s' "$said" | tr '\n' ' ' | cut -c1-300))}"
		lacking=$((lacking + 1))
	fi
}
need_tool() { need "$1${2:+: $2}" command -v "$1"; }
need_file() { need "$2" test -s "$1"; }

# in_layer LAYER FUNCTION...: the layer's functions, in a process of their own, its directory D
in_layer() {
	(
		LAYER=$1 D=$(dir_of "$1")
		shift
		layer_off() { return 1; }
		# shellcheck disable=SC1090  # one of layers/
		source "$GSI/layers/$LAYER.sh"
		"$@"
	)
}
check_layer() { layer_off > /dev/null || { layer_needs; [ "$lacking" = 0 ]; }; }
# (made: each of the files the image must have of it, and, the image itself apart, not an empty directory's worth)
made() {
	local f d
	d=$(dir_of "$1")
	case $1 in
	base) [ -s "${GSI_BASE:-/dev/null/none}" ] ;;
	image) [ -s "$d/$(image_name)" ] ;;
	gpu) in_layer gpu layer_off > /dev/null || [ -s "$d/darwin-gpud" ] ;;
	*) for f in $(files_of "$1" must); do [ -s "$d/$f" ] || return 1; done ;;
	esac
}
list() {
	local l f d
	for l in "${LAYERS[@]}"; do
		d=$(dir_of "$l")
		printf '%s  %-7s %s\n' "$(number_of "$l")" "$l" "$(in_layer "$l" layer_about)"
		if in_layer "$l" layer_off > /dev/null; then
			printf '             off: %s\n' "$(in_layer "$l" layer_off)"
			continue
		fi
		case $l in
		base) printf '     [%s] %s\n' "$(made base && echo x || echo ' ')" "${GSI_BASE:-GSI_BASE=system.img, not given}" ;;
		image) printf '     [%s] %s\n' "$(made image && echo x || echo ' ')" "$d/$(image_name)" ;;
		*) for f in $(files_of "$l"); do printf '     [%s] %s\n' "$([ -s "$d/$f" ] && echo x || echo ' ')" "$f"; done ;;
		esac
	done
}
check() {
	local l bad=0
	for l in "$@"; do
		if in_layer "$l" layer_off > /dev/null; then
			echo "$l: off ($(in_layer "$l" layer_off))"
		elif said=$(in_layer "$l" check_layer); then
			echo "$l: everything it needs is here"
		else
			echo "$l:"
			printf '%s\n' "$said"
			bad=1
		fi
	done
	return $bad
}
build() {
	local l=$1 f d
	if in_layer "$l" layer_off > /dev/null; then
		say "$(number_of "$l") $l: off ($(in_layer "$l" layer_off))"
		return 0
	fi
	check "$l" > "$GSI_OUT/.check" || { cat "$GSI_OUT/.check" >&2; die "$l: not built"; }
	d=$(dir_of "$l")
	mkdir -p "$d"
	say "$(number_of "$l") $l: $(in_layer "$l" layer_about)"
	in_layer "$l" layer_build || die "$l: its build failed (above)"
	for f in $(files_of "$l" must); do
		[ -s "$d/$f" ] || die "$l: its build ended without $f"
	done
}

wanted=("$@")
case ${1:-all} in
list) list; exit 0 ;;
verify) exec python3 "$GSI/image/verify.py" "$(dir_of image)/$(image_name)" "$GSI_OUT/machine" ;;
check) shift; [ $# -gt 0 ] || set -- "${LAYERS[@]}" ;;
all) wanted=() ;;
-h | --help | help) sed -n '2,28p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
esac
for l in "$@"; do
	case $l in all) ;; *) number_of "$l" > /dev/null || die "$l: no layer (${LAYERS[*]}; build.sh help)" ;; esac
done
if [ "${wanted[0]:-}" = check ]; then check "$@"; exit; fi

mkdir -p "$GSI_OUT"
trap 'rm -f "$GSI_OUT/.check"' EXIT
if [ "${#wanted[@]}" = 0 ]; then
	# (what every layer still to be made needs, said before the first is begun: hours lie between the first and the last)
	todo=()
	for l in "${LAYERS[@]}"; do
		if in_layer "$l" layer_off > /dev/null; then
			say "$(number_of "$l") $l: off ($(in_layer "$l" layer_off))"
		elif [ "$l" != image ] && [ "$l" != base ] && made "$l"; then
			say "$(number_of "$l") $l: made already ($(dir_of "$l"); build.sh $l makes it again)"
		else
			todo+=("$l")
		fi
	done
	check "${todo[@]}" || die "nothing built: what is said above is needed first"
	wanted=("${todo[@]}")
else
	# in the layers' order, whatever order they are named in: each takes what the one before it made
	sorted=()
	for l in "${LAYERS[@]}"; do
		for w in "${wanted[@]}"; do [ "$w" != "$l" ] || { sorted+=("$l"); break; }; done
	done
	wanted=("${sorted[@]}")
fi
for l in "${wanted[@]}"; do build "$l"; done
