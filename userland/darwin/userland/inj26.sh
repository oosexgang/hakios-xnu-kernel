#!/usr/bin/env bash
# Our libraries for iOS 26/27, arm64e, into $OBJ (userland/darwin/userland/env.sh): the ones the kernel inserts into
# a few processes (etc/inject.conf of the small image), and the audio server's output device.
# BUILD: the iOS build they are for (23G90 = 26.6.2, 24B119 = 27.2); default: the unpacked IPSW's.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
# shellcheck source=../../../tools/compat.sh
source "$RN/../../tools/compat.sh"
BUILD=${BUILD:-$(python3 -c "import plistlib, sys; print(plistlib.load(open(sys.argv[1], 'rb'))['ProductBuildVersion'])" "$IOS/BuildManifest.plist")}
O=$OBJ
mkdir -p "$O" "$O/src"
cp "$US"/src/*.c "$O/src/"
cp "$US"/src/*.h "$O/src/"
rm -rf "$O/src/board"          # (a header that has moved since would be found here first)
cp -R "$US/src/board" "$O/src/"    # (the OpenGL bridge's headers; what is the kernel's too is userland/include/board/uapi: env.sh)
# SpringBoard's methods that are replaced, at the build's addresses: only those whose code was read and
# found to do the same as on 16.5 (inject_sb.c checks each against the address it expects and leaves a
# method alone otherwise).
#   -[SBLockdownManager _setupActivationState]: the activation state an int at +8, 2 = activated
#   -[SBSetupManager _setSetupRequiredReason:]: the reason kept at +8, 0 = no setup assistant
#   +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:]: 0 PNG, 1 ATX (ASTC, compressed on the processor),
#     3 JPEG, chosen by two flags of the device and the snapshot's opacity, as on 16.5
#   -[SBLockHardwareButton longPress:]: the side button's long press (Siri), given the gesture recognizer, as on 16.5
#   -[SBPolicyAggregator _allowsCapabilityPosterSwitcherWithExplanation:] (16.5's SBMainDisplayPolicyAggregator): a BOOL
#     and the explanation through its pointer, as on 16.5; on 27.2 the switcher is offered (DARWIN_POSTER_SWITCHER=1):
#     with PosterBoard a launch angel again (mkimage26.py) it opens, where 16.5's is black
SB_DEFS=()
case $BUILD in
23G90)	SB_ACTIVATION=0x22450fdc0 SB_SETUP=0x224675b68 SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' ;;
24B119)	SB_ACTIVATION=0x2274356b8 SB_SETUP=0x22757d3fc SB_SNAPSHOT_FORMAT=0x2b42c8d38 SB_LONG_PRESS=0x227922350 SB_POSTER=0x2272817c4 SB_DEFS=(-DDARWIN_IOS27) ;;   # 27.2: the reason at +0x38 now; the hook passes 0 on
*)	echo "inj26.sh: no SpringBoard addresses for $BUILD: those hooks will be left alone" >&2
	SB_ACTIVATION='' SB_SETUP='' SB_SNAPSHOT_FORMAT='' SB_LONG_PRESS='' SB_POSTER='' ;;
esac
[ -z "$SB_ACTIVATION" ] || sed_inplace -e "s/0x1c4bc8dfcUL/${SB_ACTIVATION}UL/" -e "s/0x1c4cdd3a4UL/${SB_SETUP}UL/" "$O/src/inject_sb.c"
[ -z "$SB_SNAPSHOT_FORMAT" ] || sed_inplace -e "s/0x1f1c91480UL/${SB_SNAPSHOT_FORMAT}UL/" "$O/src/inject_sb.c"
[ -z "$SB_LONG_PRESS" ] || sed_inplace -e "s/0x1c4f6ab44UL/${SB_LONG_PRESS}UL/" "$O/src/inject_sb.c"
[ -z "$SB_POSTER" ] || sed_inplace -e "s/0x1c507e0fcUL/${SB_POSTER}UL/" -e 's/"SBMainDisplayPolicyAggregator"/"SBPolicyAggregator"/' "$O/src/inject_sb.c"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libdarwin.dylib" "$O/src/inject.c"
# the status bar's clock past the hole punch: userland/components/statusbar/inject_statusbar.c (16.5's statusbar.c checks 16.5's addresses)
# SpringBoard's screen type for the canvas of the panel's shape: userland/components/screen/inject_screen.c
# (what it knows of each board, user_boards.h, is made from the device packages that are there now)
"$RN/../../tools/boards.py" gen --out "$O/boards" > /dev/null
$DYN "${SB_DEFS[@]}" -DDARWIN_POSTER_SWITCHER=1 -dynamiclib -install_name /darwin/lib/libdarwin-sb.dylib -framework CoreFoundation -framework IOKit -framework Foundation -framework CoreGraphics -framework UIKit -framework QuartzCore -lobjc -F"$SDK/System/Library/PrivateFrameworks" -weak_framework CMPhoto -o "$O/libdarwin-sb.dylib" "$O/src/inject_sb.c" -I"$O/boards" "$RN/../../userland/components/statusbar/inject_statusbar.c" "$RN/../../userland/components/screen/inject_screen.c" "$RN/userland/heic_vt.c"
# Camera.app's preview given a size where AVFoundation leaves it none (userland/components/camera/src/inject_camera_app.c)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-camapp.dylib -framework CoreFoundation -lobjc -o "$O/libdarwin-camapp.dylib" "$RN/../../userland/components/camera/src/inject_camera_app.c"
# (libdarwin-statusbar.dylib, in every application, also names an uncaught exception on the console: userland/darwin/userland/uncaught.c,
# and has HEIC pictures decoded by VideoToolbox rather than its tile decoder, which fails here: userland/darwin/userland/heic_vt.c --
# in SpringBoard too, through libdarwin-sb.dylib), and has CoreBluetooth's barrier wait 100 ms at most, not for ever for
# a bluetoothd that does not answer (userland/darwin/userland/cb_barrier.c: Settings stopped as it went to the background)
# the App Store's SAP (Mescal) signature, made by sapd on the phone (tools/sapd), and the storefront it answers with
# (userland/components/apple-id/src/inject_mescal.m and inject_store.c; root26-darwin.sh STOREFRONT=1 injects them into the store daemons)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-mescal.dylib -framework Foundation -lobjc -fobjc-arc -o "$O/libdarwin-mescal.dylib" "$RN/../../userland/components/apple-id/src/inject_mescal.m"
# ... and the one keychain class Apple ID sign-in cannot store on a phone with no passcode
# (userland/components/apple-id/src/inject_kc.c, 16.5's: it needs the prefix's MSHookFunction; root26-darwin.sh SIGNIN=1)
$DYN -O2 -fblocks -dynamiclib -install_name /darwin/lib/libdarwin-kc.dylib -framework CoreFoundation \
	-framework Security -lobjc -o "$O/libdarwin-kc.dylib" "$RN/../../userland/components/apple-id/src/inject_kc.c"
$DYN -fblocks -dynamiclib -install_name /darwin/lib/libdarwin-store.dylib -framework CoreFoundation -lobjc -lc++abi -framework Foundation -o "$O/libdarwin-store.dylib" "$RN/../../userland/components/apple-id/src/inject_store.c"
# hactivation: inside mobileactivationd, make MobileGestalt read as a development-fused part so the daemon
# short-circuits activation state to "Activated" (ported from 16.5; unblocked the App Store there). The
# never-set-up device is otherwise Unactivated, which a real browsing iPhone never is. (root26 INJECT_MORE)
$DYN -fblocks -dynamiclib -install_name /darwin/lib/libdarwin-mad.dylib -framework CoreFoundation -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libdarwin-mad.dylib" "$RN/../../userland/components/apple-id/src/inject_mad.c"
# fairplayd.H2 declines to serve FairPlay on this SEP-less device and exits at once, so an AMS thread
# blocks for ever on a FairPlay MIG RPC and the App Store bootstrap stalls behind it. Injected into
# fairplayd.H2 (root26 STOREFRONT), this takes com.apple.fairplayd over and answers every routine with
# a MIG error, so every AMS FairPlay call fails fast and the catalog proceeds
# (userland/components/apple-id/first-generation/inject_fairplay.c).
$DYN -fblocks -dynamiclib -install_name /darwin/lib/libdarwin-fairplay.dylib -framework CoreFoundation -framework IOKit -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libdarwin-fairplay.dylib" "$RN/../../userland/components/apple-id/first-generation/inject_fairplay.c"
# the layer tree of any application on the notification com.darwin.layers (rwtouch notify): inject_sb.c alone, which in a
# program that is not SpringBoard does only that (root26-darwin.sh LAYERS="NAME ...")
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-layers.dylib -framework CoreFoundation -framework IOKit -lobjc -o "$O/libdarwin-layers.dylib" "$O/src/inject_sb.c"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-statusbar.dylib -framework CoreFoundation -framework IOKit -lobjc -F"$SDK/System/Library/PrivateFrameworks" -weak_framework CMPhoto -o "$O/libdarwin-statusbar.dylib" -I"$O/boards" "$RN/../../userland/components/statusbar/inject_statusbar.c" "$RN/userland/uncaught.c" "$RN/userland/heic_vt.c" "$RN/userland/cb_barrier.c"
# the audio server's output device (AudioServerPlugIn, arm64e: the audio server is): the speaker route and its
# volume, Control Center's slider included; the samples go to /dev/darwin-audio when the kernel has it
$DYN -DDARWIN_IOS27 -bundle -framework CoreFoundation -o "$O/DarwinAudio" "$RN/../../userland/components/audio/audio_plugin.c"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-app.dylib -lobjc -o "$O/libdarwin-app.dylib" "$O/src/inject_app.c"
# the tweak loader of the package manager's prefix (userland/components/tweaks/inject_tweaks.c, as on 16.5): SpringBoard's library
# opens it when there is a /var/jb (inject_sb.c, load_tweaks), and etc/inject.conf names it for Settings
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-tweaks.dylib -framework CoreFoundation -lobjc -o "$O/libdarwin-tweaks.dylib" "$RN/../../userland/components/tweaks/inject_tweaks.c"
# ... and a tweak to check that path with (userland/components/tweaks/tweak_test.c: Settings, hooked through ElleKit)
$DYN -dynamiclib -install_name /var/jb/usr/lib/TweakInject/darwin-tweaktest.dylib -lobjc -o "$O/darwin-tweaktest.dylib" "$RN/../../userland/components/tweaks/tweak_test.c"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-console.dylib -o "$O/libdarwin-console.dylib" "$RN/userland/console_log.c"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-poster.dylib -framework CoreFoundation -lobjc -o "$O/libdarwin-poster.dylib" "$RN/../../userland/components/wallpaper/inject_poster.c"
# (WALLPAPER_PNG=FILE: that picture built into it, shown over the poster: inject_wallpaper.m's own_picture)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-wallpaper.dylib -framework Foundation -framework QuartzCore -framework CoreGraphics -lobjc \
	${WALLPAPER_PNG:+-Wl,-sectcreate,__DATA,__darwin_wall,"$WALLPAPER_PNG"} -o "$O/libdarwin-wallpaper.dylib" "$RN/../../userland/components/wallpaper/inject_wallpaper.m"
# Setup: its Wi-Fi pane left out while the phone has no Wi-Fi (src: userland/darwin/userland/inject_setup.c)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-setup.dylib -lobjc -o "$O/libdarwin-setup.dylib" "$RN/userland/inject_setup.c"
# BlueTool: bluetoothd's "boot" and "init" answered by what the kernel did with the WCN6750's Bluetooth
# (userland/darwin/userland/inject_bluetool.c)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-bluetool.dylib -o "$O/libdarwin-bluetool.dylib" "$RN/userland/inject_bluetool.c"
# the Dynamic Island in SpringBoard: MobileGestalt's DeviceSupportsDynamicIsland answered yes, the island drawn black and
# placed round the camera's hole (userland/components/island/inject_island.c)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-island.dylib -framework CoreFoundation -framework IOKit -lobjc -Wl,-undefined,dynamic_lookup -o "$O/libdarwin-island.dylib" "$RN/../../userland/components/island/inject_island.c"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-backlight.dylib -framework CoreFoundation -lobjc -o "$O/libdarwin-backlight.dylib" "$RN/../../userland/components/brightness/inject_backlight.c"
# the flashlight and the camera in cameracaptured, iOS 27's camera daemon: the kernel's /dev/darwin-torch and
# /dev/darwin-camera (userland/components/camera/src/inject_capture.c; the capture device and its picture processor are 16.5's,
# userland/components/camera/src/camera_device.c and camera_isp.c, with the iPhone 11's formats: DARWIN_IOS27)
$DYN -O2 -DDARWIN_IOS27 -dynamiclib -install_name /darwin/lib/libdarwin-capture.dylib -framework CoreFoundation \
	-framework CoreMedia -framework CoreVideo -framework IOSurface -lobjc -o "$O/libdarwin-capture.dylib" \
	"$RN/../../userland/components/camera/src/inject_capture.c" "$RN/../../userland/components/camera/src/camera_device.c" "$RN/../../userland/components/camera/src/camera_isp.c"
# locationd's Mescal signer given up before it waits on fairplayd for good (userland/components/location/inject_locationd.c)
$DYN -dynamiclib -install_name /darwin/lib/liblocationd-silo.dylib -lobjc -o "$O/liblocationd-silo.dylib" "$RN/../../userland/components/location/inject_locationd.c"
# the brightness slider and Auto-Brightness to the kernel's hw.backlight (any device: userland/components/brightness/inject_brightness.c)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-brightness.dylib -framework CoreFoundation -lobjc -o "$O/libdarwin-brightness.dylib" "$RN/../../userland/components/brightness/inject_brightness.c"
# Weather's saved state written in the order it is read (WeatherCore's AppConfiguration and five pieces of
# Weather's forecasts), so it reads back at launch with the city's sky (24B119 only: userland/darwin/userland/inject_weather.c
# checks every word first and leaves another build alone)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-weather.dylib -o "$O/libdarwin-weather.dylib" "$RN/userland/inject_weather.c"
# gpsd's GNSS device, in place of the iPhone 11's libolaf on the baseband's PCIe (userland/components/location/gnss_device.cpp: C++,
# gnss::Device's 62-slot vtable; linked two-level to the two system libraries whose calls it interposes in gpsd)
${DYN/xnu-clang/xnu-clang++} -std=c++17 -fvisibility=hidden -dynamiclib -install_name /darwin/lib/libdarwin-gnss.dylib \
	-o "$O/libdarwin-gnss.dylib" "$RN/../../userland/components/location/gnss_device.cpp" "$RN/../../userland/components/location/tbd/libPCITransport.tbd" \
	"$RN/../../userland/components/location/tbd/libTelephonyUtilDynamic.tbd"
# locationd: a dead client's registration, CoreGPS's transport choice, a nil bundle path, fairplayd's lookup, the
# compass and the device's motion on the application processor, the phone's step counter
# (userland/components/location/inject_locationd_gnss.c; linked two-level to CoreGPS for the one Swift function it replaces)
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-locationd.dylib -framework CoreFoundation -o "$O/libdarwin-locationd.dylib" \
	"$RN/../../userland/components/location/inject_locationd_gnss.c" "$RN/../../userland/components/location/tbd/CoreGPS.tbd"
# cellular telemetry + CoreTelephony / MobileGestalt / SpringBoard status bar bridge (libhakios_cellular.a)
RUSTC_BIN=${RUSTC:-$(command -v rustc || true)}
CARGO_BIN=${CARGO:-$(command -v cargo || true)}
if [ -z "$RUSTC_BIN" ] && [ -x "$RN/../../../rust/bin/rustc" ]; then
	RUSTC_BIN=$RN/../../../rust/bin/rustc
	CARGO_BIN=$RN/../../../rust/bin/cargo
elif [ -z "$RUSTC_BIN" ] && [ -x "$RN/../../../../rust/bin/rustc" ]; then
	RUSTC_BIN=$RN/../../../../rust/bin/rustc
	CARGO_BIN=$RN/../../../../rust/bin/cargo
fi
RUST_VENDOR=""
[ -n "$RUSTC_BIN" ] && RUST_VENDOR=$("$RUSTC_BIN" --print sysroot)/lib/rustlib/src/rust/library/vendor
if [ -n "$CARGO_BIN" ] && [ -d "$RUST_VENDOR" ] && [ -f "$RN/../../rust/Cargo.toml" ]; then
	RUST_CELL_TARGET=arm64e-apple-ios
	[ "${DARWIN_LLD:-0}" = 1 ] && RUST_CELL_TARGET=aarch64-apple-ios
	IPHONEOS_DEPLOYMENT_TARGET=16.0 PATH="$(dirname "$CARGO_BIN"):$PATH" RUSTC="$RUSTC_BIN" \
		"$CARGO_BIN" build --offline --release \
		--manifest-path "$RN/../../rust/Cargo.toml" --target-dir "$O/rust" \
		--target "$RUST_CELL_TARGET" -Z build-std=core,alloc,std,panic_abort \
		--config 'source.crates-io.replace-with="rust-src"' --config "source.rust-src.directory=\"$RUST_VENDOR\"" \
		-p hakios-cellular
	$DYN -fobjc-arc -fblocks -dynamiclib -install_name /darwin/lib/libdarwin-cellular.dylib \
		-framework CoreFoundation -framework Foundation -framework IOKit -lobjc -Wl,-undefined,dynamic_lookup \
		-o "$O/libdarwin-cellular.dylib" \
		"$RN/../../userland/components/cellular/inject_cellular.m" \
		"$O/rust/$RUST_CELL_TARGET/release/libhakios_cellular.a"
fi
for f in "$O"/*.dylib "$O/DarwinAudio"; do
	pac_strip "$f"
	"$LDID" -S "$f"
	echo "  $(basename "$f"): $(file -b "$f" | cut -c1-60)"
done
# HackiOS AuthStore daemon & unified compatibility library (hacki-oss-distributions)
"$RN/../../userland/components/apple-id/authstore/build.sh" "$O"
