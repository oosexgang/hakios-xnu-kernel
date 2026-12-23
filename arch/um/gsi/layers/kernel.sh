# shellcheck shell=bash
# Layer 1: XNU as a Linux program. The kernel this repository builds for the phones, compiled as user code
# (MACHINE_CONFIG=UM, Apple's xnu_libraries mode), with arch/um/kernel and arch/um/drivers in the place of the machine:
# kernel.um, a static Mach-O the launcher loads. One kernel for every phone.
layer_about() { echo "XNU as a Linux program (MACHINE_CONFIG=$GSI_MACHINE): kernel.um"; }

in_env() { # COMMAND...: with kernel/env.sh's settings (the tree, its tools)
	(
		# shellcheck source=../../../../kernel/env.sh
		source "$DARWIN_TREE/kernel/env.sh"
		"$@"
	)
}
tree_is_there() { [ -d "$XNU_SRC/osfmk" ] || { echo "$XNU_SRC: none"; return 1; }; }

layer_needs() {
	need "the kernel's tree: kernel/assemble.sh DIR makes it (Documentation/building.md), XNU_SRC=DIR" in_env tree_is_there
	need_tool cc
	need_tool make
}

layer_build() {
	export MACHINE_CONFIG=$GSI_MACHINE
	# (the tree as the repository is now: what was changed in it and not exported stops this)
	in_env sh -c '"$DARWIN_TREE/kernel/assemble.sh" --update "$XNU_SRC"' &&
		# shellcheck disable=SC2086  # (words)
		"$DARWIN_TREE/kernel/build.sh" $GSI_KERNEL_MAKE &&
		"$UM/host/link.sh" "$D"
}
