#!/usr/bin/env python3
"""verify-ops.py APFS-TOOL IMAGE: what apfs-wtest ops says the volume holds (IMAGE.census, IMAGE.xattrs) against what
the reader finds (apfs-tool census -- a link's hash is its target's --, and stat for the xattrs): differences printed, the exit status 1 if any."""
import subprocess, sys
tool, img = sys.argv[1], sys.argv[2]

def fnv(b):
    h = 0xcbf29ce484222325
    for c in b:
        h = ((h ^ c) * 0x100000001b3) & 0xffffffffffffffff
    return '%016x' % h

got = {}
for line in subprocess.run([tool, 'census', img, '/'], capture_output=True, text=True).stdout.splitlines():
    f = line.split('\t')
    got[f[0]] = f
want = {}
for line in open(img + '.census'):
    f = line.rstrip('\n').split('\t')
    want[f[0]] = f
bad = 0
for p in sorted(set(got) | set(want)):
    if p not in got or p not in want:
        print('only in', 'model' if p in want else 'volume', p); bad += 1; continue
    w, g = want[p], got[p]
    if w[1] != g[1]:
        print('type', p, w[1], g[1]); bad += 1; continue
    if w[1] == '8' and (w[2] != g[2] or w[3] != g[5] or w[4] != g[6]):
        print('file', p, 'want mode/size/hash', w[2:], 'got', g[2], g[5], g[6]); bad += 1
    if w[1] == '4' and w[2] != g[2]:
        print('dir mode', p, w[2], g[2]); bad += 1
    if w[1] == '10' and g[6] not in (fnv(w[2].encode()), fnv(w[2].encode() + b'\0')):
        print('link', p, 'want', w[2]); bad += 1
# xattrs
wx = {}
for line in open(img + '.xattrs'):
    p, n, l = line.rstrip('\n').split('\t')
    wx.setdefault(p, {})[n] = int(l)
for p in sorted(set(wx) | {q for q in want if want[q][1] in ('4', '8')}):
    out = subprocess.run([tool, 'stat', img, p], capture_output=True, text=True).stdout
    gx = {}
    for line in out.splitlines():
        s = line.split()
        if s and s[0] == 'xattr':
            gx[s[1]] = int(s[s.index('bytes') - 1]) if 'bytes' in s else -1
    if gx != wx.get(p, {}):
        print('xattrs', p, 'want', wx.get(p, {}), 'got', gx); bad += 1
print('verify: %d entries, %d differences' % (len(want), bad))
sys.exit(1 if bad else 0)
