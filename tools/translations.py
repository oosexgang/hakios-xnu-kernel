#!/usr/bin/env python3
"""The documents' translations, and whether each still says what its original says.

  tools/translations.py            each translation: its original, the commit it was translated from, and how many
                                   commits have changed the original since
  tools/translations.py --check    every translation names an original that is there and a commit of this repository;
                                   non-zero and the reasons if one does not (a translation that is behind is said,
                                   not refused: it is still the best there is in its language)

A translation is a file NAME.zh.md beside its original. Its first lines say which, in the form the Chinese documents
use (Documentation/README.md, 中文):

  > 英文原文：[porting.md](porting.md)，译自提交 0c9a08e5。译文如与原文不一致，以原文为准。

("俄文原文" for one translated from a Russian document.) When the original changes, the translation is brought in step
and the commit in that line moved on.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import files  # noqa: E402  (the repository's files: git's list, or a release's)

ROOT = Path(__file__).resolve().parents[1]
PATTERN = '*.zh.md'
HEADER = re.compile(r'^> (英文|俄文)原文：\[[^\]]+\]\(([^)#\s]+)\)，译自提交 ([0-9a-f]{7,40})。', re.M)
LINES = 8       # (the header is among a document's first lines, under its title)


def git(*arguments):
    try:
        return subprocess.run(['git', '-C', str(ROOT)] + list(arguments), capture_output=True, text=True)
    except OSError:
        return None


def read(name):
    """(the original's path from the repository's top, the commit) of a translation; None when it has no header."""
    path = ROOT / name
    found = HEADER.search('\n'.join(path.read_text().split('\n')[:LINES]))
    if not found:
        return None
    original = (path.parent / found[2]).resolve()
    try:
        original = original.relative_to(ROOT.resolve()).as_posix()
    except ValueError:
        original = found[2]
    return original, found[3]


def ancestor(commit):
    """Whether COMMIT is in HEAD's history (rev-list's COMMIT..HEAD counts from any commit at all)."""
    done = git('merge-base', '--is-ancestor', commit, 'HEAD')
    return done is not None and done.returncode == 0


def since(original, commit):
    """How many commits have changed ORIGINAL after COMMIT; None when that cannot be known (no git, an unknown commit)."""
    done = git('rev-list', '--count', f'{commit}..HEAD', '--', original)
    if done is None or done.returncode != 0 or not ancestor(commit):
        return None
    return int(done.stdout.strip() or 0)


def problems():
    """What is wrong with the translations' headers, one line each."""
    found = []
    checkout = files.checkout(ROOT)
    for name in files.listed([PATTERN], root=ROOT, others=True):
        said = read(name)
        if said is None:
            found.append(f'{name}: no "> 英文原文：[ORIGINAL](ORIGINAL)，译自提交 COMMIT。" in its first {LINES} lines')
            continue
        original, commit = said
        if not (ROOT / original).is_file():
            found.append(f'{name}: its original {original} is not there')
        elif checkout:
            done = git('cat-file', '-e', f'{commit}^{{commit}}')
            if done is None or done.returncode != 0:
                found.append(f'{name}: {commit} is not a commit of this repository')
            elif not ancestor(commit):
                found.append(f'{name}: {commit} is not in the history of HEAD (a rebase rewrites the commits: '
                             f'name the one that is, git log --oneline -- {original})')
    return found


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--check', action='store_true', help='refuse a translation whose header is wrong')
    options = parser.parse_args(arguments)
    if options.check:
        found = problems()
        for problem in found:
            print(problem, file=sys.stderr)
        if not found:
            print(f'translations: {len(files.listed([PATTERN], root=ROOT, others=True))}, each with its original and commit')
        return 1 if found else 0
    for name in files.listed([PATTERN], root=ROOT, others=True):
        said = read(name)
        if said is None:
            print(f'{name:40} no header (tools/translations.py --check)')
            continue
        original, commit = said
        count = since(original, commit)
        state = ('in step' if count == 0 else 'changed since: cannot tell here (no git, or not a commit here)' if count is None
                 else f'{count} commit{"s" if count != 1 else ""} since: git log {commit}..HEAD -- {original}')
        print(f'{name:40} {original} at {commit}: {state}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
