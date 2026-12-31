#!/usr/bin/env bash
# Host tests of the GSI, of iOS's side and of the tools, without a phone.
#
#   tests/run.sh             all of them
#   tests/run.sh NAME...     those with NAME in what they are called: tests/run.sh ufs_driver_test boards
#   JOBS=N                       how many at a time (half as many again as there are processors: the drivers' tests mostly wait)
#
# They do not depend on one another, so they run side by side; what each says is shown whole when it has ended, in the order
# they are written here, and the ones that failed are named again at the end.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
CC=${CC:-cc}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# shellcheck source=../tools/compat.sh
source "$HERE/../tools/compat.sh"

failed=0                # (in a job, its own)
ONLY=("$@")
JOBS=${JOBS:-$(($(nproc) * 3 / 2))}
mkdir -p "$WORK/jobs"
titles=() pids=() shown=0 failures=()

# show_ended [all]: the output of the jobs that have ended, up to the first that has not; with "all", waits for each
show_ended() {
	local seconds
	while [ "$shown" -lt "${#pids[@]}" ]; do
		[ "${1:-}" = all ] || [ -f "$WORK/jobs/$shown.ended" ] || return 0
		if ! wait "${pids[shown]}"; then
			failed=1
			failures+=("${titles[shown]}")
		fi
		seconds=$(cat "$WORK/jobs/$shown.ended")
		if [ "$seconds" -ge 10 ]; then
			echo "== ${titles[shown]}: $seconds s"
		else
			echo "== ${titles[shown]}"
		fi
		cat "$WORK/jobs/$shown"
		shown=$((shown + 1))
	done
}

# job TITLE COMMAND...: the command, or the function here, beside the others. It fails when the command does or when the
# function sets failed
job() {
	local title=$1 n=${#pids[@]} name wanted=${#ONLY[@]}
	shift
	for name in ${ONLY[0]+"${ONLY[@]}"}; do
		[[ $title != *"$name"* ]] || wanted=0
	done
	[ "$wanted" -eq 0 ] || return 0
	while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do
		sleep 0.05
	done
	show_ended
	(
		failed=0 SECONDS=0
		"$@" || failed=1
		echo "$SECONDS" > "$WORK/jobs/$n.ended"
		exit $failed
	) > "$WORK/jobs/$n" 2>&1 < /dev/null &
	titles+=("$title")
	pids+=($!)
}

# python NAME...: tests in Python: their last lines, or everything one says when it fails
python() {
	local name
	for name in "$@"; do
		if python3 "$HERE/$name.py" > "$WORK/jobs/$name.out" 2>&1; then
			tail -3 "$WORK/jobs/$name.out"
		else
			cat "$WORK/jobs/$name.out"
			failed=1
		fi
	done
}

# a test that is one program of plain C, built and run: run NAME CC-ARGUMENTS...
build_and_run() {
	local name=$1; shift
	"$CC" -std=c11 -Wall -Wextra -Werror -O2 "$@" -o "$WORK/$name" && "$WORK/$name"
}
run() { job "$1" build_and_run "$@"; }

# the scripts'
job "compat_test (what the scripts use of Linux's command line, for a Mac: tools/compat.sh)" "$HERE/compat_test.sh"
job "boards.py check" "$HERE/../tools/boards.py" check
job "identity_test (a phone's identity (tools/identity.py))" python identity_test

job "darwin_tools_test (the Darwin image tool's helpers (userland/darwin/tools/mkimage26.py))" python darwin_tools_test

job "jb_preinstall_test (the packages put into the prefix of tweaks (userland/components/tweaks/tools/jb-preinstall.py))" python jb_preinstall_test

job "gsi_layers_test (the GSI's layered build, gsi/build.sh and gsi/image/mkgsi.sh)" python gsi_layers_test
job "gsi_install_test (the GSI onto a phone, gsi/install.sh)" python gsi_install_test
job "gsi_try_gpu_test (a phone's Vulkan driver tried, gsi/try-gpu.sh)" python gsi_try_gpu_test

# the data volume's store (userland/init/var_store.c), against libmini's header as on the phone, over a sparse file for the partition
run var_store_test -I"$HERE/../userland/libmini" "$HERE/var_store_test.c" "$HERE/darwin_host.c"
# files handed to the computer as a run makes them (userland/init/to_bench.c), over a table of files of the test's
run to_bench_test -I"$HERE/../userland/libmini" "$HERE/to_bench_test.c"
# process 1 (userland/init/init.c), the same way, its files under a directory of the test's and its children only noted
run init_test -I"$HERE/../userland/libmini" "$HERE/init_test.c" "$HERE/darwin_host.c"

DRIVER_FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -O2 -pthread
	-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
	-I"$HERE" -I"$HERE/fakekernel")
# On the host, under the address and undefined-behaviour sanitizers where programs with them run (sanitizers.sh): a read or
# a write past a buffer, or a load of a 64-bit number from an address that is not a multiple of 8, fails
# the scenario (what the drivers leak on purpose -- a run's memory is never given back -- is not looked for)
read -ra SANITIZE <<< "$("$HERE/sanitizers.sh" "$CC")"
export ASAN_OPTIONS=detect_leaks=0
scenarios() {
	local runner=$1 binary=$2 scenario list
	list=$($runner "$binary")
	# a test that names no scenario runs none, and would pass for that
	if [ -z "$list" ]; then
		echo "FAIL: $(basename "$binary") lists no scenario"
		failed=1
	fi
	# (-k: a qemu-aarch64 whose program faults over and over again does not end on SIGTERM)
	for scenario in $list; do
		timeout -k 10 120 $runner "$binary" "$scenario" || { echo "FAIL: $(basename "$binary") $scenario"; failed=1; }
	done
}
# built by the command given (which is told where to), then each of its scenarios: scenario_test RUNNER NAME COMPILER ARGUMENTS...
scenario_test() {
	local runner=$1 name=$2; shift 2
	"$@" -o "$WORK/$name" -lm && scenarios "$runner" "$WORK/$name"
}
SANITIZED=${SANITIZE[0]:+, sanitizers}
AARCH64=''
if command -v aarch64-linux-gnu-gcc > /dev/null && command -v qemu-aarch64 > /dev/null; then
	AARCH64=1
else
	echo "== (no aarch64-linux-gnu-gcc or qemu-aarch64: the aarch64 runs are left out)"
fi
CXX=${CXX:-$(command -v clang++ || echo c++)}
read -ra CXX_SANITIZE <<< "$("$HERE/sanitizers.sh" "$CXX")"
# ... the Wi-Fi's host between the kernel and the phone's wpa_supplicant, both played by the test (gsi/daemons/wifid/station.c)
wifid_test() {
	scenario_test "" wifid_test "$CC" -std=gnu11 -Wall -Wextra -Werror -O2 -pthread "${SANITIZE[@]}" -DCONTROL_WAIT_MS=300 \
		-I"$HERE/../gsi/daemons/wifid" -I"$HERE/../gsi/kernel" "$HERE/wifid_test.c" "$HERE/../gsi/daemons/wifid/station.c"
}
job "wifid_test (host$SANITIZED)" wifid_test
# ... the sound's host, over a stand-in for Android's AAudio (gsi/daemons/audiod)
audiod_test() {
	local flags=(-std=gnu11 -Wall -Wextra -Werror -O2 -pthread "${SANITIZE[@]}" -I"$HERE/fakeaaudio" -I"$HERE/../gsi/kernel")

	"$CC" "${flags[@]}" -Dmain=audiod_main -c "$HERE/../gsi/daemons/audiod/audiod.c" -o "$WORK/audiod_test.audiod.o" &&
		scenario_test "" audiod_test "$CC" "${flags[@]}" "$HERE/audiod_test.c" "$WORK/audiod_test.audiod.o" -lm
}
job "audiod_test (host$SANITIZED)" audiod_test
# ... the program that puts the GSI on a phone's userdata, over a stand-in for the phone (gsi/image)
dsuput_test() {
	scenario_test "" dsuput_test "$CC" -std=gnu11 -Wall -Wextra -Werror -O2 "${SANITIZE[@]}" -I"$HERE/fakelinux" \
		"$HERE/dsuput_test.c"
}
job "dsuput_test (host$SANITIZED)" dsuput_test
# ... the launcher's files that are the build machine's as well (gsi/host)
LAUNCHER=("$CC" -std=gnu11 -Wall -Wextra -Werror -O2 "${SANITIZE[@]}" -I"$HERE/../gsi/host" -I"$HERE/../gsi/kernel")
gsi_image_test() {
	"${LAUNCHER[@]}" -o "$WORK/gsi_image_test" "$HERE/gsi_image_test.c" "$HERE/../gsi/host/image.c" && "$WORK/gsi_image_test"
}
job "gsi_image_test (host$SANITIZED)" gsi_image_test
gsi_tree_test() {
	"${LAUNCHER[@]}" -I"$HERE/fakelinux" -o "$WORK/gsi_tree_test" "$HERE/gsi_tree_test.c" "$HERE/../gsi/host/tree.c" &&
		"$WORK/gsi_tree_test"
}
job "gsi_tree_test (host$SANITIZED)" gsi_tree_test
gsi_hosts_test() {
	"${LAUNCHER[@]}" -o "$WORK/gsi_hosts_test" "$HERE/gsi_hosts_test.c" && "$WORK/gsi_hosts_test"
}
job "gsi_hosts_test (host$SANITIZED)" gsi_hosts_test
gsi_thermal_test() {
	"${LAUNCHER[@]}" -I"$HERE/fakelinux" -o "$WORK/gsi_thermal_test" "$HERE/gsi_thermal_test.c" && "$WORK/gsi_thermal_test"
}
job "gsi_thermal_test (host$SANITIZED)" gsi_thermal_test
# ... the time of day
gsi_clock_test() {
	"${LAUNCHER[@]}" -I"$HERE/fakelinux" -o "$WORK/gsi_clock_test" "$HERE/gsi_clock_test.c" && "$WORK/gsi_clock_test"
}
job "gsi_clock_test (host$SANITIZED)" gsi_clock_test
gsi_setup_test() {
	"$CC" -std=gnu11 -O2 -Wall -Wextra -Werror "${SANITIZE[@]}" -I"$HERE/../gsi/setup/screen" -o "$WORK/gsi_setup_test" "$HERE/gsi_setup_test.c" -lm &&
		"$WORK/gsi_setup_test" "$WORK"
}
job "gsi_setup_test (host$SANITIZED)" gsi_setup_test
# ... and the program that makes iOS's volume on a phone: its own tests, where there is Rust for this machine, an arm64 one
gsi_volume_test() {
	"$HERE/../gsi/setup/build.sh" host "$WORK/darwin-setup" && "$WORK/darwin-setup.tests" -q
}
case $(uname -m) in arm64 | aarch64) command -v "${RUSTC:-rustc}" > /dev/null && job "gsi_volume_test (gsi/setup, Rust)" gsi_volume_test ;; esac
hakios_rust_test() {
	local rustc_bin="${RUSTC:-$(command -v rustc || true)}"
	[ -n "$rustc_bin" ] || [ ! -x "$HERE/../../rust/bin/rustc" ] || rustc_bin="$HERE/../../rust/bin/rustc"
	local cargo_bin="${CARGO:-$(dirname "$rustc_bin")/cargo}"
	PATH="$(dirname "$rustc_bin"):$PATH" RUSTC="$rustc_bin" "$cargo_bin" test --offline --manifest-path "$HERE/../rust/Cargo.toml" -p darwin-modemd -p darwin-place -p hakios-cell-core -p hakios-cellular
}
if command -v "${RUSTC:-rustc}" > /dev/null || [ -x "$HERE/../../rust/bin/rustc" ]; then
	job "hakios_rust_test (modem & place)" hakios_rust_test
fi
gsi_haptic_test() {
	"${LAUNCHER[@]}" -I"$HERE/fakelinux" -o "$WORK/gsi_haptic_test" "$HERE/gsi_haptic_test.c" && "$WORK/gsi_haptic_test"
}
job "gsi_haptic_test (host$SANITIZED)" gsi_haptic_test
gsi_display_test() {
	"${LAUNCHER[@]}" -I"$HERE/fakelinux" -o "$WORK/gsi_display_test" "$HERE/gsi_display_test.c" && "$WORK/gsi_display_test"
}
job "gsi_display_test (host$SANITIZED)" gsi_display_test
# ... and the stub's, which every process of the system starts as (gsi/stub)
gsi_stub_map_test() {
	"${LAUNCHER[@]}" -o "$WORK/gsi_stub_map_test" "$HERE/gsi_stub_map_test.c" && "$WORK/gsi_stub_map_test"
}
job "gsi_stub_map_test (host$SANITIZED)" gsi_stub_map_test
# ... and darwin-gpud's books of the buffers the phone's kgsl has (gsi/gpud/kgsl_buffers.h)
kgsl_buffers_test() {
	"$CXX" -std=c++17 -Wall -Wextra -Werror -O2 "${CXX_SANITIZE[@]}" -I"$HERE/../gsi/gpud" -I"$HERE/../gsi/kernel" \
		"$HERE/kgsl_buffers_test.cpp" -o "$WORK/kgsl_buffers_test" && "$WORK/kgsl_buffers_test"
}
job "kgsl_buffers_test (host${CXX_SANITIZE[0]:+, sanitizers})" kgsl_buffers_test
# ... and its books of the submissions the GPU has not done (gsi/gpud/kgsl_queue.h)
kgsl_queue_test() {
	"$CXX" -std=c++17 -Wall -Wextra -Werror -O2 "${CXX_SANITIZE[@]}" -I"$HERE/../gsi/gpud" -I"$HERE/../gsi/kernel" \
		"$HERE/kgsl_queue_test.cpp" -o "$WORK/kgsl_queue_test" && "$WORK/kgsl_queue_test"
}
job "kgsl_queue_test (host${CXX_SANITIZE[0]:+, sanitizers})" kgsl_queue_test
# ... and what a command of OpenGL ES may have the phone's driver read and write (gsi/gpud/gles_wire.h)
gles_wire_test() {
	"$CXX" -std=c++17 -Wall -Wextra -Werror -O2 "${CXX_SANITIZE[@]}" -I"$HERE/../gsi/gpud" -I"$HERE/../gsi/kernel" \
		"$HERE/gles_wire_test.cpp" -o "$WORK/gles_wire_test" && "$WORK/gles_wire_test"
}
job "gles_wire_test (host${CXX_SANITIZE[0]:+, sanitizers})" gles_wire_test

# plain C without the fake kernel, a scenario a process, on the host under the sanitizers and under qemu-aarch64 as the
# drivers' tests are, with the maths library: the cameras' picture processor of Darwin's capture device
# (userland/components/camera/src/camera_isp.c) as libdarwin-media builds it, the WPA2 handshake of the Wi-Fi driver's object
# (makedefs/lx/src/lx_wpa.c), which needs nothing of the kernel's outside it, and the kernel's pixels in an fbdev
# framebuffer's format (gsi/host/fbpixel.h)
PLAIN_FLAGS=(-std=gnu11 -Wall -Wextra -Werror -O2 -pthread)
for test in camera_isp_test fbpixel_test; do
	job "$test (host$SANITIZED)" scenario_test "" "$test" "$CC" "${PLAIN_FLAGS[@]}" "${SANITIZE[@]}" "$HERE/$test.c"
	[ -z "$AARCH64" ] || job "$test (aarch64, qemu-aarch64)" scenario_test qemu-aarch64 "$test.a64" \
		aarch64-linux-gnu-gcc -static "${PLAIN_FLAGS[@]}" "$HERE/$test.c"
done

GSI_TESTS="a64v80_test a64simd_test gsi_atomics_test gsi_lse_test gsi_jscvt_test gsi_fp16_test gsi_a53_test gsi_objc_test gsi_idregs_test"
gsi_test() {
	local name=$1 cpu; shift
	local source=("$HERE/$name.c") flags=(-static -std=gnu11 -Wall -Wextra -Werror -O2 -pthread)
	case $name in
	gsi_atomics_test)
		sed -E -e 's/___aarch64_/gsi_aarch64_/g' -e 's/(adrp[[:space:]]+x16, [A-Za-z0-9_]+)@PAGE$/\1/' \
			-e 's/\[x16, ([A-Za-z0-9_]+)@PAGEOFF\]/[x16, :lo12:\1]/' "$HERE/../gsi/kernel/gsi_atomics.s" > "$WORK/gsi_atomics.S"
		clang --target=aarch64-linux-gnu -c "$WORK/gsi_atomics.S" -o "$WORK/gsi_atomics.o" || return 1
		source+=("$WORK/gsi_atomics.o") ;;
	a64v80_test) flags+=(-mgeneral-regs-only -mno-outline-atomics) ;;
	a64simd_test)
		clang --target=aarch64-linux-gnu -std=gnu11 -Wall -Wextra -Werror -O2 -mgeneral-regs-only -mno-outline-atomics \
			-c "$HERE/$name.c" -o "$WORK/$name.o" || return 1
		source=("$WORK/$name.o") ;;
	esac
	aarch64-linux-gnu-gcc "${flags[@]}" "${source[@]}" -o "$WORK/$name.a64" -lm || return 1
	for cpu in "$@"; do
		echo "-- qemu-aarch64 -cpu $cpu"
		scenarios "$QEMU_A64 -cpu $cpu" "$WORK/$name.a64"
	done
}
QEMU_A64=$(command -v qemu-aarch64 || command -v qemu-aarch64-static || true)
if command -v aarch64-linux-gnu-gcc > /dev/null && command -v clang > /dev/null && [ -n "$QEMU_A64" ]; then
	for test in $GSI_TESTS; do
		# (the ID registers the kernel makes of AT_HWCAP where Linux does not answer them, against processors that do)
		cpus=(cortex-a53 max)
		[ "$test" != gsi_idregs_test ] || cpus=(cortex-a53 cortex-a57 cortex-a55 cortex-a76 neoverse-n1 a64fx cortex-a710 max)
		job "$test (aarch64, qemu-aarch64)" gsi_test "$test" "${cpus[@]}"
	done
else
	echo "== (no aarch64-linux-gnu-gcc, clang or qemu-aarch64: the GSI's tests are left out: $GSI_TESTS)"
fi

# the layer under the Wi-Fi driver (makedefs/lx/src/lx_base.c): its work, timers, waits and memory on the host's threads, under
# the sanitizers. The headers of FreeBSD's and LinuxKPI's it includes are empty files of the same names here, made from the
# file's own #include lines (the test has the little of them the file uses)
DARWIN_STUBS=$WORK/darwin-headers
for header in CoreFoundation/CoreFoundation.h CoreFoundation/CFPlugInCOM.h CoreAudioTypes/CoreAudioTypes.h mach/mach_time.h \
	sys/ioccom.h objc/message.h objc/runtime.h dispatch/dispatch.h sys/sysctl.h CoreMedia/CoreMedia.h CoreVideo/CoreVideo.h \
	IOSurface/IOSurfaceRef.h; do
	mkdir -p "$DARWIN_STUBS/$(dirname "$header")"
	: > "$DARWIN_STUBS/$header"
done
# (a Mac's sys/ioctl.h takes _IOW() from there: its own, then)
printf '#ifdef __APPLE__\n#include_next <sys/ioccom.h>\n#endif\n' > "$DARWIN_STUBS/sys/ioccom.h"
# what a Mac's compiler turns on by itself: blocks, which the parts of the injected libraries below leave out where a
# compiler has none, and the checking forms of memcpy() and the like, which are macros over the tests' own
HOST_FLAGS=()
[ "$(uname -s)" != Darwin ] || HOST_FLAGS=(-fno-blocks -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
for test in audio_plugin_test record_analysis_test brightness_slider_test; do
	job "$test (host$SANITIZED)" scenario_test "" "$test" \
		"$CC" "${HOST_FLAGS[@]}" "${PLAIN_FLAGS[@]}" -Wno-multichar "${SANITIZE[@]}" -I"$DARWIN_STUBS" "$HERE/$test.c"
done
cellular_inject_test() {
	local rustc_bin="${RUSTC:-$(command -v rustc || true)}"
	[ -n "$rustc_bin" ] || [ ! -x "$HERE/../../rust/bin/rustc" ] || rustc_bin="$HERE/../../rust/bin/rustc"
	local cargo_bin="${CARGO:-$(dirname "$rustc_bin")/cargo}"
	mkdir -p "$WORK/rust-target" &&
		PATH="$(dirname "$cargo_bin"):$PATH" RUSTC="$rustc_bin" "$cargo_bin" build --offline --release \
			--manifest-path "$HERE/../rust/Cargo.toml" --target-dir "$WORK/rust-target" -p hakios-cellular &&
		"$CC" "${HOST_FLAGS[@]}" "${PLAIN_FLAGS[@]}" "${SANITIZE[@]}" -I"$HERE/../userland" \
			"$HERE/cellular_inject_test.c" "$WORK/rust-target/release/libhakios_cellular.a" -o "$WORK/cellular_inject_test" &&
		"$WORK/cellular_inject_test"
}
if command -v "${RUSTC:-rustc}" > /dev/null || [ -x "$HERE/../../rust/bin/rustc" ]; then
	job "cellular_inject_test (host$SANITIZED)" cellular_inject_test
fi

# Darwin's capture device in cameracaptured (userland/components/camera/src/camera_device.c, with the picture processor it is built
# with), the file itself included in a test that has what it needs of CoreFoundation, CoreMedia, CoreVideo and dlsym(), and a
# /dev/darwin-camera of its own: with clang (CLANG), for the file's one block type, under the sanitizers where that clang
# has them; left out where there is no clang
CLANG=${CLANG:-clang}
if command -v "$CLANG" > /dev/null; then
	read -ra CLANG_SANITIZE <<< "$("$HERE/sanitizers.sh" "$CLANG")"
	camera_device_test() {
		TMPDIR=$WORK scenario_test "" camera_device_test \
			"$CLANG" "${PLAIN_FLAGS[@]}" -fblocks "${CLANG_SANITIZE[@]}" -I"$DARWIN_STUBS" "$HERE/camera_device_test.c"
	}
	job "camera_device_test (host, clang${CLANG_SANITIZE[0]:+, sanitizers})" camera_device_test
else
	echo "== (no clang: camera_device_test is left out)"
fi

# backboardd's touch screen and buttons on Darwin 26 (userland/userland/src/inject26.c): the part of the file between its
# "---- backboardd" and "---- big thread stacks" lines, cut out unchanged (the rest is Objective-C runtime calls and
# blocks), with what it needs of Darwin's frameworks and of the device in the test, on the host under the sanitizers;
# the part includes the phone's orientation service and the accelerometer's from beside it
# (userland/userland/src/hid_orientation.h, hid_motion.h)
mkdir -p "$WORK/inject26"
sed -n '/^\/\* ---- backboardd: the touch screen and the buttons/,/^\/\* ---- big thread stacks/p' \
	"$HERE/../userland/userland/src/inject26.c" > "$WORK/inject26/inject26_input.c"
if grep -q '^input_thread(' "$WORK/inject26/inject26_input.c"; then
	job "backboard_input_test (host$SANITIZED)" scenario_test "" backboard_input_test "$CC" "${HOST_FLAGS[@]}" "${PLAIN_FLAGS[@]}" \
		"${SANITIZE[@]}" -I"$WORK/inject26" -I"$HERE/../userland/userland/src" -I"$HERE/../userland/include" "$HERE/backboard_input_test.c"
else
	echo "FAIL: no input part between the two lines in userland/userland/src/inject26.c"
	failed=1
fi

# the same on the main Darwin 26/27 image, where backboardd's library is libdarwin.dylib from userland/userland/src/inject.c
# (userland/darwin/userland/inj26.sh), not inject26.c: its part between "---- backboardd: the touch screen and the buttons" and
# "---- containermanagerd", cut out unchanged, in backboard_input_test.c's scenarios (backboard_input16_test.c)
mkdir -p "$WORK/inject"
sed -n '/^\/\* ---- backboardd: the touch screen and the buttons/,/^\/\* ---- containermanagerd/p' \
	"$HERE/../userland/userland/src/inject.c" > "$WORK/inject/inject_input.c"
if grep -q '^input_thread(' "$WORK/inject/inject_input.c"; then
	job "backboard_input16_test (host$SANITIZED)" scenario_test "" backboard_input16_test "$CC" "${HOST_FLAGS[@]}" "${PLAIN_FLAGS[@]}" \
		"${SANITIZE[@]}" -I"$WORK/inject" -I"$HERE/../userland/userland/src" -I"$HERE/../userland/include" "$HERE/backboard_input16_test.c"
else
	echo "FAIL: no input part between the two lines in userland/userland/src/inject.c"
	failed=1
fi

# SpringBoard's remote control (userland/userland/src/inject_sb.c), what any program's com.darwin.layers and
# com.darwin.switcher make it do: the part of the file from its SEND macros to Control Center's fades, cut out unchanged
# but for those two macros (the test's own call a method of its runtime with the types given), on the host under the sanitizers
mkdir -p "$WORK/inject_sb"
sed -n '/^#define SEND(type/,/^#define CC_FADE_MS/p' "$HERE/../userland/userland/src/inject_sb.c" |
	sed -e '/^#define SEND(/d' -e '/^#define SEND1(/,/objc_msgSend/d' > "$WORK/inject_sb/inject_sb_remote.c"
# (methods are called there through pointers of the caller's type, as objc_msgSend() is: no error, where a compiler looks for it)
CALLS=()
if "$CC" -fsanitize=undefined -fno-sanitize=function -x c -c /dev/null -o "$WORK/calls.o" 2> /dev/null; then
	CALLS=(-fno-sanitize=function)
fi
if grep -q '^layer_line(' "$WORK/inject_sb/inject_sb_remote.c" && grep -q '^switcher(' "$WORK/inject_sb/inject_sb_remote.c"; then
	job "springboard_remote_test (host$SANITIZED)" scenario_test "" springboard_remote_test \
		"$CC" "${HOST_FLAGS[@]}" "${PLAIN_FLAGS[@]}" "${SANITIZE[@]}" "${CALLS[@]}" -I"$WORK/inject_sb" "$HERE/springboard_remote_test.c"
else
	echo "FAIL: no layer_line() and switcher() between the two lines in userland/userland/src/inject_sb.c"
	failed=1
fi

# the kernel's stand-in for corecrypto (osfmk/minicrypto/, as osfmk/minicrypto) with the parts of XNU's own corecrypto it rests on,
# from the kernel tree makedefs/env.sh names (XNU_SRC): on the host under the sanitizers, and under qemu-aarch64 as the
# picture processor's (built without the DIT register's code: gcc has no builtin for it, and a program may not set it).
# Left out where that tree is not there.
show_ended all
if [ "${#pids[@]}" -eq 0 ]; then
	echo "run.sh: no test is called $*" >&2
	exit 2
fi
echo "== ${#pids[@]} tests, ${#failures[@]} failed"
for title in ${failures[0]+"${failures[@]}"}; do
	echo "FAILED: $title"
done
exit $failed
