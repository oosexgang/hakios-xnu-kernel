# shellcheck shell=bash
# Layer 2: Android's side of the machine. darwin-launcher, the launcher (memory, processors, the panel, the touch
# screen, the clock, the heat), darwin-stub, which every Darwin process is, and a daemon for each device, each over
# Android's own service or HAL: the vibration motor, the Wi-Fi, the sound, the cameras, the GNSS receiver, the sensors,
# Bluetooth. Also what the image needs at boot (secilc, klog) and what installs it where DSU will not (dsuput). Built
# with Android's NDK and SDK; the kernel's tree is not needed (gsi/kernel has the headers both sides include).
layer_about() { echo "Android's side: the launcher darwin-launcher, darwin-stub, a daemon for each device"; }

layer_needs() {
	need "Android's NDK" gsi_ndk
	if [ "$GSI_IOS" = phone ]; then
		need "Rust's standard library for the phone, for darwin-setup: rustup target add aarch64-linux-android (RUSTC=FILE)" has_rust
	fi
	need "Android's SDK and a JDK, for the four daemons in Java" gsi_sdk
}

has_rust() {
	local lib
	lib=$("${RUSTC:-rustc}" --print sysroot) && ls "$lib"/lib/rustlib/aarch64-linux-android/lib/libstd-*.rlib > /dev/null
}

layer_build() { "$GSI/host/build.sh" "$D"; }
