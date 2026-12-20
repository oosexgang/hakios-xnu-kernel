#!/usr/bin/env bash
# Which sanitizers a C compiler's programs can run under on this machine, as its flags, on one line:
#
#   workbench/sanitizers.sh [CC]            (cc)
#
# The address and the undefined-behaviour sanitizer; the latter alone where programs with the former do not run; nothing
# where the compiler has neither. Asked by running one, since a compiler that links it says nothing about that: under
# some versions of macOS every program with the address sanitizer hangs before main().
set -u
CC=${1:-cc}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# runs, and ends within five seconds (`timeout' is not everywhere)
ends() {
	local i
	"$@" > /dev/null 2>&1 &
	for ((i = 0; i < 50; i++)); do
		if ! kill -0 $! 2> /dev/null; then
			wait $!
			return
		fi
		sleep 0.1
	done
	kill -9 $!
	wait $! 2> /dev/null
	return 1
}

for set in address,undefined undefined; do
	if echo 'int main(void) { return 0; }' | $CC -fsanitize=$set -x c - -o "$WORK/program" 2> /dev/null &&
	    ends "$WORK/program"; then
		echo "-O1 -fsanitize=$set -fno-omit-frame-pointer -fno-sanitize-recover=undefined"
		exit 0
	fi
	echo "sanitizers.sh: $CC: programs with -fsanitize=$set do not run here" >&2
done
