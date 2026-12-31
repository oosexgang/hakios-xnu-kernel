# shellcheck shell=bash
# Layer 5: the image. The files of the layers under it (files.list) are linked into one directory, machine/, and mkgsi.sh
# puts them into a copy of Google's image with debugfs, no root: init's jobs changed so that it starts the machine and not
# Android's framework, a SELinux domain, the footer DSU's verity wants, signed with AVB_KEY.
#
# Two images of one key differ where their files do and nowhere else: mkpatch.py makes a patch of the two for a phone that
# has the older one, a few megabytes for a new kernel. mkgsi.sh's UPDATE=1 does the same work on an image given to it.
layer_about() { echo "all of it into Google's image, signed, for DSU: $(image_name)"; }

layer_needs() {
	local t l f
	for t in debugfs resize2fs e2fsck; do need_tool $t "e2fsprogs'"; done
	need_tool avbtool "AOSP's (external/avb), one Python file"
	need_tool openssl
	need_tool unzip
	need_tool perl
	# (asked of this layer alone: "all" makes them first)
	if [ "${wanted[*]:-}" = image ]; then
		for l in kernel host darwin; do
			for f in $(files_of "$l" must); do need_file "$(dir_of "$l")/$f" "$f, of the $l layer"; done
		done
	fi
}

layer_build() {
	local l f machine=$GSI_OUT/machine name image
	name=$(image_name)
	image=$D/$name
	rm -rf "$machine"
	mkdir -p "$machine"
	for l in kernel host gpu darwin; do
		[ "$l" != gpu ] || [ "$GSI_GPU" != none ] || continue
		for f in $(files_of "$l"); do
			[ ! -s "$(dir_of "$l")/$f" ] || ln -s "$(dir_of "$l")/$f" "$machine/$f"
		done
	done
	if [ -z "$AVB_KEY" ]; then
		# (one key for every image made here: with another the footer and the hashtree's salt change, and an update is
		# the whole image)
		export AVB_KEY=$GSI_OUT/avb.pem
		[ -s "$AVB_KEY" ] || (umask 077 && openssl genrsa -out "$AVB_KEY" 4096 2> /dev/null) || return 1
	fi
	"$GSI/image/mkgsi.sh" "$GSI_BASE" "$image.new" "$machine" && mv -f "$image.new" "$image" || return 1
	(cd "$D" && sha256sum "$name" > "$name.sha256")
	say "$image: DSU Sideloader or gsi_tool installs it, or $(dir_of host)/dsuput where gsid will not (doc/gsi/gsi.md)"
}
