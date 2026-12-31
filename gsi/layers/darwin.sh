# shellcheck shell=bash
# Layer 4: iOS, out of the IPSW you have. Nothing of Apple's is in this repository or fetched here: userland/darwin/tools/unpack.sh
# unpacks the IPSW once, and this makes of it
#
#   system.apfs       the system volume, its arm64e code and the shared cache without pointer authentication (pacstrip)
#   root26-ios.apfs   our small image, /darwin: init, the libraries put into iOS's processes, the launchd jobs, the Metal
#                     plug-in where the gpu layer made one, the empty data volume
#   flashboot.apfs    the RAM disk: stage0, which mounts the small image and starts init
#   identity.idnt     which iPhone iOS is told it runs on, from the IPSW's device tree
#   recipe, sums      (GSI_IOS=phone) instead of the system and the identity: how the phone makes them itself (gsi/setup)
#
# The scripts are the phones' (userland/darwin/), told that there is no board: the hardware is Android's, so no phone's firmware goes
# in, and no key or Wi-Fi network of this machine's (SHARE=1). They write beside the IPSW's files, where a phone's own
# images are too: here into a directory of links to them, so that those stay as they are.
layer_about() { echo "iOS from your IPSW: the system, our small image, the RAM disk, the identity"; }

# what root26-darwin.sh, inj26.sh and mkimage26.py write under $IOS: never a link to the phone's
WRITTEN='obj jobsrc jobs26 dyld-strip'
layer_needs() {
	need_file "$IOS/rootfs/System/Library/CoreServices/SystemVersion.plist" \
		"the IPSW you have, unpacked: userland/darwin/tools/unpack.sh IPSW $IOS (IOS=DIR, another place)"
	if [ "$GSI_IOS" = phone ]; then
		need_file "${GSI_IPSW:-/dev/null/none}" "GSI_IPSW=FILE: the IPSW itself, for the recipe"
		need_tool "${RUSTC:-rustc}" "Rust's, for darwin-setup on this machine"
		need_tool java "a JDK: the images' keys are asked of Apple's server"
	fi
	need_file "$IOS/DeviceTree.bin" "$IOS/DeviceTree.bin: unpack.sh makes it, with ipsw"
	need_tool python3
	need "the kernel layer first: it makes the cross compiler" has_cross_compiler
	need_tool "${LDID:-ldid}" "it signs our libraries"
	need_tool "${MKAPFS:-mkapfs}" "apfsprogs' (github.com/linux-apfs/apfsprogs), for the empty data volume; MKAPFS=FILE (tools/apfs/build-mkapfs.sh builds it)"
	if [ -s "$IOS/BuildManifest.plist" ] && [ "$(ios_build)" != "$GSI_FIPS_BUILD" ]; then
		need "GSI_FIPS_BUILD and GSI_FIPS for iOS $(ios_build): these are $GSI_FIPS_BUILD's (userland/darwin/tools/fips26.py)" false
	fi
}
has_cross_compiler() {
	(
		# shellcheck source=../../makedefs/env.sh
		source "$DARWIN_TREE/makedefs/env.sh"
		test -x "$XNUDEPS/host/bin/xnu-clang"
	)
}
ios_build() {
	python3 -c 'import plistlib, sys; print(plistlib.load(open(sys.argv[1], "rb"))["ProductBuildVersion"])' "$IOS/BuildManifest.plist"
}

# recipe FROM WORK: the system as a tree of links into the IPSW's own files (not of copies: how each is stored there is
# what the recipe has), and the recipe of it (gsi/setup/recipe.sh). The tree is beside FROM: links do not leave a volume.
recipe() {
	local from=$1 work=$2 tree=$1/image-tree-gsi
	rm -rf "$tree"
	IOS=$from STAGE0=$work/obj/stage0 LAUNCHDAEMONS=$work/jobs26 WORK=$tree SAPD_DIR=${SAPD_DIR:-} \
		python3 "$DARWIN_TREE/userland/darwin/tools/mkimage26.py" --prune --metal --tree "$D/none.apfs" &&
		IOS=$from IPSW_URL=$GSI_IPSW_URL IPSW_NAME="iOS $(ios_version "$from")" \
			"$GSI/setup/recipe.sh" "$tree" "$GSI_IPSW" "$D/work" "$D" || return 1
	rm -rf "$D/work" "$tree"
}
ios_version() {
	python3 -c 'import plistlib, sys
with open(sys.argv[1], "rb") as f:
    m = plistlib.load(f)
print("{ProductVersion} ({ProductBuildVersion})".format(**m))' "$1/BuildManifest.plist"
}

layer_build() {
	local from=$IOS work=$D/ios f plugin=- gpu
	mkdir -p "$work"
	for f in "$from"/*; do
		case " $WRITTEN " in *" ${f##*/} "*) continue ;; esac
		case ${f##*/} in *-tree | image-tree* | *.apfs | *.tmp) continue ;; esac
		ln -sfn "$f" "$work/${f##*/}"
	done
	export IOS=$work BOARD='' SHARE=1 METAL=1
	unset OBJ
	# the shared cache without pointer authentication, once an IPSW (6 GB)
	# shellcheck source=../../userland/darwin/userland/env.sh
	source "$DARWIN_TREE/userland/darwin/userland/env.sh"
	if [ "$GSI_IOS" = image ] && [ ! -f "$work/dyld-strip/.done" ]; then
		mkdir -p "$work/dyld-strip"
		# shellcheck disable=SC2086  # (GSI_FIPS: the two values)
		"$PACSTRIP" cache "$work/dyld-strip" "$work"/dyld/dyld_shared_cache_arm64e "$work"/dyld/dyld_shared_cache_arm64e.[0-9]* &&
			python3 "$DARWIN_TREE/userland/darwin/tools/fips26.py" "$work/dyld-strip" $GSI_FIPS || return 1
		touch "$work/dyld-strip/.done"
	fi
	if [ "${GSI_STORE:-0}" = 1 ]; then
		export AUTHSTORE=${AUTHSTORE:-1}
		export STOREFRONT=${STOREFRONT:-1}
		export SIGNIN=${SIGNIN:-1}
		export APPSTORED_NO_MIGRATION=${APPSTORED_NO_MIGRATION:-1}
		export STORE_CONF=${STORE_CONF:-"DARWIN_MAKE_TYPES=1;DARWIN_FAKE_MEDIA_TOKEN=1;DARWIN_NO_APPSSO=1;DARWIN_FIX_ICONS=1"}
		[ -n "${SAPD_DIR:-}" ] || [ ! -d "$DARWIN_TREE/../sapd-out" ] || export SAPD_DIR=$DARWIN_TREE/../sapd-out
	fi
	# (the plug-ins of the layer under this one, where it made them)
	gpu=$(dir_of gpu)
	if [ "$GSI_GPU" != none ]; then
		[ ! -f "$gpu/reims-graphics" ] || plugin=$gpu/reims-graphics
		if [ -f "$gpu/gpu-plugin/Gpu" ]; then
			export GPU_PLUGIN=$gpu/gpu-plugin/Gpu
			export GPU_PLIST=$gpu/gpu-plugin/Gpu.plist
		fi
		if [ -f "$gpu/arcturus-engine/ArcturusEngine" ]; then
			export ARCTURUS=$gpu/arcturus-engine/ArcturusEngine
		fi
	fi
	# (JOBS is how many compiles at once to the kernel's build, and which of iOS's jobs to replace to this one)
	unset JOBS
	"$DARWIN_TREE/userland/darwin/userland/inj26.sh" && "$DARWIN_TREE/userland/darwin/userland/root26-darwin.sh" || return 1
	if [ "$GSI_IOS" = phone ]; then
		recipe "$from" "$work" || return 1
	else
		LAUNCHDAEMONS=$work/jobs26 WORK=$work/image-tree python3 "$DARWIN_TREE/userland/darwin/tools/mkimage26.py" --prune --metal \
			"$D/system.apfs" || return 1
		rm -rf "$work/image-tree"
		python3 "$DARWIN_TREE/gsi/loader/mkidentity.py" --blob "$D/identity.idnt" "$work/DeviceTree.bin" || return 1
	fi
	mv "$work/flashboot.apfs" "$D/flashboot.apfs"
	[ "$GSI_IOS" = image ] || export PUBLIC=1
	VAR_MB=$GSI_VAR_MB "$GSI/image/mkroot.sh" "$work/root26-darwin-tree" "$plugin" "$D/root26-ios.apfs"
}
