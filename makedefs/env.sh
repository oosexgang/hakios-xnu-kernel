# shellcheck shell=bash
# source this (from bash) before building the kernel by hand; makedefs/build.sh does it itself.
#
# What is where (each can be set in the environment before sourcing):
#   XNU_SRC         the assembled kernel tree (makedefs/assemble.sh makes it), next to the repository
#   XNUDEPS         what the build needs beside the tree: host tools, its own SDK copy, the kernel's two
#                   static libraries (built against this release's headers)
#   DARWIN_RENOIR   optional: a darwin-renoir checkout whose xnu-deps has the host tools (mig, tcsh,
#                   unifdef) and Apple's open sources already; without it makedefs/deps/stage1.sh makes them
#   THEOS           theos: the cctools and iPhoneOS16.5.sdk
# Neither the repository nor darwin-renoir is written to.
DARWIN_KERNEL=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DARWIN_TREE=$(cd "$DARWIN_KERNEL/.." && pwd)
export DARWIN_KERNEL DARWIN_TREE
# shellcheck source=UPSTREAM
source "$DARWIN_KERNEL/UPSTREAM"
# the build's configuration: SETUP/build.config.arm64 (with build.config.common), or the file
# there that BUILD_CONFIG names; what the environment sets already is kept
BUILD_CONFIG=${BUILD_CONFIG:-build.config.arm64}
# shellcheck source=../SETUP/build.config.arm64
source "$DARWIN_TREE/SETUP/$BUILD_CONFIG"
export DARWIN_RENOIR=${DARWIN_RENOIR:-$(cd "$DARWIN_TREE/.." && pwd)/darwin-renoir}
if [ -z "${THEOS:-}" ]; then
	THEOS=$HOME/theos
	[ -d "$THEOS/toolchain/linux/iphone" ] || THEOS=$DARWIN_RENOIR/build-tools/theos
fi
export THEOS
# (named after the release: xnu-12377.121.6 -> xnu-12377-darwin)
export XNU_SRC=${XNU_SRC:-$(cd "$DARWIN_TREE/.." && pwd)/${UPSTREAM_TAG%%.*}-darwin}
export XNUDEPS=${XNUDEPS:-$XNU_SRC-deps}
export PATH=$XNUDEPS/host/bin:$PATH
export XNU_SDK_PATH=$XNUDEPS/sdk/iPhoneOS16.5.xnu.sdk
export XNU_SDK_VERSION
export XNU_PLATFORM_PATH=$XNUDEPS/sdk/Platforms/iPhoneOS.platform
# (XNU_ARCH: arm64, without pointer authentication, from the build's configuration)
export XNU_ARCH
# The phones' cores are ARMv8.2, with its atomics (LSE): the kernel is built for that (makedefs/host/xnu-clang adds these to
# the kernel's compiles alone). XNU looks for Apple clang's __ARM_ARCH_8_2__, which upstream clang does not define, to use
# CAS rather than exclusive pairs -- the Edge scheduler (CONFIG_SCHED_EDGE, pexpert BCM2837.h: __ARM_AMP__) refuses to be
# built without -- to save UAO across a switch, and to tell user space the FPU has half precision. The Snapdragons'
# cores have all of it (Cortex-A55 and A78: ARMv8.2-A, LSE, UAO, FP16); the A78s are what it is tuned for. A machine of
# older cores (an ARMv8.0 QEMU CPU) sets XNU_CPU_FLAGS= empty.
export XNU_CPU_FLAGS="${XNU_CPU_FLAGS--march=armv8.2-a -mtune=cortex-a78 -D__ARM_ARCH_8_2__=1}"
