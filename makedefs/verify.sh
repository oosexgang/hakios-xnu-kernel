#!/usr/bin/env bash
# Check that the repository's kernel sources are consistent: the release assembles (every patch
# applies), and exporting the assembled tree gives back exactly the files of ours and makedefs/patches --
# so nothing was edited in a patch by hand in a way the tools would not write, and no file sits in
# the wrong place.
#
#   makedefs/verify.sh [--from SRC]       SRC: a git repository with the release, instead of Apple's
set -euo pipefail
# shellcheck source=lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

from=()
[ "${1:-}" = --from ] && from=(--from "${2:?--from needs a repository}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

"$KERNEL_DIR/assemble.sh" "${from[@]}" "$work/xnu"
"$KERNEL_DIR/export.sh" --to "$work/out" "$work/xnu" > /dev/null
diff <(overlay_files | cut -f1 | LC_ALL=C sort) <(cd "$work/out/files" && find . -type f | sed 's|^\./||' | LC_ALL=C sort) ||
	die "the overlay's files are not those an export of the assembled tree gives (above)"
while IFS=$'\t' read -r file _; do
	diff "$REPO_DIR/$file" "$work/out/files/$file" || die "$file is not what an export of the assembled tree gives (above)"
done < <(overlay_files)
for patch in "$PATCHES"/*.patch "$work"/out/patches/*.patch; do
	name=${patch##*/}
	cmp -s "$PATCHES/$name" "$work/out/patches/$name" || {
		diff -u "$PATCHES/$name" "$work/out/patches/$name" | head -40 || true
		die "makedefs/patches/$name is not what an export of the assembled tree gives (above): assemble, then export"
	}
done
log "ok: $UPSTREAM_TAG + $(overlay_files | wc -l) overlay files + $(series_patches | wc -l) patches assemble and export back unchanged"
