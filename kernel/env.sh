# shellcheck shell=bash
# source this (from bash) before building the kernel on Linux by hand; kernel/build.sh does it itself.
#
# What is where (each can be set in the environment before sourcing):
#   XNU_SRC         the assembled kernel tree (kernel/assemble.sh makes it), next to the repository
#   XNUDEPS         what the build needs beside the tree: host tools, its own SDK copy, the kernel's two
#                   static libraries (built against this release's headers)
#   DARWIN_RENOIR   optional: a darwin-renoir checkout whose xnu-deps has the host tools (mig, tcsh,
#                   unifdef) and Apple's open sources already; without it kernel/deps/stage1.sh makes them
#   THEOS           theos: the cctools and iPhoneOS16.5.sdk
# Neither the repository nor darwin-renoir is written to.
HAKIOS_KERNEL=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
HAKIOS=$(cd "$HAKIOS_KERNEL/.." && pwd)
export HAKIOS_KERNEL HAKIOS
# shellcheck source=UPSTREAM
source "$HAKIOS_KERNEL/UPSTREAM"
export DARWIN_RENOIR=${DARWIN_RENOIR:-$(cd "$HAKIOS/.." && pwd)/darwin-renoir}
if [ -z "${THEOS:-}" ]; then
	THEOS=$HOME/theos
	[ -d "$THEOS/toolchain/linux/iphone" ] || THEOS=$DARWIN_RENOIR/build-tools/theos
fi
export THEOS
# (named after the release: xnu-12377.121.6 -> xnu-12377-hakios)
export XNU_SRC=${XNU_SRC:-$(cd "$HAKIOS/.." && pwd)/${UPSTREAM_TAG%%.*}-hakios}
export XNUDEPS=${XNUDEPS:-$XNU_SRC-deps}
export PATH=$XNUDEPS/host/bin:$PATH
export XNU_SDK_PATH=$XNUDEPS/sdk/iPhoneOS16.5.xnu.sdk
export XNU_SDK_VERSION=16.5
export XNU_PLATFORM_PATH=$XNUDEPS/sdk/Platforms/iPhoneOS.platform
# Qualcomm's cores up to ARMv8.2 (Cortex-A78/A55 and older) have no pointer authentication: plain arm64
export XNU_ARCH=arm64
# ...but they are ARMv8.2, with its atomics (LSE): the kernel is built for that (kernel/host/xnu-clang adds these to the
# kernel's compiles alone). XNU looks for Apple clang's __ARM_ARCH_8_2__, which upstream clang does not define, to use
# CAS rather than exclusive pairs -- the Edge scheduler (CONFIG_SCHED_EDGE, pexpert BCM2837.h: __ARM_AMP__) refuses to be
# built without -- to save UAO across a switch, and to tell user space the FPU has half precision. Both the phones'
# cores have all of it (Cortex-A55 and A78: ARMv8.2-A, LSE, UAO, FP16); the A78s are what it is tuned for.
export XNU_CPU_FLAGS="-march=armv8.2-a -mtune=cortex-a78 -D__ARM_ARCH_8_2__=1"
