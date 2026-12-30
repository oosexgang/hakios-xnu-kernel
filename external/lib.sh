# shellcheck shell=bash
# external/lib.sh: what the recipes in external/ share; sourced, not run.
#
# Every outside project is downloaded at one exact version (a git commit or a tarball with its SHA-256), our changes
# are one patch file beside the recipe, and nothing is taken from anywhere else. Where it goes:
#
#   EXT    downloads and build folders of the outside projects; default $XNUDEPS/external (beside the kernel's
#          other build inputs, kernel/env.sh)
#   OBJ    where the finished pieces go, for darwin/userland/root26-darwin.sh (darwin/userland/env.sh: $IOS/obj)
#   LLVM   LLVM 21's bin folder (clang, ld64.lld, llvm-ar, llvm-nm, llvm-strip, llvm-install-name-tool, llvm-as);
#          default /usr/lib/llvm-21/bin (Ubuntu's llvm-21, clang-21 and lld-21 packages)
EXT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../darwin/userland/env.sh
source "$EXT_DIR/../darwin/userland/env.sh"
EXT=${EXT:-$XNUDEPS/external}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
mkdir -p "$EXT" "$OBJ"
# Mesa's code generators (isaspec's encode.py, ...) write declarations in Python's set order, which changes from one
# run to the next unless the string hash is fixed: with it fixed every build of the same sources is the same. (The
# phone's own builds were made without it: their generated encode.h orders some declarations differently -- the same
# code, laid out otherwise. Turnip built here with that build's encode.h is byte for byte the phone's.)
export PYTHONHASHSEED=0

ext_die() { echo "${0##*/}: $*" >&2; exit 1; }

# ext_need TOOL... : stop with where to get it when a tool is missing
ext_need() {
	local t
	for t in "$@"; do
		case $t in
			llvm) [ -x "$LLVM/clang" ] && [ -x "$LLVM/ld64.lld" ] && [ -x "$LLVM/llvm-nm" ] ||
				ext_die "no LLVM 21 in $LLVM (sudo apt install llvm-21 clang-21 lld-21, or LLVM=its bin folder)";;
			sdk) [ -d "$SDK/usr/include" ] ||
				ext_die "no iPhoneOS 16.5 SDK at $SDK (theos: https://github.com/theos/sdks -> \$THEOS/sdks/iPhoneOS16.5.sdk)";;
			ldid) [ -x "$LDID" ] || command -v "$LDID" > /dev/null ||
				ext_die "no ldid ($LDID): theos' toolchain has one, or LDID=FILE";;
			cargo) command -v cargo > /dev/null && rustup target list --installed 2>/dev/null | grep -qx aarch64-apple-ios ||
				ext_die "no Rust with the aarch64-apple-ios target (https://rustup.rs, then: rustup target add aarch64-apple-ios)";;
			*) command -v "$t" > /dev/null || ext_die "no $t on PATH (install it with your package manager)";;
		esac
	done
}

# ext_git URL COMMIT DIR [PATCH...]: DIR = a clone of URL at COMMIT with the patches applied (once; a clean
# checkout is patched again whenever the patches change). Only the one commit is fetched.
ext_git() {
	local url=$1 rev=$2 dir=$3; shift 3
	local stamp p sum
	sum=$( { echo "$rev"; for p in "$@"; do sha256sum < "$p"; done; } | sha256sum | cut -c1-16)
	stamp="$dir.patched"     # (beside the tree, not in it: Turnip's build id is the tree's git diff)
	if [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$sum" ]; then return 0; fi
	if [ ! -d "$dir/.git" ]; then
		rm -rf "$dir"; mkdir -p "$dir"
		git -C "$dir" init -q
		git -C "$dir" remote add origin "$url"
	fi
	# (EXT_GIT_HISTORY=1: the whole history with its tags, for Go, which stamps a version made from the nearest tag)
	if [ "${EXT_GIT_HISTORY:-0}" = 1 ]; then
		git -C "$dir" fetch -q --tags origin || ext_die "could not fetch $url"
	fi
	git -C "$dir" cat-file -e "$rev^{commit}" 2>/dev/null ||
		git -C "$dir" fetch -q --depth 1 origin "$rev" ||
		git -C "$dir" fetch -q --filter=blob:none origin ||
		ext_die "could not fetch $rev from $url"
	git -C "$dir" -c advice.detachedHead=false checkout -q -f "$rev"
	git -C "$dir" clean -q -fdx
	[ "$(git -C "$dir" rev-parse HEAD)" = "$rev" ] || ext_die "$dir is not at $rev"
	for p in "$@"; do
		git -C "$dir" apply "$p" || ext_die "$(basename "$p") does not apply to $url at $rev"
	done
	echo "$sum" > "$stamp"
	echo "  $(basename "$dir"): $url at ${rev:0:12}, $# patch(es)"
}

# ext_file URL SHA256 FILE: FILE downloaded once and checked
ext_file() {
	local url=$1 sum=$2 file=$3
	if [ ! -f "$file" ] || ! echo "$sum  $file" | sha256sum -c --quiet - 2>/dev/null; then
		mkdir -p "$(dirname "$file")"
		curl -sSL --fail -o "$file.part" "$url" || ext_die "could not download $url"
		echo "$sum  $file.part" | sha256sum -c --quiet - || { rm -f "$file.part"; ext_die "$url: wrong SHA-256"; }
		mv "$file.part" "$file"
	fi
}

# ext_venv DIR: a Python venv with Mesa's build tools at the versions the phone's build used
ext_venv() {
	local v=$1
	if [ ! -x "$v/bin/meson" ] || [ "$("$v/bin/meson" --version)" != 1.12.1 ]; then
		python3 -m venv "$v" || ext_die "python3 -m venv failed (sudo apt install python3-venv)"
		"$v/bin/pip" -q install meson==1.12.1 ninja==1.13.2 Mako==1.4.3 MarkupSafe==3.0.4 PyYAML==6.0.3 packaging==26.3 ||
			ext_die "pip could not install Mesa's build tools into $v"
	fi
	export PATH=$v/bin:$PATH
}

# ext_arm64e FILE: an arm64 Mach-O's header made arm64e with the pointer-authentication ABI (0x80000002): code linked by
# ld64.lld for arm64, loaded into iOS 27's arm64e processes (Documentation/darwin26-boot.md)
ext_arm64e() {
	python3 -c '
import struct, sys
with open(sys.argv[1], "r+b") as f:
    magic, cputype = struct.unpack("<II", f.read(8))
    assert magic == 0xfeedfacf and cputype == 0x0100000c, "not a thin arm64 Mach-O"
    f.write(struct.pack("<I", 0x80000002))' "$1"
}
