#!/usr/bin/env bash
# The kernel's costs (qemu-init's bench: a system call, the clock, a pipe, a switch, a Mach message, a page fault, a
# fork) for one kernel, or two side by side: each booted ROUNDS times in QEMU with the root tools/qemu-root.sh makes,
# `bench` typed on its console, and the median of the rounds kept for each number. With two kernels a third column says
# how the second compares, in per cent (less is faster).
#
#   tools/qemu-bench.sh [--rounds N] [--cpus N] [--boot-args ARGS] KERNEL [KERNEL2]
#
# The numbers are worth something on a Mac with Apple's processors, where QEMU runs the kernel on the processor itself
# (build.config.qemu: QEMU_ACCEL=hvf QEMU_CPU=host, which this asks for there): a system call takes about what it takes
# on a phone. Under TCG, QEMU's translation, they are many times that, and a switch between processes costs what
# QEMU's own TLB costs it (it empties it at each change of address space): compare two kernels there, never a number
# with a phone's.
#
# ROOT=FILE a root of one's own (default: one made here, in a temporary directory).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
rounds=3
cpus=1
args=
while [ $# -gt 0 ]; do
	case $1 in
	--rounds) rounds=$2; shift 2 ;;
	--cpus) cpus=$2; shift 2 ;;
	--boot-args) args=$2; shift 2 ;;
	-h | --help) sed -n '2,/^set -e/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; exit 0 ;;
	-*) echo "qemu-bench: no option $1" >&2; exit 2 ;;
	*) break ;;
	esac
done
[ $# -ge 1 ] && [ $# -le 2 ] || { echo "usage: tools/qemu-bench.sh [--rounds N] [--cpus N] [--boot-args ARGS] KERNEL [KERNEL2]" >&2; exit 2; }
if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ]; then
	export QEMU_ACCEL=${QEMU_ACCEL:-hvf} QEMU_CPU=${QEMU_CPU:-host}
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
root=${ROOT:-}
if [ -z "$root" ]; then
	root=$W/root.img
	"$HERE/tools/qemu-root.sh" "$root" > /dev/null
fi

# one kernel, ROUNDS boots: the bench line of each into $W/K.N
measure() {
	local tag=$1 kernel=$2 round
	for round in $(seq 1 "$rounds"); do
		"$HERE/tools/qemu-kernel.sh" --quiet --cpus "$cpus" --seconds 600 --ramdisk "$root" --boot-args "rd=md0 $args" \
			--until 'a shell on the console' --type 'bench\n' --after 5 --log "$W/$tag.$round.log" "$kernel" > /dev/null 2>&1 || true
		if ! grep -a -m1 '^bench:' "$W/$tag.$round.log" | tr -d '\r' > "$W/$tag.$round" || [ ! -s "$W/$tag.$round" ]; then
			echo "qemu-bench: $kernel, round $round: no bench line (the log's end:)" >&2
			tail -5 "$W/$tag.$round.log" >&2
			exit 1
		fi
		echo "qemu-bench: $(basename "$kernel"), round $round: $(cut -c8- "$W/$tag.$round")" >&2
	done
}

# the median of NAME over the rounds of one kernel
median() {
	local tag=$1 name=$2
	cat "$W/$tag".[0-9]* | tr ' ' '\n' | sed -n "s/^$name=\([0-9]*\)$/\1/p" | sort -n |
		awk '{ v[NR] = $1 } END { if (NR == 0) print "-"; else if (NR % 2) print v[(NR + 1) / 2]; else print int((v[NR / 2] + v[NR / 2 + 1]) / 2) }'
}

measure a "$1"
[ $# -eq 2 ] && measure b "$2"
names=$(tr ' ' '\n' < "$W/a.1" | sed -n 's/^\([a-z]*\)=.*/\1/p')
printf '%-9s %12s' "" "$(basename "$1")"
[ $# -eq 2 ] && printf ' %12s %8s' "$(basename "$2")" "change"
printf '\n'
for name in $names; do
	a=$(median a "$name")
	printf '%-9s %9s ns' "$name" "$a"
	if [ $# -eq 2 ]; then
		b=$(median b "$name")
		if [ "$a" != - ] && [ "$b" != - ] && [ "$a" -gt 0 ]; then
			printf ' %9s ns %+7.1f%%' "$b" "$(awk -v a="$a" -v b="$b" 'BEGIN { print (b - a) * 100 / a }')"
		else
			printf ' %9s ns %8s' "$b" "-"
		fi
	fi
	printf '\n'
done
