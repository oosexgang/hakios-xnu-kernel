#!/usr/bin/env python3
"""Every patch of makedefs/patches says of itself what it holds: the line counts in each hunk's header are those of the
hunk, and patches/series names the patches there are. Part of `make lint`.

Two branches that each add a line to the same hunk merge without a conflict, and leave a header that counts one of
them: git then calls the patch corrupt, which nothing says until a kernel is assembled.

usage: check-patches.py [FILE...]          (default: makedefs/patches/*.patch, and their series)
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HUNK = re.compile(r'^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@')


def problems(text):
    """(line number, what is wrong) of each hunk of TEXT, a git patch, whose header does not count its lines."""
    found = []
    lines = text.split('\n')
    if lines and lines[-1] == '':
        lines.pop()
    i = 0
    while i < len(lines):
        head = HUNK.match(lines[i])
        if not head:
            i += 1
            continue
        want = (int(head[2] or 1), int(head[4] or 1))
        at, old, new = i, 0, 0
        i += 1
        # a hunk ends where the next one or the next file begins (a line of it always starts with one of these)
        while i < len(lines) and lines[i][:1] in (' ', '+', '-', '\\', '') and not lines[i].startswith('diff --git '):
            if lines[i].startswith('--- ') and i + 1 < len(lines) and lines[i + 1].startswith('+++ ') and (old, new) >= want:
                break               # (the next file's header, in a patch without git's own lines)
            kind = lines[i][:1]
            old += kind in (' ', '-', '')
            new += kind in (' ', '+', '')
            i += 1
        if (old, new) != want:
            found.append((at + 1, f'the hunk says -{want[0]} +{want[1]} lines and has -{old} +{new}'))
    return found


def main(arguments):
    patches = ROOT / 'makedefs/patches'
    files = [Path(a) for a in arguments] or sorted(patches.glob('*.patch'))
    bad = [f'{f}:{line}: {what}' for f in files for line, what in problems(f.read_text(errors='surrogateescape'))]
    if not arguments:
        # the series: NAME.patch, then the files of Apple's it may touch
        named = re.findall(r'(?m)^\s*([\w.-]+\.patch)\b', (patches / 'series').read_text())
        there = [f.name for f in files]
        bad += [f'makedefs/patches/series: {n} is not there' for n in named if n not in there]
        bad += [f'makedefs/patches/{n} is in no line of series' for n in there if n not in named]
    for line in bad:
        print(line, file=sys.stderr)
    if not bad:
        print(f'check-patches: {len(files)} patches, ok')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
