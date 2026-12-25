#!/usr/bin/env bash
# Host tests: of the tools, and of kernel code that can run without a phone or a kernel build. Each of the latter includes the
# kernel's own source files, so it tests what the kernel compiles, built with the host's cc.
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
# the kernel's files of ours at their paths in its tree (bsd/dev/board/* as bsd/dev/board, bsd/sys/board as
# bsd/sys/board, ...: tools/kernel-view.sh), and the drivers under test there, as the kernel compiles them
"$HERE/../tools/kernel-view.sh" "$WORK/kernel"
SRC=$WORK/kernel/bsd/dev
# the iPhone identity with nothing of Apple's in it, for everything here that builds the loader or its parts:
# identity.h is made from an IPSW, and one made on this machine must not decide what the tests see
mkdir -p "$WORK/identity"
python3 "$HERE/../boot/loader/mkidentity.py" --placeholder > "$WORK/identity/identity.h"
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

# the repository's own checks (tools/check-links.py, tools/components.py), and the scripts'
for test in tools_test maintainers_test logcheck_test phone_day_test phone_ready_test release_test kconfig_test bench_test; do
	job "$test" python $test
done
job "compat_test (what the scripts use of Linux's command line, for a Mac: tools/compat.sh)" "$HERE/compat_test.sh"
job "boards_test (pexpert/boards/, tools/boards.py)" python boards_test
job "boards.py check" "$HERE/../tools/boards.py" check
job "device_test (device packages, tools/device.py)" python device_test
job "mkboot_test, image_test (the boot image a phone is started with, boot/loader/mkboot.py)" python mkboot_test image_test
# The tables the code under test is built with: the repository's own boards and the tests' phones
# (tests/devices), which stand in for real ones -- device
# packages are not part of this repository.
BOARDS=$WORK/boards
"$HERE/../tools/boards.py" --devices "$HERE/devices" check || failed=1
"$HERE/../tools/gen_headers.py" --devices "$HERE/devices" --out "$BOARDS" darwin || failed=1
# (one touch driver includes a controller's firmware, which is not ours to publish: the stub the kernel's build has without it)
(source "$HERE/../makedefs/lib.sh" && focaltech_stub > "$BOARDS/focaltech_fw.h") || failed=1

# the loader with the generated platforms: it compiles without a warning and links (clang and lld, as
# boot/loader/build.sh; left out where they are not installed)
loader() {
	# (in a directory of its own, with the identity that has nothing of Apple's: identity.h is made from an IPSW,
	# and one made here must not decide whether this compiles)
	mkdir -p "$WORK/loader"
	cp -r "$HERE/../boot/loader/loader.c" "$HERE/../boot/loader/efi.h" "$HERE/../boot/loader/src" "$WORK/loader/"
	cp "$WORK/identity/identity.h" "$WORK/loader/"
	if clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar \
		-mgeneral-regs-only -O1 -Wall -Wextra -Werror -Wno-unused-parameter -I"$BOARDS" -c "$WORK/loader/loader.c" -o "$WORK/loader.obj" &&
	    lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 /Brepro \
		"/out:$WORK/loader.efi" "$WORK/loader.obj"; then
		echo "loader.efi: $(($(wc -c < "$WORK/loader.efi"))) bytes, ok"
		# (and booted by a UEFI in QEMU)
		"$HERE/loader_boot_test.sh" "$WORK/loader.efi" || failed=1
	else
		failed=1
	fi
}
if command -v clang > /dev/null && command -v lld-link > /dev/null; then
	job "loader (boot/loader/loader.c and its parts in boot/loader/src, with the generated platforms.h)" loader
else
	echo "== (no clang or lld-link: the loader is not built)"
fi

job "qupclocks_test (a serial engine's clocks out of Linux's clock driver (tools/qupclocks.py))" python qupclocks_test

job "identity_test (a phone's identity (tools/identity.py))" python identity_test

job "darwin_tools_test (the Darwin image tool's helpers (userland/darwin/tools/mkimage26.py))" python darwin_tools_test

job "jb_preinstall_test (the packages put into the prefix of tweaks (userland/components/tweaks/tools/jb-preinstall.py))" python jb_preinstall_test

job "qemu_helpers_test (what the QEMU boot test judges with (tests/tone_in_wav.py, tests/screen_shows_draw.py))" python qemu_helpers_test

job "uapi_test (what the kernel says to programs, bsd/sys/board/uapi)" python uapi_test
job "bootargs_test (boot-args reference (tools/bootargs.py))" python bootargs_test
job "gsi_layers_test (the GSI's layered build, gsi/build.sh and gsi/image/mkgsi.sh)" python gsi_layers_test
job "gsi_install_test (the GSI onto a phone, gsi/install.sh)" python gsi_install_test
job "gsi_try_gpu_test (a phone's Vulkan driver tried, gsi/try-gpu.sh)" python gsi_try_gpu_test

job "porting_test (doc/porting/porting.md on a made-up phone)" "$HERE/porting_test.sh"

job "kernel_tools_test" "$HERE/kernel_tools_test.sh"
job "place_kernel_test (makedefs/host/llvm/place-kernel.py: the kernel ld64.lld links, laid out to boot)" python place_kernel_test

job "apfs_image_test (images of tools/apfs/mkapfs.py read back by the kernel's reader, and the drivers' firmware lookup in them)" \
	"$HERE/apfs_image_test.sh"
job "apfs_rw_test (APFS written by the kernel's own code over a disk in memory, and fsck_apfs on what it leaves)" "$HERE/apfs_rw_test.sh"
job "apfs_ro_test (APFS mounted to be read only by the kernel's own code: iOS's system volume)" "$HERE/apfs_ro_test.sh"

qmi() { "$HERE/qmi/run.sh" 2>&1 | grep -v "said once"; }
job "qmi (bsd/dev/board/soc/qmi.c under the sanitizers)" qmi

run backlight_test -I"$SRC" "$HERE/backlight_test.c"
run thermal_test -I"$SRC" "$HERE/thermal_test.c"
run synaptics_report_test -I"$SRC" "$HERE/synaptics_report_test.c"
run qmi_message_test -I"$SRC" "$HERE/qmi_message_test.c"
# the data volume's store (userland/init/var_store.c), against libmini's header as on the phone, over a sparse file for the partition
run var_store_test -I"$HERE/../libsyscall/libmini" "$HERE/var_store_test.c" "$HERE/darwin_host.c"
# files handed to the computer as a run makes them (userland/init/to_bench.c), over a table of files of the test's
run to_bench_test -I"$HERE/../libsyscall/libmini" "$HERE/to_bench_test.c"
# process 1 (userland/init/init.c), the same way, its files under a directory of the test's and its children only noted
run init_test -I"$HERE/../libsyscall/libmini" "$HERE/init_test.c" "$HERE/darwin_host.c"

# the loader's parts that are plain C, and the drivers themselves against models of the hardware, one scenario a process; on the host, then built for
# aarch64 and run under qemu-aarch64 when both are there (apt: gcc-aarch64-linux-gnu qemu-user)
# (no _FORTIFY_SOURCE, which some systems turn on: it makes macros of memcpy() and memmove(), and the loader has its own)
DRIVER_FLAGS=(-std=gnu11 -Wall -Wextra -Wno-unknown-pragmas -Wno-unused-parameter -O2 -pthread
	-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
	-I"$HERE" -I"$HERE/fakekernel" -I"$SRC" -I"$SRC/.." -I"$BOARDS" -I"$WORK/identity" -I"$HERE/../boot/loader")
# (the last is the example driver of doc/drivers/writing-a-driver.md, which lives beside the guide)
EXAMPLES=$HERE/../doc/drivers/examples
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
# (the fake kernel once for all of the drivers' tests)
"$CC" "${DRIVER_FLAGS[@]}" "${SANITIZE[@]}" -c "$HERE/fakekernel/fakekernel.c" -o "$WORK/fakekernel.o"
[ -z "$AARCH64" ] || aarch64-linux-gnu-gcc "${DRIVER_FLAGS[@]}" -c "$HERE/fakekernel/fakekernel.c" -o "$WORK/fakekernel.a64.o"
for test in bt_uart_test bt_hci_test bt_qca_test bt_queue_test bt_host_test bt_wcn6750_test loader_test uefi_fdt_test loader_window_test loader_download_test loader_dsu_test loader_log_partition_test loader_own_partition_test board_test drivers_list_test var_template_test touch_goodix_wiring_test touch_fts_wiring_test touch_fts_read_test touch_goodix_poll_test touch_reports_test touch_fts_reports_test touch_fts_thread_test touch_ft5x06_test touch_synaptics_test touch_spi_test geni_se_test geni_i2c_test geni_uart_test geni_spi_test spmi_test cmd_db_test bringup_test rpmh_test tlmm_test qcom_cc_test qcom_pll_test qcom_vreg_test qcom_icc_test i2c_gpio_test smem_test smp2p_side_test smem_alloc_test glink_queue_test glink_test smmu_space_test soc_test qrtr_frame_test qrtr_router_test qmi_client_test ipcc_test virtio_net_test virtio_blk_test virtio_input_test virtio_sound_test firmware_test mdt_loader_test fastrpc_local_test cellular_test dms_test uim_test wds_test gnss_test rmtfs_test tqftp_test servreg_test ipa_qmi_test ipa_firmware_test ipa_driver_test mdt_test text_test ipc_test aop_mailbox_test backlight_driver_test thermal_driver_test cpufreq_driver_test ddr_driver_test buttons_driver_test rtc_driver_test torch_driver_test battery_driver_test plug_watch_test haptic_driver_test imu_driver_test adreno_driver_test adreno_address_test display_scan_test bus_watch_test cell_driver_test mpss_driver_test nas_test loc_xtra_test speaker_driver_test scmi_perf_test audio_device_test station_test apple80211_test lx_test camera_wiring_test camera_driver_test sound_driver_test wifi_driver_test wifi_files_test wifi_log_test mic_driver_test adsp_driver_test sparse_driver_test ufs_driver_test ufs_whitelist_test ufs_native_read_test input_queue_test hid_queue_test guard_test gic_v3_irq_test psci_smp_test a64emu_test user_exception_trace_test heartbeat_test user_stacks_test loader_log_test memory_floor_test sandbox_blastdoor_test drivers_kconfig_test orientation_test sensor_axes_test sensors_test lsm6dso_test bmi160_test example_led_test; do
	source=$HERE/$test.c
	[ -f "$source" ] || source=$EXAMPLES/$test.c
	job "$test (host$SANITIZED)" scenario_test "" "$test" "$CC" "${DRIVER_FLAGS[@]}" "${SANITIZE[@]}" "$source" "$WORK/fakekernel.o"
	[ -z "$AARCH64" ] || job "$test (aarch64, qemu-aarch64)" scenario_test qemu-aarch64 "$test.a64" \
		aarch64-linux-gnu-gcc -static "${DRIVER_FLAGS[@]}" "$source" "$WORK/fakekernel.a64.o"
done

# the file system in memory (bsd/miscfs/ramfs), its files as the kernel compiles them, against the file system layer's stand-in
# (fakevfs/, whose headers come before the fake kernel's: vnodes and the page cache it holds to the kernel's rules)
job "ramfs_test (host$SANITIZED)" scenario_test "" ramfs_test "$CC" -I"$HERE/fakevfs" "${DRIVER_FLAGS[@]}" "${SANITIZE[@]}" \
	"$HERE/ramfs_test.c" "$HERE/fakevfs/vfs.c" "$WORK/fakekernel.o"
[ -z "$AARCH64" ] || job "ramfs_test (aarch64, qemu-aarch64)" scenario_test qemu-aarch64 ramfs_test.a64 aarch64-linux-gnu-gcc -static \
	-I"$HERE/fakevfs" "${DRIVER_FLAGS[@]}" "$HERE/ramfs_test.c" "$HERE/fakevfs/vfs.c" "$WORK/fakekernel.a64.o"

# the drivers in C++ (iokit/Kernel), against IOKit's stand-in (fakeiokit/, over the fake kernel); clang where there is one, which
# is what the kernel is built with (its sanitizers and the fake kernel are then clang's too)
CXX=${CXX:-$(command -v clang++ || echo c++)}
read -ra CXX_SANITIZE <<< "$("$HERE/sanitizers.sh" "$CXX")"
iokit_test() {
	"$CXX" "${DRIVER_FLAGS[@]}" "${CXX_SANITIZE[@]}" -x c -c "$HERE/fakekernel/fakekernel.c" -o "$WORK/$1.fakekernel.o" &&
		scenario_test "" "$1" "$CXX" -I"$HERE/fakeiokit" "${DRIVER_FLAGS[@]/-std=gnu11/-std=gnu++17}" -Wno-multichar \
			-I"$WORK/kernel/iokit/Kernel" "${CXX_SANITIZE[@]}" "$HERE/$1.cpp" "$HERE/fakeiokit/fakeiokit.cpp" "$WORK/$1.fakekernel.o"
}
for test in iosurface_test hid_resource_test ioreport_test framebuffer_test board_gpu_test; do
	job "$test (host${CXX_SANITIZE[0]:+, sanitizers})" iokit_test $test
done
# ... and the GPU's clients of the GSI, with the kernel's side of the Mali under them (gsi/drivers/gsi_mali.c)
gsi_gpu_test() {
	local flags=(-DDARWIN_GSI=1 -DKERNEL "${DRIVER_FLAGS[@]}")

	"$CC" "${flags[@]}" "${CXX_SANITIZE[@]}" -c "$HERE/fakekernel/fakekernel.c" -o "$WORK/gsi_gpu_test.fakekernel.o" &&
		"$CC" "${flags[@]}" "${CXX_SANITIZE[@]}" -c "$WORK/kernel/bsd/dev/gsi/gsi_mali.c" -o "$WORK/gsi_gpu_test.gsi_mali.o" &&
		scenario_test "" gsi_gpu_test "$CXX" -I"$HERE/fakeiokit" "${flags[@]/-std=gnu11/-std=gnu++17}" -Wno-multichar \
			-I"$WORK/kernel/iokit/Kernel" "${CXX_SANITIZE[@]}" "$HERE/gsi_gpu_test.cpp" "$HERE/fakeiokit/fakeiokit.cpp" \
			"$WORK/gsi_gpu_test.fakekernel.o" "$WORK/gsi_gpu_test.gsi_mali.o"
}
job "gsi_gpu_test (host${CXX_SANITIZE[0]:+, sanitizers})" gsi_gpu_test
# ... and its other drivers, which speak to Linux and Android's side (gsi/drivers), Linux played by the test: a program of
# all of them, the Wi-Fi's memory kept for the test to look through (gsi_kept.h)
gsi_drivers_test() {
	local driver flags=(-DDARWIN_GSI=1 -DKERNEL "${DRIVER_FLAGS[@]}" "${SANITIZE[@]}") objects=()

	for driver in disk input audio sensors camera gnss; do
		"$CC" "${flags[@]}" -c "$WORK/kernel/bsd/dev/gsi/gsi_$driver.c" -o "$WORK/gsi_drivers_test.$driver.o" || return 1
		objects+=("$WORK/gsi_drivers_test.$driver.o")
	done
	"$CC" "${flags[@]}" -include "$HERE/gsi_kept.h" -c "$WORK/kernel/bsd/dev/gsi/gsi_wifi.c" -o "$WORK/gsi_drivers_test.wifi.o" &&
		scenario_test "" gsi_drivers_test "$CC" "${flags[@]}" -I"$WORK/kernel/osfmk/gsi" "$HERE/gsi_drivers_test.c" \
			"$HERE/fakekernel/fakekernel.c" "$WORK/gsi_drivers_test.wifi.o" "${objects[@]}"
}
job "gsi_drivers_test (host$SANITIZED)" gsi_drivers_test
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
for test in camera_isp_test lx_wpa_test fbpixel_test; do
	job "$test (host$SANITIZED)" scenario_test "" "$test" "$CC" "${PLAIN_FLAGS[@]}" "${SANITIZE[@]}" "$HERE/$test.c"
	[ -z "$AARCH64" ] || job "$test (aarch64, qemu-aarch64)" scenario_test qemu-aarch64 "$test.a64" \
		aarch64-linux-gnu-gcc -static "${PLAIN_FLAGS[@]}" "$HERE/$test.c"
done

# the GSI's kernel on an ARMv8.0 processor (a Cortex-A53 or A73): the LSE and RCpc instructions the stub does
# when they trap (gsi/stub/a64v80.h), its half-precision arithmetic, FMLAL, FCMA, dot product, RDM, SHA-512 and SHA-3
# (a64fp16.h, a64simd.h: compiled by clang as the stub is, whose FP inside -mgeneral-regs-only GCC refuses), the kernel's
# atomics (gsi/kernel/gsi_atomics.s, its Mach-O names made ELF's and assembled by clang, the kernel's assembler), its ID
# registers on a Linux before 4.11 (gsi_idregs.h) and the trampolines it puts in the shared cache's place of LSE's, LRCPC2's
# and FJCVTZS's instructions and of the Cortex-A53's errata 843419 and 835769 (gsi_lse.h).
# Built for aarch64 Linux and run under qemu-aarch64: as an ARMv8.0 core (-cpu cortex-a53), where the instructions trap,
# and as one that has them (-cpu max). gsi_test NAME CPU...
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
LXKPI_STUBS=$WORK/lxkpi-headers
for header in $(sed -n 's/^#include <\(.*\)>$/\1/p' "$HERE/../makedefs/lx/src/lx_base.c") linux/types.h; do
	mkdir -p "$LXKPI_STUBS/$(dirname "$header")"
	: > "$LXKPI_STUBS/$header"
done
# (but a Linux host's own linux/types.h stays reachable through it: glibc's sched.h, under pthread.h, includes
# linux/sched/types.h, which needs its __u32 and the rest)
printf '%s\n' '#if defined(__has_include_next)' '#if __has_include_next(<linux/types.h>)' '#include_next <linux/types.h>' \
	'#endif' '#endif' > "$LXKPI_STUBS/linux/types.h"
job "lx_base_test (host$SANITIZED)" scenario_test "" lx_base_test \
	"$CC" "${PLAIN_FLAGS[@]}" "${SANITIZE[@]}" -I"$LXKPI_STUBS" "$HERE/lx_base_test.c"

# Darwin's side of the sound, the files themselves included in a test that has what they need of Darwin's frameworks
# (the audio server's plug-in, userland/components/audio/audio_plugin.c, and what the phone's recording test,
# userland/components/audio/record_test.c, makes of its file), and the brightness slider's library injected into SpringBoard,
# backboardd and Settings (userland/components/brightness/inject_brightness.c), on the host under the sanitizers: Darwin's headers they
# include are empty files of the same names here, and the HAL's four-character constants are no warning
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
		"${SANITIZE[@]}" -I"$WORK/inject26" -I"$HERE/../userland/userland/src" -I"$HERE/../bsd/sys" "$HERE/backboard_input_test.c"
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
		"${SANITIZE[@]}" -I"$WORK/inject" -I"$HERE/../userland/userland/src" -I"$HERE/../bsd/sys" "$HERE/backboard_input16_test.c"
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
XNU=$(source "$HERE/../makedefs/env.sh" > /dev/null 2>&1 && echo "$XNU_SRC") || XNU=''
if [ -n "$XNU" ] && [ -f "$XNU/osfmk/corecrypto/cchmac.c" ] && [ -d "$XNU/EXTERNAL_HEADERS/corecrypto" ]; then
	MINICRYPTO=$WORK/kernel/osfmk/minicrypto
	MINICRYPTO_SOURCES=("$HERE/minicrypto_test.c")
	for part in "$MINICRYPTO"/*.c; do
		case ${part##*/} in
		mc_provider.c|mc_cpu.c) ;;      # (the kernel's side: its random numbers, a register only it may read)
		*) MINICRYPTO_SOURCES+=("$part") ;;
		esac
	done
	for part in ccsha256_ltc_compress ccsha256_K ccsha256_initial_state ccdigest_init ccdigest_update ccdigest_final_64be cchmac_init cchmac_update cchmac_final cchmac cc_clear cc_cmp_safe; do
		MINICRYPTO_SOURCES+=("$XNU/osfmk/corecrypto/$part.c")
	done
	# (corecrypto's headers alone: beside them lie Apple's Availability.h and stdint.h of the kernel, over this machine's own)
	mkdir -p "$WORK/corecrypto-headers"
	ln -s "$XNU/EXTERNAL_HEADERS/corecrypto" "$WORK/corecrypto-headers/corecrypto"
	MINICRYPTO_FLAGS=(-std=gnu11 -Wall -Wextra -Werror -O2 -I"$MINICRYPTO" -I"$WORK/corecrypto-headers" -I"$XNU/osfmk/corecrypto"
		'-D__unused=__attribute__((unused))' -Wno-parentheses -DCC_DIT_MAYBE_SUPPORTED=0)
	minicrypto() {          # minicrypto NAME RUNNER COMPILER ARGUMENTS...
		local name=$1 runner=$2; shift 2
		"$@" "${MINICRYPTO_FLAGS[@]}" "${MINICRYPTO_SOURCES[@]}" -o "$WORK/$name" && $runner "$WORK/$name"
	}
	job "minicrypto_test (host$SANITIZED)" minicrypto minicrypto_test "" "$CC" "${SANITIZE[@]}"
	job "minicrypto_test (the forms in plain C)" minicrypto minicrypto_plain_test "" "$CC" -DMC_PLAIN_C
	[ -z "$AARCH64" ] || job "minicrypto_test (aarch64, qemu-aarch64)" minicrypto minicrypto_test.a64 qemu-aarch64 \
		aarch64-linux-gnu-gcc -static
else
	echo "== (no kernel tree at ${XNU:-the place makedefs/env.sh names}: minicrypto_test is left out)"
fi

# the helper that breaks a driver on purpose (tests/mutate.sh), on the example driver: a change that
# matters is caught, one that changes nothing is not, one that does not compile is said to be that
mutation() {    # mutation WANTED-EXIT OLD NEW
	local wanted=$1 got=0
	"$HERE/mutate.sh" example_led_test example_led.c "$2" "$3" > "$WORK/mutation" 2>&1 || got=$?
	if [ "$got" -ne "$wanted" ]; then
		echo "FAIL: replacing \"$2\" by \"$3\": exit $got, wanted $wanted"
		sed 's/^/    /' "$WORK/mutation"
		failed=1
	fi
}
mutate_test() {
	mutation 0 'if (((found_cfg >> 2) & 0xf) != 0) {' 'if (0) {'
	mutation 1 'static bool taken;' 'static bool taken; '
	mutation 2 'static bool taken;' 'static bool taken'
	mutation 2 'text that is not there' ''
	# ... and a file the test never sees cannot be broken through it
	if "$HERE/mutate.sh" example_led_test board/ddr.c 'uint32_t level = 2;' 'uint32_t level = 3;' > "$WORK/mutation" 2>&1 ||
		! grep -q "does not include board/ddr.c" "$WORK/mutation"; then
		echo "FAIL: a file the test does not include was taken for one it does"
		failed=1
	fi
	[ "$failed" -ne 0 ] || echo "mutate.sh: 5 checks, ok"
}
job "mutate.sh (on doc/drivers/examples/example_led.c)" mutate_test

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
