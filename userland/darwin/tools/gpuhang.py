#!/usr/bin/env python3
"""gpuhang.py RUN.log[.live] ...: how a run that stopped answering ended, as far as the GPU goes.

A run whose phone went silent (bench: "no answer", logs/TIME-run.log.live and no TIME-run.log) has left the kernel's
log as the loader last fetched it: its head and its ring, the ring's end current. With boot-arg gpu_log=1 every
submission is "tl: Q FENCE at US: ..." (iokit/BoardGPU.cpp) and its end "tl: q FENCE took ..." (bsd/dev/board/gpu/adreno_queue.c); the
timeline's other lines ("tl: X ... at US", "tl: a US ...") say how long after the last submission the rest of the system
went on. Printed for each log: the submissions given and never seen done, and the last timeline time after the last
of them -- a few milliseconds of everything still running, then nothing, is the whole phone stopped, the loader's core
too, not a GPU that hung alone (that one the kernel reports after a second: "no answer"). A run that ended well
fetched mid-run looks the same: only a log without its TIME-run.log beside it is a phone that stopped.

The newest snapshot is read when LOG.live.N files exist beside it (BENCH_FOLLOW_KEEP=1)."""
import glob, os, re, sys


def newest(path):
    if path.endswith('.live'):
        snaps = [p for p in glob.glob(path + '.*') if p.rsplit('.', 1)[1].isdigit()]
        if snaps:
            return max(snaps, key=lambda p: int(p.rsplit('.', 1)[1]))
    return path


def times(line):
    """the microsecond times a timeline line carries"""
    m = re.match(r'tl: (?:a|o) (\d+)', line)
    if m:
        return [int(m.group(1))]
    return [int(t) for t in re.findall(r' at (\d+)', line)]


def look(path):
    path = newest(path)
    given, done, last_q_at, last_at, last_q = {}, set(), None, None, None
    for line in open(path, errors='replace'):
        line = line.rstrip('\n')
        i = line.find('tl: ')
        if i < 0:
            continue
        line = line[i:]
        m = re.match(r'tl: Q (\d+) at (\d+): (.*)', line)
        if m:
            given[int(m.group(1))] = (int(m.group(2)), m.group(3))
            last_q, last_q_at = int(m.group(1)), int(m.group(2))
        m = re.match(r'tl: q (\d+) took (\d+)', line)
        if m:
            done.add(int(m.group(1)))
        for t in times(line):
            # (the ring's oldest lines come after the head's: the newest time is the largest)
            last_at = t if last_at is None or t > last_at else last_at
    print(f'{path}:')
    if last_q is None:
        print('  no submissions in the log (boot-arg gpu_log=1)')
        return
    # (only those after the last one done: the head's early ones end in the part of the ring since lost)
    open_ = sorted(f for f in given if f > max(done, default=0))
    for f in open_:
        at, what = given[f]
        print(f'  submission {f} given at {at / 1e6:.3f} s, never seen done: {what}')
    if not open_:
        print(f'  every submission seen done; the last, {last_q}, at {last_q_at / 1e6:.3f} s')
    if last_at is not None:
        print(f'  the timeline went on {(last_at - last_q_at) / 1000:.1f} ms after the last submission, then stops')


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for p in sys.argv[1:]:
        if not os.path.exists(p):
            print(f'{p}: no such file')
            continue
        look(p)


if __name__ == '__main__':
    main()
