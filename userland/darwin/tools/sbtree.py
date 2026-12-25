#!/usr/bin/env python3
"""sbtree.py RUN.log [MIN_PERCENT] [TURN... | FROM-]: SpringBoard's long turns as a call tree, from a run with boot-arg
waitstack=sbfull (userland/src/inject.c: "darwin: sbstack TURN SAMPLE PART:" lines, each sample's whole stack of the
main thread, innermost first).

The samples of every turn (or of the TURNs named) are put together; each function is named through the dyld shared
cache (dscnames.py reads them from its files; those already found are kept in sbtree.json), and frames are merged by
function, not by address. Printed:

  top down     the tree from where the samples part in (the frames all of them share, from the run loop in, said
               once on top), a function's samples (inclusive) as a share of all, those under MIN_PERCENT (3) left out
  self         where the samples stood, innermost function, the most first

The snapshots bench keeps (BENCH_FOLLOW_KEEP=1) are read too, each line once, as frames.py does.
Environment: DSC (default ~/ios27/dyld/dyld_shared_cache_arm64e)."""
import collections, glob, json, os, re, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dscnames import Names

DSC = os.environ.get('DSC', os.path.expanduser('~/ios27/dyld/dyld_shared_cache_arm64e'))
TMP = os.environ.get('TMPDIR', '/tmp')
NAMES = os.path.join(TMP, 'sbtree.json')


def lines_of(path):
    snaps = sorted(glob.glob(path + '.live.*'), key=lambda p: int(p.rsplit('.', 1)[1]) if p.rsplit('.', 1)[1].isdigit() else -1)
    seen = set()
    for p in snaps + [path + '.live', path]:
        if os.path.exists(p):
            for line in open(p, errors='replace'):
                if 'sbstack' in line and line not in seen:
                    seen.add(line)
                    yield line


def name_all(frames, names):
    """the cache's addresses not named yet"""
    todo = sorted({f for f in frames if re.fullmatch(r'[0-9a-f]+', f) and f not in names})
    if todo:
        cache = Names(DSC)
        for f in todo:
            names[f] = ' in '.join(cache.name(int(f, 16)) or (f,))


def name_of(frame, names):
    """a frame's function: the cache's address by its name, a library's own offset as it is"""
    return names.get(frame) or re.sub(r'\+[0-9a-f]+$', '', frame)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    least = float(sys.argv[2]) if len(sys.argv) > 2 else 3.0
    only = set(sys.argv[3:])
    lo = None
    for a in list(only):            # (FROM- : that turn and every later one)
        if a.endswith('-'):
            lo = int(a[:-1])
            only.discard(a)
    parts = collections.defaultdict(dict)
    for line in lines_of(sys.argv[1]):
        m = re.search(r'darwin: sbstack (\d+) (\d+) (\d+):(.*)', line)
        if m and (not only or m.group(1) in only) and (lo is None or int(m.group(1)) >= lo):
            parts[(int(m.group(1)), int(m.group(2)))][int(m.group(3))] = m.group(4).split()
    if not parts:
        sys.exit('sbtree.py: no sbstack lines (boot-arg waitstack=sbfull, an image made with WAITSTACK_SB=1)')
    names = json.load(open(NAMES)) if os.path.exists(NAMES) else {}
    stacks = []
    try:
        name_all([f for p in parts.values() for fs in p.values() for f in fs], names)
        for key in sorted(parts):
            frames = [f for p in sorted(parts[key]) for f in parts[key][p]]
            stack = []
            for f in reversed(frames):          # (outermost first)
                n = name_of(f, names)
                if not stack or stack[-1] != n:
                    stack.append(n)
            stacks.append(stack)
    finally:
        json.dump(names, open(NAMES, 'w'))
    total = len(stacks)
    turns = len({k[0] for k in parts})
    print(f'{sys.argv[1]}: {total} samples of {turns} turns')

    tree = {}
    for s in stacks:
        node = tree
        for n in s:
            child = node.setdefault(n, [0, {}])
            child[0] += 1
            node = child[1]

    def show(node, depth):
        for n, (count, kids) in sorted(node.items(), key=lambda kv: -kv[1][0]):
            if 100.0 * count / total < least:
                continue
            print(f"{' ' * depth}{100.0 * count / total:5.1f}% {n}")
            show(kids, depth + 1)

    shared = []
    while len(tree) == 1 and next(iter(tree.values()))[0] == total:
        n, (count, kids) = next(iter(tree.items()))
        shared.append(n)
        tree = kids
    print('shared by all: ' + ' > '.join(shared[-6:]))
    print('top down:')
    show(tree, 1)
    print('self:')
    for n, c in collections.Counter(s[-1] for s in stacks if s).most_common(25):
        print(f'  {100.0 * c / total:5.1f}% {n}')


if __name__ == '__main__':
    main()
