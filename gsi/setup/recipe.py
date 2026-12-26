#!/usr/bin/env python3
"""The recipe the phone makes iOS's system volume from: where in Apple's own images every byte of it is, and what is ours.

usage: recipe.py TREE WORK OUT      (TREE: mkimage26.py --prune --metal --tree; gsi/setup/recipe.sh does all of it)

  WORK/os.dmg, sys.dmg, app.dmg     the IPSW's images, deciphered (darwin-setup decrypt), and WORK/*.map, apfs-map's of them
  WORK/dt.im4p                      the device tree's member of the IPSW, as it is
  IOS=DIR                           the IPSW unpacked, which TREE has hard links into
  IPSW_URL=, IPSW_NAME=             where Apple has the IPSW, and what it is called

Nothing of Apple's contents goes into the recipe: a file is there as places in Apple's images, a changed one as the change.
What is written out is the volume's own structure (names, sizes, permissions), as mkapfs.py makes it, and files of ours.
The volume is mkapfs.py's, but for this: a file Apple's image has compressed is taken as it is stored there, and the others
lie plain. (darwin-setup, src/recipe.rs, has the format and carries it out.)
"""
import hashlib
import importlib.util
import os
import plistlib
import stat
import struct
import subprocess
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


apfs = module('mkapfs', REPO + '/tools/apfs/mkapfs.py')
im4p = module('im4p', REPO + '/userland/darwin/tools/im4p.py')
mkidentity = REPO + '/gsi/loader/mkidentity.py'
IOS = os.path.realpath(os.environ.get('IOS') or os.path.dirname(REPO) + '/ios27')
CACHE = 'System/Cryptexes/OS/System/Library/Caches/com.apple.dyld/'
# the images: name here, where unpack.sh puts their files, where in the volume those are
OS, SYS, APP, TREE_IM4P = range(4)
UNPACKED = {OS: 'rootfs', SYS: 'cryptex/os', APP: 'cryptex/app'}
MEMBERS = {OS: 'os', SYS: 'sys', APP: 'app'}
PLAIN, RAW_ATTR, ZLIB, LZBITMAP = 0, 9, 4, 14
CHUNK = 64 << 20                # each has its SHA-256 in the recipe
IMAGE, SCRATCH = 0, 1           # where a copy goes: the volume's image, or the file beside it for what is worked on


class Places:
    """apfs-map's lines: path -> (size, kind, stream's length, [(offset, length)])"""
    def __init__(self, work):
        self.of = {}
        for image, name in MEMBERS.items():
            files = self.of[image] = {}
            with open(f'{work}/{name}.map', encoding='utf-8', errors='surrogateescape') as f:
                for line in f:
                    path, size, kind, length, where = line.rstrip('\n').split('\t')
                    size, kind, length = int(size), int(kind), int(length)
                    parts = [tuple(int(n) for n in p.split(':')) for p in where.split(',') if p]
                    if kind == RAW_ATTR:
                        # the attribute's header, a byte that says "stored", and the file
                        parts, length, kind = [(parts[0][0] + 17, size)], size, PLAIN
                    files[path] = (size, kind, length, parts)


def varint(n):
    out = bytearray()
    while n > 127:
        out.append(n & 127 | 128)
        n >>= 7
    out.append(n)
    return bytes(out)


def text(s):
    s = s if isinstance(s, bytes) else s.encode('utf-8')
    return varint(len(s)) + s


def edits(old, new, path=()):
    """What makes OLD's property list NEW: [(path, new value)] or [(path,)] for what goes"""
    if isinstance(old, dict) and isinstance(new, dict):
        out = [(path + (k,),) for k in old if k not in new]
        for k in new:
            if k not in old:
                out.append((path + (k,), new[k]))
            else:
                out += edits(old[k], new[k], path + (k,))
        return out
    return [] if type(old) is type(new) and old == new else [(path, new)]


def fresh(value):
    """VALUE with no container in it twice (one read from a binary list may be, and is then written once: not so on the phone)"""
    if isinstance(value, dict):
        return {k: fresh(v) for k, v in value.items()}
    return [fresh(v) for v in value] if isinstance(value, list) else value


def binary(value):
    return plistlib.dumps(fresh(value), fmt=plistlib.FMT_BINARY)


class Recipe:
    def __init__(self, tree, work):
        self.tree, self.work = tree, work
        self.places = Places(work)
        self.copies = {OS: [], SYS: [], APP: [], TREE_IM4P: []}
        self.scratch = 0
        self.unpack, self.rewrite, self.plists, self.poke = [], [], [], []
        self.sources = {}                               # (st_dev, st_ino) -> (image, path)
        for image, base in UNPACKED.items():
            for top, _, names in os.walk(f'{IOS}/{base}'):
                for name in names:
                    st = os.lstat(os.path.join(top, name))
                    if stat.S_ISREG(st.st_mode):
                        path = os.path.join(top, name)[len(f'{IOS}/{base}/'):]
                        if path in self.places.of[image]:
                            self.sources.setdefault((st.st_dev, st.st_ino), (image, path))
        self.kinds = {}
        self.ours = 0

    def source_of(self, path):
        """The file of the IPSW that PATH of the tree was made from"""
        for prefix, image in (('System/Cryptexes/OS/', SYS), ('System/Cryptexes/App/', APP), ('', OS)):
            if path.startswith(prefix):
                rest = path[len(prefix):]
                for name in (rest, 'sbin/launchd' if rest == 'sbin/launchd.darwin' else None,
                             'private/var/staged_system_apps/' + rest[13:] if rest.startswith('Applications/') else None):
                    if name in self.places.of[image]:
                        return image, name
        return None

    def room(self, n):
        """N bytes of the scratch file"""
        at = self.scratch
        self.scratch += (n + 4095) // 4096 * 4096
        return at

    def copy(self, image, parts, target, at):
        for offset, length in parts:
            if offset:
                self.copies[image].append((offset, target, at, length))
            at += length

    def contents(self, source, target, at):
        """The file SOURCE as its reader sees it, to TARGET at AT"""
        size, kind, length, parts = self.places.of[source[0]][source[1]]
        if kind == PLAIN:
            self.copy(source[0], parts, target, at)
        else:
            fork = self.room(length)
            self.copy(source[0], parts, SCRATCH, fork)
            self.unpack.append((kind, fork, length, size, target, at))
        return size

    # ---- what is to be done for each file of the tree, before anything has a place

    def sort_out(self, node, path):
        """(how it is stored: a decmpfs type or PLAIN; the stream's length; a function that is given its place)"""
        st = os.lstat(node.source)
        source = self.sources.get((st.st_dev, st.st_ino))
        if source:
            size, kind, length, parts = self.places.of[source[0]][source[1]]
            if size != st.st_size:
                sys.exit(f'recipe: {path}: {st.st_size} bytes here, {size} in the IPSW')
            self.count('taken as it is', size)
            return kind, length, lambda at: self.copy(source[0], parts, IMAGE, at)
        source = self.source_of(path)
        with open(node.source, 'rb') as f:
            data = f.read()
        if source and data[:4] in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf') and path != 'sbin/launchd':
            if self.places.of[source[0]][source[1]][0] != len(data):
                sys.exit(f'recipe: {path}: not of the size it has in the IPSW')
            self.count('a program without pointer authentication', len(data))
            return PLAIN, len(data), lambda at: (self.contents(source, IMAGE, at), self.rewrite.append((0, at, len(data))))
        if path.endswith('.plist'):
            return self.plist(path, data)
        self.count('ours', len(data))
        self.ours += len(data)
        print(f'recipe: ours: {path}, {len(data)} bytes')
        return PLAIN, len(data), lambda at: self.poke.append((at, data))

    def count(self, what, size):
        n, total = self.kinds.get(what, (0, 0))
        self.kinds[what] = (n + 1, total + size)

    def plist(self, path, data):
        value = plistlib.loads(data)
        best = None
        for source in self.plist_sources(path):
            with open(f'{IOS}/{UNPACKED[source[0]]}/{source[1]}', 'rb') as f:
                old = plistlib.load(f)
            change = self.plist_change(path, old, value)
            size = sum(len(binary(c[1])) for c in change if len(c) == 2 and not isinstance(c[1], int)) + 8 * len(change)
            if best is None or size < best[0]:
                best = (size, source, change)
        if best is None or best[0] > len(data) and not path.endswith('xpc/launchd.plist'):
            best = (0, None, [((), value)])
        out = binary(value)
        self.count('a property list, changed' if best[1] else 'a property list of ours', len(out))
        n = len(self.plists)
        self.plists.append([best[1], best[2], None, len(out), value, path])

        def placed(at):
            self.plists[n][2] = at
        return PLAIN, len(out), placed

    def plist_sources(self, path):
        first, name = self.source_of(path), os.path.basename(path)
        if first:
            yield first
        if '/Launch' in path:
            for where in ('LaunchDaemons', 'LaunchAngels', 'NanoLaunchDaemons', 'DeveloperModeLaunchDaemons'):
                if f'System/Library/{where}/{name}' in self.places.of[OS]:
                    yield OS, f'System/Library/{where}/{name}'
        if '375w-812h@3x~iphone' in path:
            twin = path.replace('375w-812h@3x~iphone', '414w-896h@2x~iphone')
            if twin in self.places.of[OS]:
                yield OS, twin

    def plist_change(self, path, old, new):
        if not path.endswith('System/Library/xpc/launchd.plist'):
            return edits(old, new)
        # launchd's cache of its jobs: Apple's, with the jobs as they are in their own files (a number: which plist)
        jobs = {'/' + p[5]: i for i, p in enumerate(self.plists)}
        rest = {k: v for k, v in new.items() if k != 'LaunchDaemons'}
        change = edits({k: v for k, v in old.items() if k != 'LaunchDaemons'}, rest) + [(('LaunchDaemons',), {})]
        for name, job in new['LaunchDaemons'].items():
            if name not in jobs or self.plists[jobs[name]][4] != job:
                sys.exit(f'recipe: {name}: another job in the cache than in its file')
            change.append((('LaunchDaemons', name), jobs[name]))
        return change

    # ---- the volume

    def volume(self):
        me = self

        class Volume(apfs.Volume):
            def collect(self):
                self.items = []
                self.root.oid = apfs.ROOT_DIR_INO

                def walk(node, parent, path):
                    for name in sorted(node.children):
                        child = node.children[name]
                        child.oid = self.new_oid()
                        child.path = path + name
                        self.items.append((child, node.oid))
                        if stat.S_ISDIR(child.mode):
                            walk(child, child.oid, child.path + '/')
                walk(self.root, apfs.ROOT_DIR_INO, '')
                self.data, self.decmpfs, self.inline, self.placed = {}, {}, {}, {}
                files = [node for node, _ in self.items if stat.S_ISREG(node.mode)]
                # (launchd's cache after the jobs in it)
                for node in sorted(files, key=lambda n: n.path.endswith('xpc/launchd.plist')):
                    if node.source.startswith('cache:'):
                        kind, length, placed = me.cache(node)
                    else:
                        node.size = os.path.getsize(node.source)
                        if node.size == 0:
                            continue
                        kind, length, placed = me.sort_out(node, node.path)
                    if kind == PLAIN:
                        sid, node.size = node.oid, length
                    else:
                        sid = self.new_oid()
                        header = struct.pack('<IIQ', apfs.DECMPFS_MAGIC, kind, node.size)
                        self.decmpfs[node.oid] = (header, sid)
                    self.data[sid], self.placed[sid] = ('', '', length), placed

        root = apfs.read_tree(self.tree)
        at = root
        for part in CACHE.strip('/').split('/'):
            at = at.children[part]
        for path in sorted(self.places.of[SYS]):
            prefix = CACHE[len('System/Cryptexes/OS/'):]
            if path.startswith(prefix) and not path.endswith(('.symbols', '.atlas', '.map')):
                name = path[len(prefix):]
                at.children[name] = apfs.Node(name, stat.S_IFREG | 0o644, source='cache:' + path)
        return Volume(0, 'System', root, False, 1683900000 * 1000000000)

    def cache(self, node):
        path = node.source[len('cache:'):]
        size, kind, length, parts = self.places.of[SYS][path]
        node.size = size
        with open(f'{IOS}/{UNPACKED[SYS]}/{path}', 'rb') as a, open(f'{IOS}/dyld-strip/{node.name}', 'rb') as b:
            same = True
            while same and (piece := a.read(1 << 24)):
                same = piece == b.read(1 << 24)
        self.count('the shared cache', size)
        if same and node.name != 'dyld_shared_cache_arm64e':
            return kind, length, lambda at: self.copy(SYS, parts, IMAGE, at)

        def placed(at):
            self.contents((SYS, path), IMAGE, at)
            self.rewrite.append((1, at, size))
            stored, computed = (bytes.fromhex(v) for v in os.environ['GSI_FIPS'].split())
            with open(f'{IOS}/{UNPACKED[SYS]}/{path}', 'rb') as f:
                found = f.read().find(stored)
            if found >= 0:
                self.fips = (at + found, computed, at, size)
        return PLAIN, size, placed

    def identity(self):
        """The identity the loader gives XNU, as pieces of Apple's device tree and what is between them"""
        out = f'{self.work}/identity.idnt'
        subprocess.run([sys.executable, mkidentity, '--blob', out, f'{self.work}/dt.im4p'], check=True)
        with open(out, 'rb') as f:
            want = f.read()
        with open(f'{self.work}/dt.im4p', 'rb') as f:
            member = f.read()
        payload = im4p.payload(member)[1]
        tree = im4p.decompressed(payload) if payload[:3] == b'bvx' else payload
        parts, at, literal = [], 0, bytearray()
        while at < len(want):
            n, found = 6, -1
            while at + n <= len(want) and (p := tree.find(want[at:at + n])) >= 0:
                found, n = p, n + 1
            if found >= 0:
                if literal:
                    parts.append(bytes(literal))
                    literal = bytearray()
                parts.append((found, n - 1))
                at += n - 1
            else:
                literal.append(want[at])
                at += 1
        if literal:
            parts.append(bytes(literal))
        print(f'recipe: the identity: {len(want)} bytes, {sum(len(p) for p in parts if isinstance(p, bytes))} of them between the pieces')
        return len(member), parts

    def make(self, out):
        c = apfs.Container([self.volume()], 256, 'System')
        c.layout()
        v = c.vols[0]
        blocks, free = c.metadata()
        self.fips = None
        for sid, (at, _) in sorted(v.extents.items(), key=lambda e: e[1][0]):
            v.placed[sid](at * apfs.BS)
        if self.fips is None:
            sys.exit('recipe: the value of the self test is not in the shared cache (GSI_FIPS)')
        member, identity = self.identity()
        body = bytearray()
        body += text(os.environ['IPSW_NAME']) + text(os.environ['IPSW_URL']) + varint(c.block_count * apfs.BS)
        with open(f'{self.work}/members', encoding='utf-8') as f:       # MEMBER KIND BYTES (packed), in the images' order
            members = [line.split() for line in f]
        plist_at = []
        for source, *_ in self.plists:
            at = None
            if source:
                size = self.places.of[source[0]][source[1]][0]
                at = self.room(size)
                self.contents(source, SCRATCH, at)
                at = (at, size)
            plist_at.append(at)
        for image, (name, kind, packed) in enumerate(members):
            size = member if image == TREE_IM4P else os.path.getsize(f'{self.work}/{MEMBERS[image]}.dmg')
            body += text(name) + varint(int(kind)) + varint(int(packed)) + varint(size)
            copies = sorted(self.copies[image])
            body += varint(len(copies))
            last = 0
            for offset, target, at, length in copies:
                body += varint(offset - last) + varint(at << 1 | target) + varint(length)
                last = offset
        body += varint(self.scratch)
        body += varint(len(self.unpack)) + b''.join(b''.join(map(varint, u)) for u in self.unpack)
        body += varint(len(self.rewrite)) + b''.join(b''.join(map(varint, r)) for r in self.rewrite)
        at, value, start, size = self.fips
        body += varint(at) + value + varint(start) + varint(size)
        body += varint(len(self.plists))
        for source, (_, change, at, size, _, _) in zip(plist_at, self.plists):
            body += varint(at) + varint(size) + (varint(source[0]) + varint(source[1]) if source else varint(0) * 2)
            body += varint(len(change))
            for path, *new in change:
                kind = 0 if not new else 2 if type(new[0]) is int and path[0] == 'LaunchDaemons' else 1
                body += varint(kind) + varint(len(path)) + b''.join(map(text, path))
                body += b'' if not kind else varint(new[0]) if kind == 2 else text(binary(new[0]))
        body += varint(len(identity))
        for p in identity:
            body += varint(0) + text(p) if isinstance(p, bytes) else varint(1) + varint(p[0]) + varint(p[1])
        pokes = self.poke + [(b * apfs.BS, d) for b, d in blocks.items()]
        pokes.sort()
        body += varint(len(pokes))
        last = 0
        for at, data in pokes:
            body += varint(at - last) + varint(len(data))
            last = at
        for _, data in pokes:
            body += data
        with open(out, 'wb') as f:
            f.write(b'DRWNRCP2' + struct.pack('<Q', len(body)))
            for at in range(0, len(body), 1 << 20):
                z = zlib.compressobj(9, zlib.DEFLATED, -15)
                piece = z.compress(bytes(body[at:at + (1 << 20)])) + z.flush()
                f.write(struct.pack('<I', len(piece)) + piece)
        for what, (n, total) in self.kinds.items():
            print(f'recipe: {n} files, {total / 1e6:.1f} MB: {what}')
        print(f'recipe: a volume of {c.block_count * apfs.BS / 1e9:.2f} GB, {self.scratch / 1e9:.2f} GB beside it while it is made; '
              f'{sum(map(len, self.copies.values()))} copies, {len(self.unpack)} unpacked, {len(self.rewrite)} rewritten, '
              f'{len(self.plists)} property lists; {len(body) / 1e6:.1f} MB, {os.path.getsize(out) / 1e6:.1f} MB compressed')


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    Recipe(sys.argv[1], sys.argv[2]).make(sys.argv[3])
