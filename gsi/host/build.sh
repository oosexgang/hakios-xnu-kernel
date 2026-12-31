#!/bin/bash
# Darwin GSI: what a phone runs beside the kernel's image (link.sh), Android's side of the machine. Into OUT (default
# gsi/host/build):
#   darwin-launcher the launcher (an Android executable)
#   darwin-stub the stub every process of the system starts as (gsi/stub)
#   darwin-place keeps the threads that make a frame on the fast cores (gsi/host/place.c); start.sh starts it
#   secilc      the GSI's SELinux compiler, which leaves out what a vendor's policy names and the GSI lacks
#               (gsi/image/secilc.c; gsi/image/mkgsi.sh puts it in the image)
#   klog        the kernel's log into /metadata/darwin, the GSI's boot read after it (gsi/image/klog.c; in the image)
#   dsuput      the GSI into DSU's place where /data is not on device-mapper and gsid refuses (gsi/image/dsuput.c;
#               run on the phone's own Android, as root)
#   darwin-hapticd  the vibration motor's host, which darwin-launcher starts (gsi/daemons/hapticd; it opens the system's
#               libbinder_ndk itself, so it is one of the two of these linked dynamically)
#   darwin-wifid  the Wi-Fi's host, which darwin-launcher starts (gsi/daemons/wifid; the other: the Wi-Fi HAL is a binder service too)
#   darwin-audiod  the sound's host, which darwin-launcher starts (gsi/daemons/audiod; linked to the system's libaaudio, which is the
#               NDK's and on every Android since 8.1)
#   darwin-camerad  the cameras' host, which darwin-launcher starts (gsi/daemons/camerad; the camera NDK's libcamera2ndk and
#               libmediandk, and libbinder_ndk opened itself)
#   darwin-standin  what Android's native services ask of its framework, where none runs (gsi/daemons/standin; it opens
#               libbinder_ndk itself); init starts it in the GSI
#   darwin-sensord.dex  the sensors' host, which darwin-launcher runs with app_process (gsi/daemons/sensord; android.jar, d8, javac)
#   darwin-gnssd.dex  the GNSS receiver's host, which darwin-launcher runs with app_process (gsi/daemons/gnssd; android.jar, d8, javac)
#   darwin-btd.dex  the Bluetooth controller's host, which darwin-launcher runs with app_process (gsi/daemons/btd; android.jar, d8, javac)
#   darwin-sfshow.dex, libdarwin-sfshow.so  the panel through a layer of SurfaceFlinger's where there is no DRM device,
#               which darwin-launcher starts with app_process (gsi/daemons/sfshow; the Android SDK's android.jar and d8, and javac)
#
#   darwin-setup, darwin-installer, darwin-fetch.dex  (GSI_IOS=phone) iOS put onto the phone by the phone itself, its screen and
#               its way to Apple's server (gsi/setup; rustc)
#
#   gsi/host/build.sh [OUT]
#
# The NDK and, for the four .dex, the SDK and a JDK, as gsi/sdk.sh finds them. What these share with the kernel is in
# gsi/kernel (gsi_boot.h, gsi_user.h, a header a device), so neither the kernel's tree nor its library is needed.
# doc/gsi/gsi-internals.md has the rest.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../sdk.sh
source "$HERE/../sdk.sh"
gsi_ndk
CC=("$NDK_BIN/clang" "${GSI_PATHS[@]}")
GSI=$HERE/../kernel
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)

"${CC[@]}" --target=aarch64-linux-android29 -static -O2 -g -Wall -Wextra -Wno-unused-parameter -fno-stack-protector \
	-I "$GSI" -DLAUNCHER_BUILT="$(date +%s)" -o "$OUT/darwin-launcher" \
	"$HERE/"{launcher,hosts,tree,image,fault,display,screen,input,clock,thermal,say}.c

"${CC[@]}" --target=aarch64-linux-android29 -static -O2 -Wall -Wextra -o "$OUT/secilc" "$HERE/../image/secilc.c"
RUSTC_BIN=${RUSTC:-$(command -v rustc || true)}
if [ -z "$RUSTC_BIN" ] && [ -x "$HERE/../../rust/bin/rustc" ]; then
	RUSTC_BIN=$HERE/../../rust/bin/rustc
elif [ -z "$RUSTC_BIN" ] && [ -x "$HERE/../../../rust/bin/rustc" ]; then
	RUSTC_BIN=$HERE/../../../rust/bin/rustc
fi
if [ -n "$RUSTC_BIN" ] && "$RUSTC_BIN" --print target-libdir --target aarch64-linux-android > /dev/null 2>&1; then
	"$RUSTC_BIN" --edition 2024 -O -D warnings --target aarch64-linux-android \
		-C linker="$NDK_BIN/aarch64-linux-android29-clang" -C strip=symbols \
		"$HERE/../../rust/crates/darwin-place/src/main.rs" -o "$OUT/darwin-place"
else
	"${CC[@]}" --target=aarch64-linux-android29 -static -O2 -Wall -Wextra -o "$OUT/darwin-place" "$HERE/place.c"
fi
"${CC[@]}" --target=aarch64-linux-android29 -static -O2 -Wall -Wextra -o "$OUT/dsuput" "$HERE/../image/dsuput.c"
"${CC[@]}" --target=aarch64-linux-android29 -static -O2 -Wall -Wextra -I "$GSI" -I "$HERE" -o "$OUT/klog" \
	"$HERE/../image/klog.c" "$HERE/display.c" "$HERE/screen.c" "$HERE/say.c"

"${CC[@]}" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$GSI" -o "$OUT/darwin-hapticd" \
	"$HERE/../daemons/hapticd/hapticd.c" -ldl
"${CC[@]}" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$GSI" -o "$OUT/darwin-wifid" \
	"$HERE/../daemons/wifid/"{wifid,hal,station,country}.c -ldl
if [ -n "$RUSTC_BIN" ] && "$RUSTC_BIN" --print target-libdir --target aarch64-linux-android > /dev/null 2>&1; then
	MODEM_TARGET_DIR=${CARGO_TARGET_DIR:-"$HERE/../../rust/target"}
	CARGO_BIN=$(dirname "$RUSTC_BIN")/cargo
	"$CARGO_BIN" build --offline --manifest-path "$HERE/../../rust/Cargo.toml" -p darwin-modemd \
		--target aarch64-linux-android --release --target-dir "$MODEM_TARGET_DIR" \
		--config "target.aarch64-linux-android.linker=\"$NDK_BIN/aarch64-linux-android29-clang\""
	cp "$MODEM_TARGET_DIR/aarch64-linux-android/release/darwin-modemd" "$OUT/darwin-modemd"
else
	echo "build.sh: rustc with aarch64-linux-android target is required for darwin-modemd" >&2
	exit 1
fi
"${CC[@]}" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$GSI" -o "$OUT/darwin-audiod" \
	"$HERE/../daemons/audiod/audiod.c" -laaudio -lm
"${CC[@]}" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -o "$OUT/darwin-standin" "$HERE/../daemons/standin/standin.c" -ldl
"${CC[@]}" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$GSI" -o "$OUT/darwin-camerad" \
	"$HERE/../daemons/camerad/camerad.c" -lcamera2ndk -lmediandk -ldl

if [ "${GSI_IOS:-image}" = phone ]; then
	"${CC[@]}" --target=aarch64-linux-android29 -static -O2 -g -Wall -Wextra -DBUILT="$(date +%s)" -I "$GSI" -I "$HERE" \
		-o "$OUT/darwin-installer" "$HERE/../setup/screen/"{installer,net,dhcp,phone,ui}.c "$HERE/"{display,input,say}.c -lm
	"$HERE/../setup/build.sh" phone "$OUT/darwin-setup"
	gsi_sdk
	gsi_dex "$OUT/darwin-fetch.dex" "$HERE/../setup/fetch/Fetch.java"
fi

for part in daemons/{sfshow,gnssd,sensord,btd} stub; do
	OUT=$OUT "$HERE/../$part/build.sh"
done
echo "build.sh: $OUT: darwin-launcher darwin-stub darwin-place secilc dsuput klog darwin-hapticd darwin-wifid darwin-modemd darwin-audiod darwin-standin darwin-camerad darwin-gnssd.dex darwin-sensord.dex darwin-btd.dex darwin-sfshow.dex" \
	"libdarwin-sfshow.so"
