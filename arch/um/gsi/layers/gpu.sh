# shellcheck shell=bash
# Layer 3, which an image can be without (GSI_GPU=none, the default): Metal on the phone's GPU. darwin-gpud answers the
# kernel's GPU with the phone's own driver, and the plug-in is what Metal loads in iOS's processes:
#
#   GSI_GPU=gpud    darwin-gpud over reims-vgpu (REIMS=its checkout, built for aarch64-linux-android; not part of this
#                   repository) on the phone's Vulkan, with its Metal plug-in (MACOS_SDK=a macOS 26.5 SDK)
#   MESA_SRC=DIR    Mesa 26.3's Turnip too, for an Adreno whose own driver lacks what reims-vgpu wants
#   GSI_ARCTURUS=1  this tree's Metal engine beside it (graphics/arcturus, darwin/userland/arcturus.sh), straight on kgsl,
#                   for the Adreno it knows: the A635 family (arch/um/gpud/kgsl.cpp asks chip.hpp)
#
# Without it iOS draws with CoreAnimation on the processors: slower, no Metal, and nothing here to build it needs a GPU's.
layer_about() { echo "Metal on the phone's GPU: darwin-gpud and the plug-in"; }
layer_off() { [ "$GSI_GPU" = none ] && echo "GSI_GPU=none: CoreAnimation draws on the processors"; }

layer_needs() {
	need "GSI_GPU to be none or gpud, not \"$GSI_GPU\"" test "$GSI_GPU" = gpud
	need "Android's NDK" um_ndk
	need_file "${REIMS:-/dev/null/none}/target/aarch64-linux-android/release/libreims_vgpu_c.a" \
		"REIMS=DIR: reims-vgpu's checkout, built (cargo build -p reims-vgpu-c --release --target aarch64-linux-android)"
	need "MACOS_SDK=DIR: a macOS 26.5 SDK, for the plug-in" test -d "${MACOS_SDK:-/dev/null/none}/System/Library/Frameworks/Metal.framework"
	need_tool ldid "it signs the plug-in"
	if [ -n "$MESA_SRC" ]; then
		need "MESA_SRC to be Mesa's source" test -f "$MESA_SRC/meson.build"
		need_tool meson
		need_tool ninja
	fi
	[ "$GSI_ARCTURUS" != 1 ] || need_tool meson "Mesa's shader compiler, for the engine"
}

layer_build() {
	# shellcheck source=../../../../kernel/env.sh
	source "$DARWIN_TREE/kernel/env.sh"
	"$UM/gpud/build.sh" "$D" && mv "$D/darwin-gpud.stripped" "$D/darwin-gpud" && "$UM/gpud/bundle.sh" "$D" || return 1
	rm -rf "$D/obj" "$D/arcturus"
	if [ -n "$MESA_SRC" ]; then "$UM/gpud/turnip.sh" "$D" || return 1; fi
	if [ "$GSI_ARCTURUS" = 1 ]; then
		(export OBJ=$D/arcturus-engine && "$DARWIN_TREE/darwin/userland/arcturus.sh") || return 1
		echo "Arcturus Engine's plug-in is in root26-ios.apfs" > "$D/arcturus"
	fi
}
