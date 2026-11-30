#!/bin/bash
# HakiOS OpenCore for this checkout (github.com/oosexgang/xnu-opencore): a phone read over ADB, its EFI folder built
# with this checkout's kernel and loader, and booted from RAM by OpenDuet, with no port made for the phone first.
# OpenCore is cloned beside the repository the first time; Documentation/opencore.md says the rest.
#
#   tools/opencore.sh                       the whole of it, asking at each step: dump, build, check, boot
#   tools/opencore.sh COMMAND [ARGS]        any of OpenCore's commands (tools/opencore.sh --help lists them)
#
# OPENCORE=DIR: an OpenCore checkout of your own. Its out/ folder holds what is read off the phone.
set -euo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
OC=${OPENCORE:-$(dirname "$R")/xnu-opencore}
if [ ! -x "$OC/opencore" ]; then
	echo "opencore.sh: cloning github.com/oosexgang/xnu-opencore into $OC"
	git clone --depth 1 https://github.com/oosexgang/xnu-opencore "$OC"
fi
exec "$OC/opencore" --hakios "$R" "$@"
