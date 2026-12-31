# shellcheck shell=bash
# source this (from bash) for the cross compiler that builds iOS's side of the GSI; makedefs/toolchain.sh makes it.
#
# What is where (each can be set in the environment before sourcing):
#   XNUDEPS         the host tools and the SDK's links, next to the repository
#   DARWIN_RENOIR   optional: a darwin-renoir checkout with theos in it
#   THEOS           theos: the cctools and iPhoneOS16.5.sdk
# Neither the repository nor darwin-renoir is written to.
DARWIN_KERNEL=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DARWIN_TREE=$(cd "$DARWIN_KERNEL/.." && pwd)
export DARWIN_KERNEL DARWIN_TREE
export DARWIN_RENOIR=${DARWIN_RENOIR:-$(cd "$DARWIN_TREE/.." && pwd)/darwin-renoir}
if [ -z "${THEOS:-}" ]; then
	THEOS=$HOME/theos
	[ -d "$THEOS/toolchain/linux/iphone" ] || THEOS=$DARWIN_RENOIR/build-tools/theos
fi
export THEOS
export XNUDEPS=${XNUDEPS:-$(cd "$DARWIN_TREE/.." && pwd)/xnu-12377-darwin-deps}
export PATH=$XNUDEPS/host/bin:$PATH
export XNU_SDK_VERSION=${XNU_SDK_VERSION:-16.5}
export XNU_SDK_PATH=$XNUDEPS/sdk/iPhoneOS16.5.xnu.sdk
export XNU_PLATFORM_PATH=$XNUDEPS/sdk/Platforms/iPhoneOS.platform
