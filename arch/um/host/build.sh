#!/bin/bash
# Darwin arch/um: what a phone runs beside the kernel's image (link.sh), Android's side of the machine. Into OUT (default
# arch/um/host/build):
#   umk         the launcher (an Android executable)
#   um-stub     the stub every process of the system starts as (arch/um/stub)
#   secilc      the GSI's SELinux compiler, which leaves out what a vendor's policy names and the GSI lacks
#               (arch/um/gsi/secilc.c; arch/um/gsi/mkgsi.sh puts it in the image)
#   klog        the kernel's log into /metadata/darwin, the GSI's boot read after it (arch/um/gsi/klog.c; in the image)
#   dsuput      the GSI into DSU's place where /data is not on device-mapper and gsid refuses (arch/um/gsi/dsuput.c;
#               run on the phone's own Android, as root)
#   darwin-hapticd  the vibration motor's host, which umk starts (arch/um/hapticd; it opens the system's
#               libbinder_ndk itself, so it is one of the two of these linked dynamically)
#   darwin-wifid  the Wi-Fi's host, which umk starts (arch/um/wifid; the other: the Wi-Fi HAL is a binder service too)
#   darwin-audiod  the sound's host, which umk starts (arch/um/audiod; linked to the system's libaaudio, which is the
#               NDK's and on every Android since 8.1)
#   darwin-camerad  the cameras' host, which umk starts (arch/um/camerad; the camera NDK's libcamera2ndk and
#               libmediandk, and libbinder_ndk opened itself)
#   darwin-standin  what Android's native services ask of its framework, where none runs (arch/um/standin; it opens
#               libbinder_ndk itself); init starts it in the GSI
#   darwin-sensord.dex  the sensors' host, which umk runs with app_process (arch/um/sensord; android.jar, d8, javac)
#   darwin-gnssd.dex  the GNSS receiver's host, which umk runs with app_process (arch/um/gnssd; android.jar, d8, javac)
#   darwin-btd.dex  the Bluetooth controller's host, which umk runs with app_process (arch/um/btd; android.jar, d8, javac)
#   darwin-sfshow.dex, libdarwin-sfshow.so  the panel through a layer of SurfaceFlinger's where there is no DRM device,
#               which umk starts with app_process (arch/um/sfshow; the Android SDK's android.jar and d8, and javac)
#
#   arch/um/host/build.sh [OUT]
#
# The NDK and, for the four .dex, the SDK and a JDK, as arch/um/sdk.sh finds them. What these share with the kernel is in
# arch/um/kernel (um_boot.h, um_user.h, a header a device), so neither the kernel's tree nor its library is needed.
# Documentation/um.md has the rest.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../sdk.sh
source "$HERE/../sdk.sh"
um_ndk
CC=$NDK_BIN/clang
UM=$HERE/../kernel
OUT=$(mkdir -p "${1:-$HERE/build}" && cd "${1:-$HERE/build}" && pwd)

"$CC" --target=aarch64-linux-android29 -static -O2 -g -Wall -Wextra -Wno-unused-parameter -fno-stack-protector \
	-I "$UM" -DUMK_BUILT="$(date +%s)" -o "$OUT/umk" "$HERE/launcher.c" "$HERE/display.c" "$HERE/input.c" \
	"$HERE/tree.c" "$HERE/image.c" "$HERE/fault.c" "$HERE/clock.c" "$HERE/screen.c" "$HERE/say.c" "$HERE/thermal.c"

"$CC" --target=aarch64-linux-android29 -static -O2 -Wall -Wextra -o "$OUT/secilc" "$HERE/../gsi/secilc.c"
"$CC" --target=aarch64-linux-android29 -static -O2 -Wall -Wextra -o "$OUT/dsuput" "$HERE/../gsi/dsuput.c"
"$CC" --target=aarch64-linux-android29 -static -O2 -Wall -Wextra -I "$UM" -I "$HERE" -o "$OUT/klog" \
	"$HERE/../gsi/klog.c" "$HERE/display.c" "$HERE/screen.c" "$HERE/say.c"

"$CC" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$UM" -o "$OUT/darwin-hapticd" \
	"$HERE/../hapticd/hapticd.c" -ldl
"$CC" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$UM" -o "$OUT/darwin-wifid" \
	"$HERE/../wifid/"{wifid,hal,station,country}.c -ldl
"$CC" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$UM" -o "$OUT/darwin-audiod" \
	"$HERE/../audiod/audiod.c" -laaudio -lm
"$CC" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -o "$OUT/darwin-standin" "$HERE/../standin/standin.c" -ldl
"$CC" --target=aarch64-linux-android29 -O2 -g -Wall -Wextra -I "$UM" -o "$OUT/darwin-camerad" \
	"$HERE/../camerad/camerad.c" -lcamera2ndk -lmediandk -ldl

for part in sfshow gnssd sensord btd stub; do
	OUT=$OUT "$HERE/../$part/build.sh"
done
echo "build.sh: $OUT: umk um-stub secilc dsuput klog darwin-hapticd darwin-wifid darwin-audiod darwin-standin darwin-camerad darwin-gnssd.dex darwin-sensord.dex darwin-btd.dex darwin-sfshow.dex" \
	"libdarwin-sfshow.so"
