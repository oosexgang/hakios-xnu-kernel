#!/usr/bin/env bash
# Look for what must not be published before every commit/push: binaries, firmware, Apple's shader code,
# home directories, keys. Prints what it finds; exit status 1 if anything.
# What is looked at is what git could publish: the tracked files and the untracked ones it does not ignore
# (tools/files.py --others; in a release's tree, the files the release lists).
# Build outputs (loader.efi, build/) and brought-in device packages are ignored, and so are not looked at.
set -uo pipefail
R=$(cd "$(dirname "$0")/.." && pwd)
cd "$R" || exit 1
bad=0
say() { echo "$*"; bad=1; }
# (NUL-separated; every grep below reads the same list)
list=$(mktemp)
trap 'rm -f "$list"' EXIT
tools/files.py -z --others | while IFS= read -r -d '' f; do
	[ -f "$f" ] && [ ! -L "$f" ] && printf './%s\0' "$f"
done > "$list"
scan() { xargs -0 -r grep "$@" < "$list"; }

# by what they are (file), what they are called, and how they begin: an image's payload, an identity blob, whatever the
# file's name. Each in one go: a process or three for every file took most of the time of `make lint'. A check that
# itself fails is a finding: nothing found must mean that everything was looked at
found=$(xargs -0 -r file -0 < "$list" | perl -ne '
	# (a program for several processors has a line for each: the name is in the first)
	if (/^([^\0]*)\0(.*)$/) { ($f, $type) = ($1, $2) } else { $type = $_ }
	$type =~ s/^:?\s*|\s+$//g;
	next if $f =~ /\.(png|jpe?g)$/ || $type =~ /Device Tree.*text/;     # (a tree in source: a board.dts, a SoC .dtsi)
	print "binary: $f ($type)\n" if $type =~ /Mach-O|ELF|PE32|Device Tree|^LLVM|compiled Java/ && !$said{$f}++;
') || say "tools/check-publishable.sh: what the files are could not be looked at"
[ -z "$found" ] || say "$found"
found=$(perl -0ne '
	chomp;
	next if /\.(png|jpe?g)$/;
	print "firmware/Apple file name: $_\n" if !m{/rc\.[^/]*$} &&
	    /(\.(bin|mbn|elf|efi|fd|dtb|metallib|bc|air|ipsw|img|apfs|payload|im4p)|_fw\.h)$/;
	open(my $file, "<:raw", $_) or die "$_: $!\n";
	my $begins = "";
	read $file, $begins, 4;
	print "an image\x27s payload: $_\n" if $begins eq "XNUP";
	print "an identity blob (Apple\x27s data): $_\n" if $begins eq "IDNT";
	print "a compiled device tree: $_\n" if $begins eq "\xd0\x0d\xfe\xed";     # (which not every file(1) knows)
' "$list") || say "tools/check-publishable.sh: how the files begin could not be looked at"
[ -z "$found" ] || say "$found"
scan -lI -e "/Users/[a-z]" -e "/private/tmp/[a-z]*-[0-9]*/" | grep -v "^./tools/check-publishable.sh$" | while read -r f; do echo "home path: $f"; done | grep . && bad=1
# (and a Linux home of somebody's: /home/NAME/ -- the build machine's generic /home/user/ and /home/runner/ aside)
scan -HIoE "/home/[a-z][a-z0-9_-]*/" | grep -vE ":/home/(user|runner)/$" | grep -v "^./tools/check-publishable.sh:" | while read -r f; do echo "home path: $f"; done | grep . && bad=1
scan -lIE "(gh[opsu]_[A-Za-z0-9]{20}|github_pat_|AKIA[0-9A-Z]{16}|BEGIN ([A-Z0-9]+ )*PRIVATE KEY)" | grep -v "^./tools/check-publishable.sh$" | while read -r f; do echo "secret: $f"; done | grep . && bad=1
# e-mail addresses other than the author's (git config user.email)
me=$(git config user.email)
scan -HIoE "[A-Za-z0-9._%+-]+@(gmail|qq|163|outlook|hotmail|icloud|me)\\.com" | grep -v ":$me\$" | while read -r f; do echo "e-mail: $f"; done | grep . && bad=1
# names of the tools used to write this (the repository is the author's own)
scan -lIi "cl[a]ude\\|anthrop[i]c" | while read -r f; do echo "tool name: $f"; done | grep . && bad=1
# the project's name misspelt: it is HackiOS (the code's own names are darwin's). Licences and copyright lines, the
# changelog of the time it was called otherwise and OpenCore's old copy here keep what they say
scan -HI "Hak[i]OS" | grep -vE "^\./(LICENSES/|CHANGELOG\.md|boot/opencore/)|Copyright|HakiOS authors|SPDX" | cut -d: -f1 | sort -u |
	while read -r f; do echo "old name: $f"; done | grep . && bad=1
tr '\0' '\n' < "$list" | grep -i "hak[i]os" | grep -v "^./boot/opencore/" | while read -r f; do echo "old name in path: $f"; done | grep . && bad=1
# embedded byte arrays (a firmware turned into a header) above 64 rows; the Arcturus library's test fixtures are
# the bitcode of its own kernels (graphics/arcturus/tools/kernels/*.ll, made by graphics/arcturus/Makefile), not someone else's;
# arch/um/host/font8x16.h is a font's glyphs (Darwin console's, free for any use, its notice at its top)
for f in $(scan -lIE "0x[0-9a-f]{2}, 0x[0-9a-f]{2}, 0x[0-9a-f]{2}, 0x[0-9a-f]{2}, 0x"); do
	n=$(grep -cE "0x[0-9a-f]{2}, 0x[0-9a-f]{2}, 0x[0-9a-f]{2}, 0x[0-9a-f]{2}, 0x" "$f")
	case "$f" in ./graphics/arcturus/validation/fixtures/*_bc.hpp | ./arch/um/host/font8x16.h) continue ;; esac
	[ "$n" -gt 64 ] && say "byte array ($n rows): $f"
done
[ $bad = 0 ] && echo "nothing found"
exit $bad
