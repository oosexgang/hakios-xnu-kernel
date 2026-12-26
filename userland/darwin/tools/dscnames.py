"""The names of the functions in a dyld shared cache, read from the cache's own files: every image's symbol table and the
local names Apple keeps beside the cache (dyld_shared_cache_arm64e.symbols). For sbtree.py; as a program:

  dscnames.py CACHE ADDRESS...      each address (hexadecimal, without the slide), its function and its image"""
import bisect, glob, mmap, os, re, struct, sys


class Names:
    def __init__(self, cache):
        self.maps, self.files, self.known, self.local = [], {}, {}, {}
        for path in glob.glob(cache + '*'):
            if re.search(r'symbols$|map$|plist$|atlas$', path):
                continue
            with open(path, 'rb') as f:
                m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            if m[:4] == b'dyld':
                self.files[path] = m
                at, count = struct.unpack_from('<II', m, 0x10)
                self.maps += [struct.unpack_from('<QQQ', m, at + 32 * i) + (path,) for i in range(count)]
        self.maps.sort()
        self.starts = [m[0] for m in self.maps]
        main = self.files[cache]
        at, count = struct.unpack_from('<QQ', main, 0x88)               # (imagesText: an image's code, and its path)
        self.images = []
        for i in range(count):
            start, size, path = struct.unpack_from('<QII', main, at + 32 * i + 16)
            self.images.append((start, size, main[path:main.find(b'\0', path)].decode()))
        self.images.sort()
        self.image_starts = [i[0] for i in self.images]
        if os.path.exists(cache + '.symbols'):
            with open(cache + '.symbols', 'rb') as f:
                self.symbols = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            self.locals_at, = struct.unpack_from('<Q', self.symbols, 0x48)
            self.nlist, _, self.strings, _, entries, count = struct.unpack_from('<IIIIII', self.symbols, self.locals_at)
            for i in range(count):
                image, first, n = struct.unpack_from('<QII', self.symbols, self.locals_at + entries + 16 * i)
                self.local[image + self.maps[0][0]] = (first, n)

    def at(self, address):
        """the file an address is in, and where; None: in none"""
        i = bisect.bisect_right(self.starts, address) - 1
        if i < 0 or address >= self.maps[i][0] + self.maps[i][1]:
            return None
        return self.files[self.maps[i][3]], self.maps[i][2] + address - self.maps[i][0]

    @staticmethod
    def string(m, at):
        return m[at:m.find(b'\0', at)].decode('utf8', 'replace')

    def of_image(self, image):
        """an image's functions, by address"""
        if image in self.known:
            return self.known[image]
        out = []
        first, count = self.local.get(image, (0, 0))
        for i in range(first, first + count):
            name, _, _, _, value = struct.unpack_from('<IBBHQ', self.symbols, self.locals_at + self.nlist + 16 * i)
            if value:
                out.append((value, self.string(self.symbols, self.locals_at + self.strings + name)))
        where = self.at(image)
        if where is not None:
            m, start = where
            at, linkedit, table = start + 32, None, None
            for _ in range(struct.unpack_from('<I', m, start + 16)[0]):
                command, size = struct.unpack_from('<II', m, at)
                if command == 0x19 and m[at + 8:at + 18] == b'__LINKEDIT':
                    linkedit = struct.unpack_from('<QQQ', m, at + 24)
                elif command == 2:
                    table = struct.unpack_from('<IIII', m, at + 8)
                at += size
            if linkedit and table:
                base = linkedit[0] - linkedit[2]
                names, strings = self.at(base + table[0]), self.at(base + table[2])
                for i in range(table[1] if names and strings else 0):
                    name, kind, _, _, value = struct.unpack_from('<IBBHQ', names[0], names[1] + 16 * i)
                    if value and kind & 0xe == 0xe:                     # (in a section of the image's own)
                        out.append((value, self.string(strings[0], strings[1] + name)))
        # (Apple leaves "<redacted>" in the image where the name beside the cache is the real one)
        named = {value for value, name in out if name != '<redacted>'}
        self.known[image] = sorted((value, name) for value, name in out if name != '<redacted>' or value not in named)
        return self.known[image]

    def name(self, address):
        """an address's function and image; None: in no image"""
        i = bisect.bisect_right(self.image_starts, address) - 1
        if i < 0 or address >= self.images[i][0] + self.images[i][1]:
            return None
        functions = self.of_image(self.images[i][0])
        j = bisect.bisect_right(functions, (address, '\U0010ffff')) - 1
        return functions[j][1] if j >= 0 else '?', os.path.basename(self.images[i][2])


if __name__ == '__main__':
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    names = Names(sys.argv[1])
    for a in sys.argv[2:]:
        print(a, *(names.name(int(a, 16)) or ('in no image',)))
