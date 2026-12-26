#!/usr/bin/env bash
# phone-lock.sh COMMAND [ARGS...]: COMMAND run while no other working copy builds an image or uses the phone.
#
# One phone and one ~/ios27 serve every working copy: root26-darwin.sh writes ~/ios27/root26-darwin.apfs and $OBJ,
# and a series (userland/darwin/tools/series.sh) is several bench commands in a row, between which bench's own lock (held a
# command at a time) lets another copy in. So the whole of it -- the plug-in and image built, the image copied to a
# name of its own, the runs -- is one COMMAND here, under one lock outside every copy (flock, as bench has it). The
# wait is said once; DARWIN_LOCK names another lock file.
#   userland/darwin/tools/phone-lock.sh bash -c 'bash userland/darwin/userland/metal.sh && ... && bash userland/darwin/tools/series.sh TAG "ARGS"'
# shellcheck source=../../../tools/compat.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../../tools/compat.sh"
LOCK=${DARWIN_LOCK:-$HOME/ios27/.darwin-phone.lock}
[ $# -ge 1 ] || { sed -n 2,9p "$0"; exit 2; }
exec 9> "$LOCK"
if ! flock -n 9; then
	echo "phone-lock.sh: another working copy has the phone and ~/ios27 ($(cat "$LOCK.who" 2> /dev/null)); waiting"
	flock 9
fi
echo "$(pwd) $(date +%T): $*" > "$LOCK.who"
# (COMMAND without the lock's descriptor: a daemon it starts -- adb's server, which outlives the series -- kept it, and
# the lock with it, after COMMAND had ended or was killed)
"$@" 9>&-
status=$?
rm -f "$LOCK.who"
exit $status
