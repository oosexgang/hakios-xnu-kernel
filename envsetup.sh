# shellcheck shell=bash
# HakiOS environment setup helper.
# Usage:
#   source ./envsetup.sh
#   lunch hakios_redwood-userdebug    # or: breakfast redwood
#   mka bootimage                    # pack out/target/product/<device>/boot.img
#   mka package                      # build out/target/product/<device>/ product bundle

HAKIOS_TOP=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
export HAKIOS_TOP
export TARGET_PRODUCT="${TARGET_PRODUCT:-hakios_redwood}"
export TARGET_DEVICE="${TARGET_DEVICE:-redwood}"
export TARGET_BUILD_VARIANT="${TARGET_BUILD_VARIANT:-userdebug}"
export OUT_DIR="${OUT_DIR:-$HAKIOS_TOP/out}"

lunch() {
	local spec="${1:-hakios_redwood-userdebug}"
	local prod="${spec%%-*}"
	local variant="${spec#*-}"
	if [ "$variant" = "$spec" ]; then
		variant="userdebug"
	fi
	local dev="${prod#hakios_}"
	export TARGET_PRODUCT="$prod"
	export TARGET_DEVICE="$dev"
	export TARGET_BUILD_VARIANT="$variant"
	export HAKIOS_PRODUCT_OUT="$OUT_DIR/target/product/$dev"
	echo "============================================"
	echo "TARGET_PRODUCT=$TARGET_PRODUCT"
	echo "TARGET_DEVICE=$TARGET_DEVICE"
	echo "TARGET_BUILD_VARIANT=$TARGET_BUILD_VARIANT"
	echo "OUT=$HAKIOS_PRODUCT_OUT"
	echo "============================================"
}

breakfast() {
	local dev="${1:-redwood}"
	lunch "hakios_${dev}-userdebug"
}

mka() {
	local target="${1:-package}"
	shift || true
	case "$target" in
	bootimage)
		make -C "$HAKIOS_TOP" bootimage DEVICE="${TARGET_DEVICE:-redwood}" VARIANT="${TARGET_BUILD_VARIANT:-userdebug}" "$@"
		;;
	package)
		make -C "$HAKIOS_TOP" package DEVICE="${TARGET_DEVICE:-redwood}" VARIANT="${TARGET_BUILD_VARIANT:-userdebug}" "$@"
		;;
	arcturus)
		make -C "$HAKIOS_TOP/graphics/arcturus" check helper-test helper "$@"
		;;
	*)
		make -C "$HAKIOS_TOP" "$target" "$@"
		;;
	esac
}
