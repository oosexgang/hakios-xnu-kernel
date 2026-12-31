# shellcheck shell=bash
# Layer 1: the kernel, XNU as a Linux program. This branch has no kernel sources: the kernel is taken as a file, built on the
# kernel's branch, and given with GSI_KERNEL=FILE or put in this layer's directory.
layer_about() { echo "XNU as a Linux program: kernel, taken ready (GSI_KERNEL=FILE)"; }

have_kernel() { [ -f "${GSI_KERNEL:-$D/kernel}" ] || { echo "${GSI_KERNEL:-$D/kernel}: none"; return 1; }; }

layer_needs() {
	need "a built kernel (GSI_KERNEL=FILE, or $D/kernel)" have_kernel
}

layer_build() {
	[ -z "${GSI_KERNEL:-}" ] || cp "$GSI_KERNEL" "$D/kernel"
}
