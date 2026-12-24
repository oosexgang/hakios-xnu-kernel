#!/usr/bin/env python3
"""A Mach-O built for macOS made iOS's: LC_BUILD_VERSION's platform (2) and versions, and the frameworks' paths without
macOS's Versions/X/ (iOS's frameworks are flat). The code is the same; the imports must be in iOS's cache."""
import struct, sys
src, dst = sys.argv[1], sys.argv[2]
b = bytearray(open(src, 'rb').read())
magic, cpu, sub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<IiiIIIII', b, 0)
assert magic == 0xfeedfacf, 'not a thin 64-bit Mach-O'
off = 32
changed = []
for _ in range(ncmds):
    cmd, size = struct.unpack_from('<II', b, off)
    if cmd == 0x32:  # LC_BUILD_VERSION
        plat, minos, sdk = struct.unpack_from('<III', b, off + 8)
        struct.pack_into('<III', b, off + 8, 2, 0x00100000, 0x001b0200)
        changed.append('build version: platform %d -> 2 (iOS 16.0, SDK 27.2)' % plat)
    elif cmd in (0xc, 0x80000018, 0x8000001f, 0x80000023):  # LC_LOAD_DYLIB, WEAK, REEXPORT, LAZY
        nameoff = struct.unpack_from('<I', b, off + 8)[0]
        s = off + nameoff
        e = b.index(0, s)
        name = b[s:e].decode()
        new = name
        for v in ('/Versions/A/', '/Versions/B/', '/Versions/C/'):
            new = new.replace(v, '/')
        if new != name:
            b[s:off + size] = new.encode().ljust(off + size - s, b'\0')
            changed.append('%s -> %s' % (name, new))
    elif cmd == 0x24 or cmd == 0x25:  # LC_VERSION_MIN_MACOSX / IPHONEOS
        raise SystemExit('old version load command: not handled')
    off += size
open(dst, 'wb').write(b)
print('\n'.join(changed))
