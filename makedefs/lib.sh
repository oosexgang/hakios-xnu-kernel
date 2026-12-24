# shellcheck shell=bash disable=SC2034  # sourced: its variables are used by the scripts that source it
# Shared by makedefs/assemble.sh, export.sh and verify.sh (sourced, not run).
#
# The kernel is kept as three things:
#   UPSTREAM          which Apple release it is made from
#   OVERLAY_DIRS      the files Darwin adds, each at its path in Apple's tree, from the repository's top: bsd/kern/kern_minimac.c,
#                     osfmk/arm64/psci_smp.c, iokit/Kernel/ ...
#   OVERLAY_PLACES    ... but for a few directories that are kept apart here and are another of the tree's: the drivers, a
#                     directory for each kind, which are all bsd/dev/board/ there, and the GSI's
#   patches/          the changes to Apple's own files, one patch a topic (patches/series)
# and an "assembled tree" is a checkout of the release with the overlay copied in and the patches
# applied: what is compiled, and where the kernel is worked on. It is a git repository of its own:
#   tag upstream      Apple's release
#   tag assembled     what the last assemble.sh put there (a commit on top of upstream)
#   branch darwin     the working branch
KERNEL_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO_DIR=$(cd "$KERNEL_DIR/.." && pwd)
# The directories of the top whose files are the tree's at the same path. Everything in them is but a README.md and a
# Kconfig, which are the repository's (tools/bootargs.py and tools/check-links.py read both lists as well).
OVERLAY_DIRS=(bsd config EXTERNAL_HEADERS iokit libkern osfmk pexpert/pexpert)
# A directory of the repository and the directory of the tree its files are, each "REPOSITORY:TREE".
OVERLAY_PLACES=(
	"bsd/dev/board/core:bsd/dev/board"
	"bsd/dev/board/virtio:bsd/dev/board"
	"bsd/dev/board/input:bsd/dev/board"
	"bsd/dev/board/sensors:bsd/dev/board"
	"bsd/dev/board/power:bsd/dev/board"
	"bsd/dev/board/cpufreq:bsd/dev/board"
	"bsd/dev/board/gpu:bsd/dev/board"
	"bsd/dev/board/video:bsd/dev/board"
	"bsd/dev/board/sound:bsd/dev/board"
	"bsd/dev/board/media:bsd/dev/board"
	"bsd/dev/board/bluetooth:bsd/dev/board"
	"bsd/dev/board/net:bsd/dev/board"
	"bsd/dev/board/modem:bsd/dev/board"
	"bsd/dev/board/storage:bsd/dev/board"
	"bsd/dev/board/soc:bsd/dev/board"
	"gsi/kernel:osfmk/gsi"
	"gsi/drivers:bsd/dev/gsi"
	"gsi/iokit:iokit/Kernel"
	"gsi/pexpert:pexpert/pexpert/arm64"
	"gsi/config:config"
)

# overlay_view DIR: every file of the overlay at its path in the kernel's tree, as a link to the repository's file
# (DIR/bsd/dev/board/thermal.c, DIR/bsd/sys/board/input.h, ...): what the host's tests compile the kernel's files in,
# with the same paths the kernel's build has
overlay_view() {
	local view=$1 file tree
	mkdir -p "$view"
	while IFS=$'\t' read -r file tree; do
		mkdir -p "$view/$(dirname "$tree")"
		ln -sfn "$REPO_DIR/$file" "$view/$tree"
	done < <(overlay_files)
}

# overlay_files: every file the overlay adds to the tree, one a line, "REPOSITORY-PATH<tab>TREE-PATH" (the first
# relative to the repository's top), those at their own path first, then each place's
overlay_files() {
	local place dir prefix apart=() dirs=()
	for place in "${OVERLAY_PLACES[@]}"; do apart+=(! -path "${place%%:*}/*"); done
	for dir in "${OVERLAY_DIRS[@]}"; do [ ! -d "$REPO_DIR/$dir" ] || dirs+=("$dir"); done
	[ ${#dirs[@]} = 0 ] || (cd "$REPO_DIR" && find "${dirs[@]}" -type f ! -name README.md ! -name Kconfig "${apart[@]}" | LC_ALL=C sort) |
		awk '{ printf "%s\t%s\n", $0, $0 }'
	for place in "${OVERLAY_PLACES[@]}"; do
		dir=${place%%:*} prefix=${place#*:}
		[ -d "$REPO_DIR/$dir" ] || continue
		(cd "$REPO_DIR/$dir" && find . -type f ! -name README.md ! -name Kconfig | sed 's|^\./||' | LC_ALL=C sort) |
			awk -v d="$dir" -v p="$prefix" '{ printf "%s/%s\t%s/%s\n", d, $0, p, $0 }'
	done
}

# in_repository TREE-PATH: where the repository keeps a file of the tree that is not Apple's. Where several directories
# are one of the tree (the drivers'), it is the one that has the file; a file none of them has, made in the tree, goes to
# the first of them. One in a directory neither list has is nowhere: nothing is said, and it fails.
in_repository() {
	local place dir first=''
	[ ! -f "$REPO_DIR/$1" ] || { echo "$1"; return 0; }
	for place in "${OVERLAY_PLACES[@]}"; do
		dir=${place%%:*}
		case "$1" in
		"${place#*:}"/*)
			[ ! -f "$REPO_DIR/$dir/${1#"${place#*:}"/}" ] || { echo "$dir/${1#"${place#*:}"/}"; return 0; }
			# (the GSI's are its own: a new file of iokit/Kernel or config is not taken for one)
			case "$dir" in bsd/*) [ -n "$first" ] || first=$dir/${1#"${place#*:}"/} ;; esac
			;;
		esac
	done
	[ -z "$first" ] || { echo "$first"; return 0; }
	for place in "${OVERLAY_PLACES[@]}"; do
		case "$place" in
		gsi/kernel:* | gsi/drivers:*) case "$1" in "${place#*:}"/*) echo "${place%%:*}/${1#"${place#*:}"/}"; return 0 ;; esac ;;
		esac
	done
	for dir in "${OVERLAY_DIRS[@]}"; do
		case "$1" in "$dir"/*) echo "$1"; return 0 ;; esac
	done
	return 1
}

# in_tree FILE: where a file is in the kernel's tree, given as the repository has it (bsd/dev/board/power/thermal.c) or as
# the tree does (bsd/dev/board/thermal.c, and any file of Apple's)
in_tree() {
	local place dir
	for place in "${OVERLAY_PLACES[@]}"; do
		dir=${place%%:*}
		case "$1" in "$dir"/*) [ ! -e "$REPO_DIR/$1" ] || { echo "${place#*:}/${1#"$dir"/}"; return 0; } ;; esac
	done
	echo "$1"
}
PATCHES=$KERNEL_DIR/patches
SERIES=$PATCHES/series
# shellcheck source=UPSTREAM
source "$KERNEL_DIR/UPSTREAM"

log() { echo "${0##*/}: $*"; }
die() { echo "${0##*/}: $*" >&2; exit 1; }

# Files the build makes inside the tree: never part of the kernel's sources. (The board table is made
# from the device packages that are there when the kernel is built, the configuration's kconfig.h from Kconfig and
# KCONFIG_FRAGMENTS: tools/gen_headers.py. The touch
# firmware's header is matched by a pattern: a tree made before the drivers' files were renamed has it
# under its older name, and it is still the build's, not a change of someone's.)
TREE_EXCLUDES=(/BUILD/ /bsd/dev/board/focaltech_fw.h /bsd/dev/board/board_table.h /bsd/dev/board/board_fields.h /bsd/dev/board/kconfig.h '*.orig' '*.rej')

# tree_excludes DIR: tell the tree's git which files are the build's. Written anew each time, so that
# a tree made before the list grew learns of what was added.
tree_excludes() {
	mkdir -p "$1/.git/info"
	{
		echo "# makedefs/lib.sh (TREE_EXCLUDES): what the build makes in this tree"
		printf '%s\n' "${TREE_EXCLUDES[@]}"
	} > "$1/.git/info/exclude"
}

# A FocalTech controller's firmware is the vendor's and not ours to publish (tools/mk-focaltech-fw.py makes
# the header from a phone's own file): this empty one keeps bsd/dev/board/input/goodix.c compiling where there is none.
focaltech_stub() {
	printf '%s\n' '/* A stub: no FocalTech firmware (see tools/mk-focaltech-fw.py) */' \
		'#ifndef _DARWIN_FOCALTECH_FW_H' '#define _DARWIN_FOCALTECH_FW_H' '#define FOCALTECH_FW_LENGTH 0' \
		'static const unsigned char focaltech_fw[1] = { 0 };' '#endif'
}

# The patches of the series, in order.
series_patches() {
	awk '!/^[[:space:]]*(#|$)/ && !seen[$1]++ { print $1 }' "$SERIES"
}

# patch_for FILE: the patch a file of the tree belongs to -- the first line of the series with a
# pattern that matches it (a directory ending in /, a path, or a glob). Nothing if none does.
patch_for() {
	local file=$1 patch pattern
	while read -r patch patterns; do
		case "$patch" in ''|'#'*) continue ;; esac
		for pattern in $patterns; do
			[ "${pattern%/}" = "$pattern" ] || pattern="$pattern*"  # a directory: everything in it
			# shellcheck disable=SC2254  # the pattern is meant to be a glob
			case "$file" in
			$pattern) echo "$patch"; return 0 ;;
			esac
		done
	done < "$SERIES"
	return 1
}

# git on an assembled tree, with nothing of the user's configuration changing what a diff looks like
tree_git() {
	local tree=$1
	shift
	git -C "$tree" -c core.quotepath=false -c diff.noprefix=false -c diff.mnemonicPrefix=false \
		-c diff.algorithm=myers -c core.autocrlf=false -c user.name=darwin -c user.email=darwin@localhost "$@"
}

# The tree object of upstream + overlay + patches as the repository has them now, made in the tree DIR's
# git, in an index of its own: nothing in its working tree is touched by this.
assembled_tree() {
	local D=$1 patch
	export GIT_INDEX_FILE=$D/.git/darwin-assemble-index
	rm -f "$GIT_INDEX_FILE"
	tree_git "$D" read-tree upstream
	# (every file of the overlay at its place in the tree: hashed into the tree's objects, then put in the index)
	local list=$D/.git/darwin-overlay-list twice
	overlay_files > "$list"
	twice=$(cut -f2 "$list" | LC_ALL=C sort | uniq -d)
	[ -z "$twice" ] || die "two files of the repository are one of the tree: $(grep -F "$(printf '\t')${twice%%$'\n'*}" "$list" | cut -f1 | tr '\n' ' ')"
	cut -f1 "$list" | sed "s|^|$REPO_DIR/|" | git --git-dir="$D/.git" hash-object -w --stdin-paths > "$list.hashes"
	cut -f1 "$list" | while IFS= read -r file; do
		if [ -x "$REPO_DIR/$file" ]; then echo 100755; else echo 100644; fi
	done > "$list.modes"
	paste -d ' ' "$list.modes" "$list.hashes" | paste - <(cut -f2 "$list") |
		git --git-dir="$D/.git" update-index --add --index-info
	rm -f "$list" "$list.hashes" "$list.modes"
	for patch in $(series_patches); do
		[ -f "$PATCHES/$patch" ] || continue            # (a topic nothing has changed in yet)
		tree_git "$D" apply --cached --whitespace=nowarn "$PATCHES/$patch" ||
			die "patches/$patch does not apply to $UPSTREAM_TAG"
	done
	tree_git "$D" write-tree
	rm -f "$GIT_INDEX_FILE"
	unset GIT_INDEX_FILE
}

is_assembled_tree() {
	[ -d "$1/.git" ] && git -C "$1" rev-parse -q --verify refs/tags/upstream > /dev/null 2>&1
}
