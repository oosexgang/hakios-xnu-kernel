#!/usr/bin/env bash
# The cross compiler for iOS's side of the GSI, made once into $XNUDEPS (makedefs/env.sh): xnu-clang, the Mach-O tools
# and the SDK's links. Nothing is downloaded; theos and, on macOS, Xcode are used as they are.
#
#   makedefs/toolchain.sh          TOOLCHAIN=apple (macOS's default), cctools (theos') or llvm
set -euo pipefail
# shellcheck source=env.sh
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
K=$DARWIN_KERNEL
BD=$K/deps
HOST_OS=$(uname -s)
log() { echo "toolchain.sh: $*"; }
die() { echo "toolchain.sh: $*" >&2; exit 1; }
link() { [ "$(readlink "$2" 2>/dev/null)" = "$1" ] || ln -sfn "$1" "$2"; }

CCTOOLS=$THEOS/toolchain/linux/iphone/bin
mkdir -p "$XNUDEPS/host/bin" "$XNUDEPS/sdk/Platforms/iPhoneOS.platform"
if [ "$HOST_OS" = Darwin ]; then
	PYTHON3=${PYTHON3:-$(command -v python3.12 || command -v python3)}
	link "$PYTHON3" "$XNUDEPS/host/bin/python3"
	TOOLCHAIN=${TOOLCHAIN:-apple}
	if [ -z "${XNU_CLANG_DIR:-}" ]; then
		if [ "$TOOLCHAIN" = llvm ]; then
			XNU_CLANG_DIR=$(brew --prefix llvm 2>/dev/null)/bin
		else
			XNU_CLANG_DIR=$(dirname "$(/usr/bin/xcrun --find clang)")
		fi
	fi
	DARWIN_SDK=${DARWIN_SDK:-$(/usr/bin/xcrun --sdk iphoneos --show-sdk-path)}
else
	XNU_CLANG_DIR=${XNU_CLANG_DIR:-/usr/bin}
	DARWIN_SDK=${DARWIN_SDK:-$THEOS/sdks/iPhoneOS16.5.sdk}
	if [ -z "${TOOLCHAIN:-}" ]; then
		if [ -x "$CCTOOLS/ld" ]; then TOOLCHAIN=cctools; else TOOLCHAIN=llvm; fi
	fi
fi
[ -d "$DARWIN_SDK/usr/include" ] || die "no iPhoneOS SDK at $DARWIN_SDK (theos' sdks/, or DARWIN_SDK=DIR)"

cd "$XNUDEPS"
link "$BD/hostinc" hostinc
for t in codesign install plutil sw_vers xcrun; do link "$BD/host/bin/$t" "host/bin/$t"; done
link "$K/host/xnu-clang" host/bin/xnu-clang
link xnu-clang host/bin/xnu-clang++
# the clang it runs, kept for what is built with it later
echo "$XNU_CLANG_DIR" > host/clang-dir

case $TOOLCHAIN in
apple)
	[ "$HOST_OS" = Darwin ] || die "TOOLCHAIN=apple is only available on macOS"
	for t in nm otool strip lipo libtool install_name_tool; do
		tool=$(/usr/bin/xcrun --sdk iphoneos --find "$t") || die "Xcode does not provide $t"
		link "$tool" "host/bin/$t"
	done
	tool=$(/usr/bin/xcrun --sdk iphoneos --find ld) || die "Xcode does not provide ld"
	link "$tool" host/bin/ld64
	;;
cctools)
	[ -x "$CCTOOLS/ld" ] || die "TOOLCHAIN=cctools: no theos toolchain in $THEOS"
	for t in nm otool strip lipo libtool install_name_tool; do link "$CCTOOLS/$t" "host/bin/$t"; done
	link "$CCTOOLS/ld" host/bin/ld64
	;;
llvm)
	[ -x "$XNU_CLANG_DIR/ld64.lld" ] || die "TOOLCHAIN=llvm: no ld64.lld in $XNU_CLANG_DIR (XNU_CLANG_DIR=DIR)"
	for t in nm otool strip lipo install-name-tool; do
		[ -x "$XNU_CLANG_DIR/llvm-$t" ] || die "TOOLCHAIN=llvm: no llvm-$t in $XNU_CLANG_DIR"
		link "$XNU_CLANG_DIR/llvm-$t" "host/bin/${t//-/_}"
	done
	link "$K/host/llvm/libtool" host/bin/libtool
	link "$K/host/llvm/ld" host/bin/ld64
	;;
*) die "TOOLCHAIN is apple, cctools or llvm, not $TOOLCHAIN" ;;
esac

if [ ! -d "$XNU_SDK_PATH/usr/include" ]; then
	log "making the SDK: links to $DARWIN_SDK"
	rm -rf "$XNU_SDK_PATH"
	if [ "$HOST_OS" = Darwin ]; then
		mkdir -p "$XNU_SDK_PATH/usr"
		for f in "$DARWIN_SDK"/*; do
			[ "$(basename "$f")" = usr ] || ln -s "$f" "$XNU_SDK_PATH/"
		done
		for f in "$DARWIN_SDK"/usr/*; do
			[ "$(basename "$f")" = local ] || ln -s "$f" "$XNU_SDK_PATH/usr/"
		done
	else
		cp -rs "$(cd "$DARWIN_SDK" && pwd)" "$XNU_SDK_PATH"
	fi
fi
log "ready: $XNUDEPS/host/bin/xnu-clang"
