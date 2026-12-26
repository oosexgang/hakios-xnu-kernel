#!/usr/bin/env python3
"""The payload of an Apple image file (IM4P: a DER sequence of "IM4P", a type, a description and the data).

  im4p.py FILE OUT

The data may be compressed with LZFSE ("bvx2"...): then Apple's decoder is needed, as for aea.py (LZFSE_LIB=PATH).
"""
import ctypes
import ctypes.util
import os
import sys


def element(data, at):
    """(tag, where its content starts, where it ends)"""
    tag, size, at = data[at], data[at + 1], at + 2
    if size & 0x80:
        count = size & 0x7F
        size, at = int.from_bytes(data[at:at + count], 'big'), at + count
    if at + size > len(data):
        sys.exit('im4p: the file is cut short')
    return tag, at, at + size


def payload(data):
    tag, at, end = element(data, 0)
    if tag != 0x30:
        sys.exit('im4p: not an IM4P')
    parts = []
    while at < end:
        tag, start, stop = element(data, at)
        parts.append((tag, data[start:stop]))
        at = stop
    if len(parts) < 4 or parts[0] != (0x16, b'IM4P') or parts[3][0] != 0x04:
        sys.exit('im4p: not an IM4P')
    return parts[1][1].decode(), parts[3][1]


def decompressed(data):
    path = os.environ.get('LZFSE_LIB') or ctypes.util.find_library('lzfse')
    if not path:
        sys.exit('im4p: the data is compressed and there is no LZFSE library (LZFSE_LIB=PATH)')
    decode = ctypes.CDLL(path).lzfse_decode_buffer
    decode.restype = ctypes.c_size_t
    decode.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p]
    room = 16 << 20
    out = ctypes.create_string_buffer(room)
    size = decode(out, room, data, len(data), None)
    if not 0 < size < room:
        sys.exit('im4p: LZFSE could not expand the data')
    return out.raw[:size]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    with open(sys.argv[1], 'rb') as f:
        kind, data = payload(f.read())
    if data[:3] == b'bvx':
        data = decompressed(data)
    with open(sys.argv[2], 'wb') as f:
        f.write(data)
    print(f'im4p: {kind}, {len(data)} bytes')


if __name__ == '__main__':
    main()
