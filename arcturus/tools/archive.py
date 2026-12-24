#!/usr/bin/env python3
"""The objects of an archive as files, each under a name of its own.

  archive.py DIR ARCHIVE...     into DIR, and their paths, a line, into DIR/list

An `ar x` of an archive with two members of one name leaves the second alone, and Rust's archives have members other people
named. This reads the archive itself: BSD's long names (#1/N) and GNU's (/N) both. Only what the archive has now is in the
list, so an object left in DIR by the archive of before is never linked.

SPDX-License-Identifier: MIT
"""
import sys
from pathlib import Path


def members(data):
    """(name, bytes) of each member of the archive DATA that is an object"""
    if data[:8] != b'!<arch>\n':
        raise ValueError('not an archive')
    at, names = 8, b''
    while at + 60 <= len(data):
        head = data[at:at + 60]
        if head[58:60] != b'`\n':
            raise ValueError(f'no member at {at}')
        name, size = head[:16].rstrip(b' '), int(head[48:58])
        body = data[at + 60:at + 60 + size]
        if len(body) != size:
            raise ValueError(f'the member at {at} runs past the end')
        at += 60 + size + (size & 1)
        if name.startswith(b'#1/'):
            n = int(name[3:])
            name, body = body[:n].rstrip(b'\0'), body[n:]
        elif name == b'//':
            names = body
            continue
        elif name[:1] == b'/' and name[1:].isdigit():
            start = int(name[1:])
            name = names[start:names.index(b'\n', start)]
        name = name.rstrip(b'/').decode(errors='replace')
        if name.startswith('__.SYMDEF') or name in ('', '/SYM64'):
            continue
        yield name, body


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    into = Path(sys.argv[1])
    into.mkdir(parents=True, exist_ok=True)
    listed = []
    for path in sys.argv[2:]:
        try:
            found = list(members(Path(path).read_bytes()))
        except (OSError, ValueError) as e:
            sys.exit(f'archive.py: {path}: {e}')
        for name, body in found:
            if not name.endswith('.o'):
                continue
            out = into / f'{len(listed):04}-{Path(name).name[-80:]}'
            out.write_bytes(body)
            listed.append(str(out))
    if not listed:
        sys.exit('archive.py: no objects in ' + ' '.join(sys.argv[2:]))
    (into / 'list').write_text('\n'.join(listed) + '\n')


if __name__ == '__main__':
    main()
