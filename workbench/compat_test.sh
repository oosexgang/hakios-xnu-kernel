#!/usr/bin/env bash
# scripts/compat.sh's stand-ins for Linux's commands, each made to be used here whether or not the machine has the
# real one, against what the real one does.
set -u
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
checks=0 failed=0
check() { checks=$((checks + 1)); if [ "$2" != "$3" ]; then failed=$((failed + 1)); echo "FAIL: $1: \"$2\", not \"$3\""; fi; }

# (none of them is there for `command -v')
command() { case "${1:-}" in -v|sha256sum) return 1 ;; esac; builtin command "$@"; }
# shellcheck source=../scripts/compat.sh
source "$HERE/../scripts/compat.sh"
unset -f command

printf abc > "$W/abc"
check "a file's SHA-256" "$(cd "$W" && sha256sum abc)" \
	"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  abc"
(cd "$W" && sha256sum abc > SUMS && sha256sum -c --quiet SUMS); check "a right sum" $? 0
echo more >> "$W/abc"
(cd "$W" && sha256sum -c --quiet SUMS > /dev/null 2>&1); check "a wrong one" "$(($? != 0))" 1
check "some processors" "$(($(nproc) >= 1))" 1

timeout 5 true; check "a command in time" $? 0
timeout 5 sh -c 'exit 7'; check "its own status" $? 7
check "its output" "$(timeout 5 echo 'two  words')" "two  words"
check "its input" "$(echo in | timeout 5 cat)" in
timeout 0.3 sleep 5; check "one that takes too long" $? 124
timeout 5 "$W/not-there" 2> /dev/null; check "one that is not there" $? 127

flock -n "$W/lock" true; check "a free lock" $? 0
flock -n "$W/lock" sh -c 'exit 3'; check "the status of what runs under it" $? 3
exec 9> "$W/lock"
flock -n 9; check "taken by a descriptor" $? 0
flock -n "$W/lock" true; check "... and then nobody else's" $? 1
(flock -w 0.3 8 8> "$W/lock"); check "... also after waiting" $? 1
exec 9>&-
flock -w 5 "$W/lock" true; check "... until it is closed" $? 0
flock -x "$W/lock" true 2> /dev/null; check "an option it does not have is refused" "$(($? != 0))" 1

# (whichever sed is first on the PATH, and the system's own)
for path in "$PATH" "/usr/bin:/bin:$PATH"; do
	echo "one two" > "$W/words"
	(PATH=$path; sed_inplace -e 's/two/three/' "$W/words"); check "a file changed in place" $? 0
	check "... to what was asked" "$(cat "$W/words")" "one three"
	check "... and no copy left" "$(cd "$W" && echo words*)" words
done

echo "compat_test: $checks checks, $failed failed"
exit $((failed != 0))
