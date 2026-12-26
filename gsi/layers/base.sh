# shellcheck shell=bash
# Layer 0: Google's Android GSI, which everything else is put into and none of which is made here. Android's init, its
# servicemanagers and the native services the vendor's HALs speak to come from it, and adb; its framework never starts
# (mkgsi.sh takes the zygote's jobs out). The phone's own kernel, boot image and vendor partition are under it and are
# not touched by any layer.
layer_about() { echo "Google's Android GSI (aosp_arm64), given: init, the services the vendor's HALs need, adb"; }

layer_needs() {
	if [ -z "$GSI_BASE" ]; then
		need "GSI_BASE=system.img: aosp_arm64's, unpacked, of the phone's vendor's Android release or a newer one" false
		return
	fi
	need_file "$GSI_BASE" "GSI_BASE=$GSI_BASE to be there"
	# (an ext4 system.img says so at 0x438: 53 ef; a sparse one, as fastboot takes, begins 3a ff 26 ed)
	need "GSI_BASE to be an ext4 image, not the sparse or the zipped one (simg2img, unzip)" is_ext4 "$GSI_BASE"
}
is_ext4() { [ "$(dd if="$1" bs=1 skip=1080 count=2 2> /dev/null | od -An -tx1 | tr -d ' \n')" = 53ef ]; }

layer_build() { echo "$GSI_BASE" > "$D/given"; }
