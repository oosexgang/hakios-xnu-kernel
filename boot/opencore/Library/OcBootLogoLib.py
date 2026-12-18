"""The boot logo: a picture the loader shows, centred on black, from the moment it starts the kernel until the window
server's first frame, with the kernel's progress bar under it.

It is a PNG of the builder's (HackiOS's own mark: Kernel > BootLogo), 8 bits a channel, RGB or RGBA, not interlaced,
made SIZE pixels wide here (by averaging: it only ever gets smaller) and put over black.

What goes into the payload (the entry "bootlogo"): "HKLOGO2\\0", u32 width, u32 height, then 4 bytes a pixel in the
framebuffer's order (blue, green, red, 0), rows from the top.
"""
from __future__ import annotations

import struct
import zlib
from pathlib import Path

MAGIC = b'HKLOGO2\0'
SIZE = 288


class LogoError(RuntimeError):
    pass


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def read_png(data: bytes) -> tuple[int, int, int, bytes]:
    """(width, height, bytes a pixel, the pixels unfiltered) of an 8-bit RGB or RGBA PNG"""
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise LogoError('not a PNG')
    at, idat, head = 8, [], None
    while at + 8 <= len(data):
        n, kind = struct.unpack_from('>I4s', data, at)
        body = data[at + 8:at + 8 + n]
        if kind == b'IHDR':
            head = struct.unpack('>IIBBBBB', body)
        elif kind == b'IDAT':
            idat.append(body)
        elif kind == b'IEND':
            break
        at += 12 + n
    if head is None:
        raise LogoError('a PNG with no header')
    width, height, depth, colour, _, _, interlace = head
    if depth != 8 or colour not in (2, 6) or interlace:
        raise LogoError('the PNG is not 8-bit RGB or RGBA, or it is interlaced')
    bpp = 3 if colour == 2 else 4
    raw, stride = zlib.decompress(b''.join(idat)), width * bpp
    out, prev = bytearray(), bytearray(stride)
    for y in range(height):
        kind, line = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b, c = prev[x], prev[x - bpp] if x >= bpp else 0
            line[x] = (line[x] + (0, a, b, (a + b) // 2, _paeth(a, b, c))[kind]) & 0xff
        out += line
        prev = line
    return width, height, bpp, bytes(out)


def framebuffer_pixels(width: int, height: int, bpp: int, pixels: bytes, size: int = SIZE) -> tuple[int, int, bytes]:
    """The picture SIZE wide (never wider than it is), over black, as the framebuffer takes it"""
    w = min(size, width)
    h = max(1, height * w // width)
    out = bytearray()
    for y in range(h):
        y0, y1 = y * height // h, max(y * height // h + 1, (y + 1) * height // h)
        for x in range(w):
            x0, x1 = x * width // w, max(x * width // w + 1, (x + 1) * width // w)
            acc, count = [0, 0, 0], 0
            for sy in range(y0, y1):
                row = sy * width
                for sx in range(x0, x1):
                    p = (row + sx) * bpp
                    alpha = pixels[p + 3] if bpp == 4 else 255
                    for k in range(3):
                        acc[k] += pixels[p + k] * alpha // 255
                    count += 1
            r, g, b = (v // count for v in acc)
            out += bytes((b, g, r, 0))
    return w, h, bytes(out)


def from_source(source: Path) -> bytes:
    """The payload's entry from the PNG at SOURCE"""
    w, h, data = framebuffer_pixels(*read_png(source.read_bytes()))
    return MAGIC + struct.pack('<II', w, h) + data
