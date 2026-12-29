#!/usr/bin/env bash
# The kernel's files of ours at their paths in its tree, as links to the repository's: DIR/bsd/dev/board/thermal.c
# (bsd/dev/board/power), DIR/bsd/sys/board/input.h (bsd/sys/board), DIR/bsd/miscfs/apfs (bsd/miscfs/apfs), DIR/osfmk/arm64
# (osfmk/arm64), ... -- what the host's tests compile them in, with the paths the kernel's build has. The
# list of where each part is kept is makedefs/lib.sh's (OVERLAY_PLACES).
#
#   tools/kernel-view.sh DIR        (DIR is made; links already there are replaced)
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: tools/kernel-view.sh DIR" >&2; exit 2; }
# shellcheck source=../makedefs/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../makedefs/lib.sh"
overlay_view "$1"
