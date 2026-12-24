#!/bin/bash
# Darwin arch/um: darwin-sfshow (SfShow.java, sfshow.c), the panel through a layer of SurfaceFlinger's: OUT/darwin-sfshow.dex
# for app_process, OUT/libdarwin-sfshow.so its native side. The Android SDK's newest platform (android.jar) and
# build-tools (d8), and a JDK's javac; the NDK's clang.
#
#   OUT=... gsi/daemons/sfshow/build.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../../sdk.sh
source "$HERE/../../sdk.sh"
um_ndk
um_sdk
OUT=${OUT:?OUT: the directory to put them in}
"$NDK_BIN/clang" --target=aarch64-linux-android29 -shared -fPIC -O2 -g -Wall -Wextra -o "$OUT/libdarwin-sfshow.so" \
	"$HERE/sfshow.c" -landroid -lnativewindow
um_dex "$OUT/darwin-sfshow.dex" "$HERE/SfShow.java"
