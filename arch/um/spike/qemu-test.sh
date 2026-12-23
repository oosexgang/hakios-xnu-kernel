#!/bin/bash
# Run the arch/um spike under QEMU on an arm64 Linux kernel: KERNEL=Image (or an EFI zboot vmlinuz) qemu-test.sh
#   CPU=cortex-a76 (default) or another QEMU CPU; the run powers off by itself, its output is the console's.
set -euo pipefail
cd "$(dirname "$0")"
KERNEL=${KERNEL:?KERNEL=path to an arm64 Linux kernel}
OUT=${OUT:-build}
R=$(mktemp -d)
trap 'rm -rf "$R"' EXIT
mkdir -p "$R/proc" "$R/dev"
cp "$OUT/init" "$OUT/um-host" "$OUT/stub" "$OUT/guest.bin" "$R/"
(cd "$R" && find . | cpio -o -H newc --quiet) | gzip -1 > "$OUT/initramfs.gz"
timeout ${TIMEOUT:-300} qemu-system-aarch64 -M virt -cpu "${CPU:-cortex-a76}" -smp 2 -m 512 -nographic -no-reboot \
	-kernel "$KERNEL" -initrd "$OUT/initramfs.gz" -append "console=ttyAMA0 quiet panic=-1 rdinit=/init"
