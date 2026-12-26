# shellcheck shell=bash
# Where Android's NDK and SDK are, on Linux and on a Mac; sourced by the builds of the GSI's Android side, which ask for
# what they need:
#
#   gsi_ndk    NDK, and its clang's directory NDK_BIN (GSI_PATHS: for each of its compiles): ANDROID_NDK (or ANDROID_NDK_HOME), else the newest one under the
#              SDK's ndk/
#   gsi_sdk    JAR (the newest platform's android.jar) and D8 (the newest build-tools'), and that there is a javac
#
# Each says what is missing and where it was looked for, and returns 1. Nothing is downloaded: sdkmanager "ndk;VERSION"
# "platforms;android-36" "build-tools;36.0.0" puts them there, or Android Studio.

# the directories an SDK is in, one a line: ANDROID_HOME's first, then Android Studio's own on Linux and on a Mac
gsi_sdk_places() {
	local d
	for d in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" "$HOME/Android/Sdk" "$HOME/Library/Android/sdk"; do
		[ -z "$d" ] || printf '%s\n' "$d"
	done
}

# newest GLOB...: the last by version of the paths there are (the version is a directory's name: r26 before r27, 34.0.0
# before 100.0.0); nothing if there is none
gsi_newest() {
	local p found=()
	for p in "$@"; do [ ! -e "$p" ] || found+=("$p"); done
	[ "${#found[@]}" = 0 ] || printf '%s\n' "${found[@]}" | sort -V | tail -1
}

gsi_ndk() {
	local sdk host
	NDK=${ANDROID_NDK:-${ANDROID_NDK_HOME:-}}
	while [ -z "$NDK" ] && IFS= read -r sdk; do
		NDK=$(gsi_newest "$sdk"/ndk/*)
	done < <(gsi_sdk_places)
	if [ -z "$NDK" ]; then
		echo "Android's NDK is needed: ANDROID_NDK=DIR, or one in ndk/ of $(gsi_sdk_places | tr '\n' ' ')" >&2
		return 1
	fi
	# (one directory of programs a machine: linux-x86_64, or darwin-x86_64, which holds both of a Mac's processors')
	host=$(gsi_newest "$NDK"/toolchains/llvm/prebuilt/"$(uname -s | tr '[:upper:]' '[:lower:]')"-*)
	NDK_BIN=$host/bin
	if [ -z "$host" ] || [ ! -x "$NDK_BIN/clang" ]; then
		echo "$NDK is no NDK for this machine: no toolchains/llvm/prebuilt/$(uname -s | tr '[:upper:]' '[:lower:]')-*/bin/clang" >&2
		return 1
	fi
	# (no path of this machine's in what goes to others: the repository's files by their places in it)
	GSI_PATHS=(-ffile-prefix-map="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/=" -ffile-prefix-map="$NDK/=ndk/" -fdebug-compilation-dir=.)
	export NDK NDK_BIN
}

gsi_sdk() {
	local sdk
	JAR='' D8=''
	while { [ -z "$JAR" ] || [ -z "$D8" ]; } && IFS= read -r sdk; do
		JAR=$(gsi_newest "$sdk"/platforms/android-*/android.jar)
		D8=$(gsi_newest "$sdk"/build-tools/*/d8)
	done < <(gsi_sdk_places)
	if [ -z "$JAR" ] || [ -z "$D8" ]; then
		echo "Android's SDK is needed, a platform (android.jar) and build-tools (d8): ANDROID_HOME=DIR, or in" \
		    "$(gsi_sdk_places | tr '\n' ' ')" >&2
		return 1
	fi
	# (a Mac has a javac that only says there is none)
	if ! javac -version > /dev/null 2>&1; then
		echo "a JDK's javac is needed (JDK 11 or newer)" >&2
		return 1
	fi
	export JAR D8
}

# gsi_dex OUT SOURCE...: the Java SOURCEs into the dex OUT, for app_process on Android 10 and newer. The framework's hidden
# HIDL classes some use are declared by gnssd/stubs/ for the compiler alone: app_process has the framework's own.
gsi_dex() {
	local out=$1 work
	shift
	work=$(mktemp -d)
	javac --release 11 -Xlint:-options -cp "$JAR" -d "$work" "$@" &&
		"$D8" --min-api 29 --lib "$JAR" --output "$work" "$work"/darwin/*.class &&
		cp "$work/classes.dex" "$out"
	local status=$?
	rm -rf "$work"
	return $status
}
