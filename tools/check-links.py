#!/usr/bin/env python3
"""Every relative link in the repository's Markdown points at something that is there, and every
`path` in backticks that looks like a file of this repository exists. A file of ours is named by its path
here, not by the one it gets in the kernel's tree (bsd/dev/board/thermal.c), which a reader could not open;
a line that speaks of the tree may say both. And every #include by a relative path ("thermal_core.h")
in a source that is built where it is kept, not in the kernel's tree, finds its file. Part of `make lint`.

The first generation's documents (userland/) describe a workspace that is not this
repository's layout and are left out. A document that has to name paths that no longer exist puts them
between `<!-- paths of the old layout -->` and `<!-- end -->`; links are checked there all the same.
"""
import fnmatch
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import files  # noqa: E402  (the repository's files: git's list, or a release's)

ROOT = Path(__file__).resolve().parents[1]
LEGACY = ('userland/README.md', 'userland/userland/', 'userland/tools/')


def made_here():
    """What .gitignore keeps out at a place of its own (its lines that begin with /): what the builds and the tools write,
    which a document may name though a fresh checkout or a release's tree has none of it until it is built"""
    ignore = ROOT / '.gitignore'
    lines = ignore.read_text().split('\n') if ignore.is_file() else []
    return [line.strip()[1:].rstrip('/') for line in lines if line.startswith('/')]


def made(target, outputs):
    target = target.rstrip('/.')
    return any(fnmatch.fnmatchcase(target, p) or target.startswith(p + '/') for p in outputs)
LINK = re.compile(r'\[[^\]]*\]\(([^)\s]+)\)')
# a path in backticks: starts at one of the repository's top-level directories and names a file or a directory
TOP = ('arcturus', 'boot', 'gsi', 'devices', 'makedefs', 'SETUP', 'tests', 'tools', 'doc', 'userland', 'libsyscall', 'devices', 'docs',
       # (of the kernel's, the directories that have nothing of Apple's in them)
       'bsd/dev/board/[a-z]+', 'bsd/sys/board', 'bsd/miscfs/apfs', 'bsd/miscfs/ramfs', 'osfmk/minicrypto', 'libkern/amfi')
PATH = re.compile(r'`((?:' + '|'.join(TOP) + r')/[A-Za-z0-9_./-]+)`')


TREE_PATH = re.compile(r'`((?:bsd|osfmk|iokit|libkern|pexpert|config|EXTERNAL_HEADERS)/[A-Za-z0-9_./+-]+\.[a-z]+)`')


def places():
    """(a directory of this repository, where its files are in the kernel's tree): makedefs/lib.sh's OVERLAY_PLACES"""
    script = ROOT / 'makedefs/lib.sh'
    text = script.read_text() if script.is_file() else ''
    return re.findall(r'^\s*"([^":]+):([^"]+)"\s*$', text, re.M)


def ours(target, mapped):
    """The file of this repository that is TARGET in the kernel's tree, or None"""
    for repo, tree in mapped:
        if target.startswith(tree + '/') and (ROOT / repo / target[len(tree) + 1:]).is_file():
            return repo + target[len(tree):]
    return None


def same_path():
    """The directories whose files have the kernel's tree's own paths: makedefs/lib.sh's OVERLAY_DIRS"""
    script = ROOT / 'makedefs/lib.sh'
    found = re.search(r'^OVERLAY_DIRS=\(([^)]*)\)', script.read_text(), re.M) if script.is_file() else None
    return found.group(1).split() if found else []


INCLUDE = re.compile(r'^\s*#\s*include\s+"(\.\.?/[^"]+)"')


def includes(mapped):
    """The relative #includes that find nothing. A source with a place in the kernel's tree is compiled there, where the
    file may be Apple's, and the kernel's build says so; nothing here builds an Android program without the NDK"""
    # (the GSI's kernel parts are built in the kernel's tree, on the kernel's branch)
    kernel = [repo + '/' for repo, _ in mapped] + [name + '/' for name in same_path()] + ['gsi/kernel/', 'gsi/drivers/', 'gsi/iokit/']
    for name in files.listed(['*.c', '*.h', '*.cpp', '*.hpp', '*.m', '*.mm', '*.S'], root=ROOT):
        if name.startswith(LEGACY) or name.startswith(tuple(kernel)):
            continue
        for number, line in enumerate((ROOT / name).read_text(errors='replace').split('\n'), 1):
            found = INCLUDE.match(line)
            if found and not (ROOT / name).parent.joinpath(found.group(1)).exists():
                yield f'{name}:{number}: #include "{found.group(1)}", which is not there'


def main():
    mapped = places()
    problems = list(includes(mapped))
    documents = files.listed(['*.md'], root=ROOT)
    outputs = made_here()
    for name in documents:
        if name.startswith(LEGACY):
            continue
        path = ROOT / name
        text = path.read_text()
        past = False
        for number, line in enumerate(text.split('\n'), 1):
            # between these two marks a document names paths that are gone on purpose (doc/building/migrating.md)
            if '<!-- paths of the old layout -->' in line:
                past = True
            elif '<!-- end -->' in line:
                past = False
            for target in LINK.findall(line):
                if re.match(r'[a-z]+:', target) or target.startswith('#'):
                    continue
                if not (path.parent / target.split('#')[0]).exists():
                    problems.append(f'{name}:{number}: link to {target}, which is not there')
            for target in ([] if past else TREE_PATH.findall(line)):
                here = ours(target, mapped)
                if here and f'`{here}`' not in line:
                    problems.append(f'{name}:{number}: `{target}` is `{here}` in the repository')
            for target in ([] if past else PATH.findall(line)):
                # placeholders (NAME, SOC, …) and globs are not paths
                if re.search(r'NAME|SOC|[*…]|\.\.\.', target):
                    continue
                # (from the repository's top, or from the document's own directory: userland/arcturus/README.md names userland/arcturus/'s
                # files as userland/arcturus/ itself does, tools/ and tests/ of its own)
                # (or from the top of the component the document is in: userland/components/metal/docs/air.md names tools/air/ as
                # userland/components/metal's scripts are run, from userland/components/metal)
                parts = Path(name).parts
                component = ROOT / Path(*parts[:3]) if len(parts) > 3 and parts[:2] == ('userland', 'components') else None
                if not (ROOT / target.rstrip('/.')).exists() and not (path.parent / target.rstrip('/.')).exists() and \
                        not (component and (component / target.rstrip('/.')).exists()) and not made(target, outputs):
                    problems.append(f'{name}:{number}: `{target}` is not in the repository')
    for problem in problems:
        print(problem, file=sys.stderr)
    if not problems:
        print(f'check-links: {len([f for f in documents if not f.startswith(LEGACY)])} documents, ok')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
