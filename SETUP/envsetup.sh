# shellcheck shell=bash
# Darwin environment setup helper.
# Usage:
#   source SETUP/envsetup.sh
#   lunch darwin_redwood-userdebug    # or: breakfast redwood
#   mka bootimage                    # pack out/target/product/<device>/boot.img
#   mka package                      # build out/target/product/<device>/ product bundle

DARWIN_TOP=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
export DARWIN_TOP
export TARGET_PRODUCT="${TARGET_PRODUCT:-darwin_redwood}"
export TARGET_DEVICE="${TARGET_DEVICE:-redwood}"
export TARGET_BUILD_VARIANT="${TARGET_BUILD_VARIANT:-userdebug}"
export OUT_DIR="${OUT_DIR:-$DARWIN_TOP/out}"

lunch() {
	local spec="${1:-darwin_redwood-userdebug}"
	local prod="${spec%%-*}"
	local variant="${spec#*-}"
	if [ "$variant" = "$spec" ]; then
		variant="userdebug"
	fi
	local dev="${prod#darwin_}"
	export TARGET_PRODUCT="$prod"
	export TARGET_DEVICE="$dev"
	export TARGET_BUILD_VARIANT="$variant"
	export DARWIN_PRODUCT_OUT="$OUT_DIR/target/product/$dev"
	echo "============================================"
	echo "TARGET_PRODUCT=$TARGET_PRODUCT"
	echo "TARGET_DEVICE=$TARGET_DEVICE"
	echo "TARGET_BUILD_VARIANT=$TARGET_BUILD_VARIANT"
	echo "OUT=$DARWIN_PRODUCT_OUT"
	echo "============================================"
}

breakfast() {
	local dev="${1:-redwood}"
	lunch "darwin_${dev}-userdebug"
}

mka() {
	local target="${1:-package}"
	shift || true
	case "$target" in
	bootimage)
		make -C "$DARWIN_TOP" bootimage DEVICE="${TARGET_DEVICE:-redwood}" VARIANT="${TARGET_BUILD_VARIANT:-userdebug}" "$@"
		;;
	package)
		make -C "$DARWIN_TOP" package DEVICE="${TARGET_DEVICE:-redwood}" VARIANT="${TARGET_BUILD_VARIANT:-userdebug}" "$@"
		;;
	arcturus)
		make -C "$DARWIN_TOP/userland/arcturus" check helper-test helper "$@"
		;;
	*)
		make -C "$DARWIN_TOP" "$target" "$@"
		;;
	esac
}
