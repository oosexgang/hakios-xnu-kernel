# shellcheck shell=bash
# Layer 2: Android's side of the machine. umk, the launcher (memory, processors, the panel, the touch screen, the clock,
# the heat), um-stub, which every Darwin process is, and a daemon for each device, each over Android's own service or HAL:
# the vibration motor, the Wi-Fi, the sound, the cameras, the GNSS receiver, the sensors, Bluetooth. Also what the image
# needs at boot (secilc, klog) and what installs it where DSU will not (dsuput). Built with Android's NDK and SDK; the
# kernel's tree is not needed (arch/um/kernel has the headers both sides include).
layer_about() { echo "Android's side: the launcher umk, um-stub, a daemon for each device"; }

layer_needs() {
	need "Android's NDK" um_ndk
	need "Android's SDK and a JDK, for the four daemons in Java" um_sdk
}

layer_build() { "$UM/host/build.sh" "$D"; }
