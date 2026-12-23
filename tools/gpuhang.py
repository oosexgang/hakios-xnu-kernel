#!/usr/bin/env python3
"""The command buffers a GPU that did not answer was in, as the kernel wrote them into its log, taken apart.

  tools/gpuhang.py LOG                 every buffer dumped, packet by packet
  tools/gpuhang.py LOG --list          which buffers there are: their GPU addresses and lengths
  tools/gpuhang.py LOG --at ADDRESS    that buffer only (the first one is what the GPU was given; the others what its
                                       packets ran: CP_INDIRECT_BUFFER's buffers and CP_SET_DRAW_STATE's groups)

The kernel writes them with boot-arg gpu_hang_dump=1 (drivers/iokit/BoardGPU.cpp, DarwinGPUUserClient::dump), eight
words a line: "gpu hang: ADDRESS AT/WORDS w0 ... w7". A report written again (the waits that time out one after the
other) gives the same buffers: each line is taken once. Lines another message cut in two are left out, and the words
they had are shown as deadbeef.

The names of the packets, registers and events are those of graphics/arcturus/include/arcturus-engine (a6xx.hpp,
pm4.hpp); what they do not name is shown by number.
"""
import re
import sys
from pathlib import Path

HEADERS = Path(__file__).resolve().parents[1] / 'graphics/arcturus/include/arcturus-engine'
LINE = re.compile(r'gpu hang: ([0-9a-f]+) ([0-9a-f]{5})/([0-9a-f]{5}) ((?:[0-9a-f]{8} ){7}[0-9a-f]{8})\s*$')


def names():
    text = (HEADERS / 'a6xx.hpp').read_text() + (HEADERS / 'pm4.hpp').read_text()
    regs, ops, events = {}, {}, {}
    for m in re.finditer(r'constexpr uint32_t REG_A6XX_(\w+) = (0x[0-9a-fA-F]+|\d+);', text):
        regs.setdefault(int(m[2], 0), m[1])
    for m in re.finditer(r'\b(CP_\w+) = (0x[0-9a-fA-F]+|\d+),', text):
        ops.setdefault(int(m[2], 0), m[1])
    for m in re.finditer(r'\bk\w+ = (0x[0-9a-fA-F]+),\s+// (CP_\w+)', text):    # (pm4.hpp's: kNop = 0x10, // CP_NOP)
        ops.setdefault(int(m[1], 0), m[2])
    for m in re.finditer(r'^\s+([A-Z][A-Z0-9_]+) = (\d+),\s+// adreno_pm4', text, re.M):
        events.setdefault(int(m[2]), m[1])
    return regs, ops, events


def buffers(log):
    """{address: (words, {line's place: its 8 words})} in the order they first appear"""
    out = {}
    for line in open(log, errors='replace'):
        m = LINE.match(line.strip())
        if m:
            address, at, count = int(m[1], 16), int(m[2], 16), int(m[3], 16)
            out.setdefault(address, (count, {}))[1].setdefault(at, [int(x, 16) for x in m[4].split()])
    return out


def packets(words, regs, ops, events):
    """the packets of WORDS, a line each: place, what it is"""
    i = 0
    while i < len(words):
        h = words[i]
        if h >> 28 == 7:
            op, count = (h >> 16) & 0x7f, h & 0x3fff
            body = words[i + 1:i + 1 + count]
            name = ops.get(op, 'CP_%#04x' % op)
            extra = ''
            if name == 'CP_EVENT_WRITE' and body:
                extra = ' ' + events.get(body[0] & 0xff, str(body[0] & 0xff))
            elif name == 'CP_INDIRECT_BUFFER' and len(body) >= 3:
                extra = ' -> %#x, %d words' % (body[0] | body[1] << 32, body[2] & 0xfffff)
            elif name == 'CP_SET_DRAW_STATE':
                extra = ' ' + ' '.join('[group %d: %d words at %#x]' % ((body[k] >> 24) & 0x1f, body[k] & 0xffff,
                                                                         body[k + 1] | body[k + 2] << 32)
                                       for k in range(0, len(body) - 2, 3))
            shown = ' '.join('%08x' % x for x in body[:6]) + (' ...' if count > 6 else '')
            yield i, '%s%s  %s' % (name, extra, shown)
            i += 1 + count
        elif h >> 28 == 4:
            reg, count = (h >> 8) & 0x7ffff, h & 0x7f
            body = words[i + 1:i + 1 + count]
            yield i, '  ' + ' '.join('%s=%08x' % (regs.get(reg + k, '%05x' % (reg + k)), v) for k, v in enumerate(body))
            i += 1 + count
        else:
            yield i, '?? %08x' % h
            i += 1


def main(argv):
    if len(argv) < 2 or argv[1] in ('-h', '--help'):
        print(__doc__.strip())
        return 0 if len(argv) >= 2 else 2
    found = buffers(argv[1])
    if not found:
        print('%s: no "gpu hang:" lines (boot-arg gpu_hang_dump=1, and a GPU that did not answer)' % argv[1], file=sys.stderr)
        return 1
    only = int(argv[argv.index('--at') + 1], 16) if '--at' in argv else None
    regs, ops, events = names()
    for address, (count, lines) in found.items():
        missing = [at for at in range(0, count, 8) if at not in lines]
        if '--list' in argv:
            print('%#x: %d words%s' % (address, count, ', %d lines lost' % len(missing) if missing else ''))
            continue
        if only is not None and address != only:
            continue
        print('==== %#x: %d words%s' % (address, count, ', %d lines lost' % len(missing) if missing else ''))
        words = []
        for at in range(0, count, 8):
            words += lines.get(at, [0xdeadbeef] * 8)
        for at, text in packets(words[:count], regs, ops, events):
            print('%05x %s' % (at, text))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
