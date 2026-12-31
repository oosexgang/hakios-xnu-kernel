# shellcheck shell=bash
# Layer 3, which an image can be without (GSI_GPU=none, the default): Metal on the phone's GPU. darwin-gpud answers the
# kernel's GPU with the phone's own driver, and the plug-in is what Metal loads in iOS's processes:
#
#   GSI_GPU=arcturus  darwin-gpud on the Adreno's own kgsl, and this tree's Metal engine (arcturus,
#                   userland/darwin/userland/arcturus.sh), for the Adreno it knows: the A635 family (gsi/gpud/kgsl.cpp asks
#                   chip.hpp). Another phone's GPU: its OpenGL ES, for CoreAnimation alone, or, asked for on the phone
#                   (start.sh, the file "vulkan"), the same engine over its Vulkan driver. Nothing but this repository
#                   and Mesa's shader compiler, which userland/arcturus/tools/mk-mesa.sh gets
#                   RUST=1: the engine with its core in Rust, without which there is no Vulkan in it (cargo and rustc)
#   GSI_GPU=gpud    darwin-gpud over reims-vgpu (REIMS=its checkout, built for aarch64-linux-android; not part of this
#                   repository) on the phone's Vulkan, with its Metal plug-in (MACOS_SDK=a macOS 26.5 SDK)
#   MESA_SRC=DIR    Mesa 26.3's Turnip too, for an Adreno whose own driver lacks what reims-vgpu wants
#   GSI_ARCTURUS=1  Arcturus Engine beside it, for that family
#
# Without it iOS draws with CoreAnimation on the processors: slower, no Metal, and nothing here to build it needs a GPU's.
layer_about() { echo "Metal on the phone's GPU: darwin-gpud and the plug-in"; }
layer_off() { [ "$GSI_GPU" = none ] && echo "GSI_GPU=none: CoreAnimation draws on the processors"; }

with_arcturus() { [ "$GSI_GPU" = arcturus ] || [ "$GSI_ARCTURUS" = 1 ]; }

layer_needs() {
	local t
	case $GSI_GPU in arcturus | gpud) ;; *) need "GSI_GPU to be none, arcturus or gpud, not \"$GSI_GPU\"" false ;; esac
	need "Android's NDK" gsi_ndk
	need_tool "${LDID:-ldid}" "it signs the plug-in"
	if with_arcturus; then
		for t in meson ninja bison flex; do need_tool $t "Mesa's shader compiler is built with it, for the engine"; done
	fi
	[ "$GSI_GPU" = gpud ] || return 0
	need_file "${REIMS:-/dev/null/none}/target/aarch64-linux-android/release/libreims_vgpu_c.a" \
		"REIMS=DIR: reims-vgpu's checkout, built (cargo build -p reims-vgpu-c --release --target aarch64-linux-android)"
	need "MACOS_SDK=DIR: a macOS 26.5 SDK, for the plug-in" test -d "${MACOS_SDK:-/dev/null/none}/System/Library/Frameworks/Metal.framework"
	if [ -n "$MESA_SRC" ]; then
		need "MESA_SRC to be Mesa's source" test -f "$MESA_SRC/meson.build"
		need_tool meson
		need_tool ninja
	fi
}

layer_build() {
	# shellcheck source=../../makedefs/env.sh
	source "$DARWIN_TREE/makedefs/env.sh"
	if [ -d "$DARWIN_TREE/../rust/bin" ] && ! command -v cargo > /dev/null 2>&1; then
		export PATH="$DARWIN_TREE/../rust/bin:$PATH"
	fi
	if [ "${RUST:-}" = 0 ]; then
		RUST=
	elif [ -z "${RUST:-}" ] && command -v cargo > /dev/null 2>&1 && command -v rustc > /dev/null 2>&1; then
		export RUST=1
	fi
	rm -rf "$D/obj" "$D/arcturus" "$D/arcturus-engine" "$D/gpu-plugin" "$D/reims-graphics" "$D/libvulkan_freedreno.so"
	if [ "$GSI_GPU" = gpud ]; then
		"$GSI/gpud/build.sh" "$D" && "$GSI/gpud/bundle.sh" "$D" || return 1
		rm -rf "$D/obj"
		if [ -n "$MESA_SRC" ]; then "$GSI/gpud/turnip.sh" "$D" || return 1; fi
	else
		REIMS='' "$GSI/gpud/build.sh" "$D" || return 1
	fi
	mv "$D/darwin-gpud.stripped" "$D/darwin-gpud"
	if with_arcturus; then
		if [ "${GSI_METAL_ENGINE:-hxnu}" = hxnu ] && [ -x "$DARWIN_TREE/../hxnu-rel/gpu/build.sh" ]; then
			hxnu_gpu=$DARWIN_TREE/../hxnu-rel/gpu
			hxnu_deps=${XNUDEPS:-}
			[ -d "$DARWIN_TREE/../xnu-12377-hxnu-deps" ] && hxnu_deps=$DARWIN_TREE/../xnu-12377-hxnu-deps
			hxnu_ld=${DARWIN_LD:-}
			[ -n "$hxnu_ld" ] && [ -x "$hxnu_ld" ] || hxnu_ld=$(command -v ld64 2>/dev/null || echo /Library/Developer/CommandLineTools/usr/bin/ld)
			mkdir -p "$D/gpu-plugin"
			(
				unset DARWIN_KERNEL DARWIN_TREE BUILD_CONFIG UPSTREAM_TAG XNU_SRC XNU_SDK_PATH XNU_PLATFORM_PATH XNU_ARCH XNU_CPU_FLAGS
				OBJ="$D/gpu-plugin" XNUDEPS="$hxnu_deps" DARWIN_LD="$hxnu_ld" RUST="${RUST:-}" JOBS="${JOBS:-4}" \
					"$hxnu_gpu/build.sh"
			) || return 1
			cp "$hxnu_gpu/metal/Gpu.plist" "$D/gpu-plugin/Gpu.plist"
			echo "Gpu Engine's plug-in is in root26-ios.apfs" > "$D/arcturus"
		else
			(export OBJ=$D/arcturus-engine && "$DARWIN_TREE/userland/darwin/userland/arcturus.sh") || return 1
			# (start.sh reads the second line: only the engine with its Rust core can draw through Vulkan)
			echo "Arcturus Engine's plug-in is in root26-ios.apfs" > "$D/arcturus"
		fi
		if [ -n "${RUST:-}" ]; then echo vulkan >> "$D/arcturus"; fi
	fi
}
