# shellcheck shell=bash
# Layer 1: XNU as a Linux program. The kernel this repository builds for the phones, compiled as user code
# (MACHINE_CONFIG=GSI, Apple's xnu_libraries mode), with gsi/kernel and gsi/drivers in the place of the machine:
# kernel.gsi, a static Mach-O the launcher loads. One kernel for every phone.
layer_about() { echo "XNU as a Linux program (MACHINE_CONFIG=$GSI_MACHINE): kernel.gsi"; }

in_env() { # COMMAND...: with makedefs/env.sh's settings (the tree, its tools)
	(
		# shellcheck source=../../makedefs/env.sh
		source "$DARWIN_TREE/makedefs/env.sh"
		"$@"
	)
}
tree_is_there() { [ -d "$XNU_SRC/osfmk" ] || { echo "$XNU_SRC: none"; return 1; }; }

layer_needs() {
	need "the kernel's tree: makedefs/assemble.sh DIR makes it (doc/building/building.md), XNU_SRC=DIR" in_env tree_is_there
	need_tool cc
	need_tool make
}

layer_build() {
	export MACHINE_CONFIG=$GSI_MACHINE
	# (the tree as the repository is now: what was changed in it and not exported stops this)
	# shellcheck disable=SC2086  # (GSI_KERNEL_MAKE is words)
	in_env sh -c '"$DARWIN_TREE/makedefs/assemble.sh" --update "$XNU_SRC"' &&
		"$DARWIN_TREE/makedefs/build.sh" $GSI_KERNEL_MAKE &&
		"$GSI/host/link.sh" "$D"
}
