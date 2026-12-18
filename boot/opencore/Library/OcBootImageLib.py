"""What the phone's bootloader is given, and what is read from its own boot image.

  payload    = "XNUP" container: loader.efi, kernel, ramdisk, boot arguments (HackiOS's mkpayload.py format)
  boot image = Android boot image v0-v2 whose "kernel" is gzip(OpenDuet + payload) + the phone's device trees
               (OcDuetLib.boot_image)
  stock_dtbs = the device trees of the phone's own boot image, which ABL picks from and lays its overlays on
"""
from __future__ import annotations

import hashlib
import re
import struct
import zlib

PAYLOAD_MAGIC = 0x50554E58                 # "XNUP"
PAYLOAD_MAX = 0x04000000                   # the room the UEFI's memory map leaves for a payload
BASE, KERNEL_OFFSET, RAMDISK_OFFSET, TAGS_OFFSET, DTB_OFFSET = 0x10000000, 0x8000, 0x01000000, 0x100, 0x01F00000
PAGE = 2048
PAGES = (2048, 4096, 16384)                # the page sizes ABLs take (header 0 to 2; 3 and 4 are 4096)
CMDLINE = 'opencore'                       # a boot image's own command line: some bootloaders refuse an empty one
RAMDISK = b'dummy'                         # a bootloader may refuse an image with no ramdisk; OpenDuet never reads it


class ImageError(ValueError):
    pass


# --- payload ---------------------------------------------------------------------------------
def payload(entries, cmdline: str = '', usb: bool = False) -> bytes:
    """entries: (name, bytes) in order: loader.efi, kernel, ramdisk, identity..."""
    body = bytearray()

    def add(name, data):
        if len(name.encode()) > 15:
            raise ImageError(f'payload entry name too long: {name}')
        body.extend(struct.pack('<16sII', name.encode(), len(data), 0))
        body.extend(data)
        body.extend(b'\0' * (-len(data) % 16))

    for name, data in entries:
        add(name, data)
    if cmdline:
        add('cmdline', cmdline.encode() + b'\0')
    if usb:
        add('usb', b'1\0')
    body.extend(b'\0' * 24)
    return struct.pack('<II', PAYLOAD_MAGIC, len(body)) + bytes(body)


def payload_entries(blob: bytes) -> list[tuple[str, bytes]]:
    """The entries of an XNUP payload, in order. ImageError for a payload cut short or not one at all."""
    if len(blob) < 8:
        raise ImageError('not an XNUP payload: too short')
    magic, size = struct.unpack_from('<II', blob)
    if magic != PAYLOAD_MAGIC:
        raise ImageError('not an XNUP payload')
    if 8 + size > len(blob):
        raise ImageError(f'the payload says {size} bytes; {len(blob) - 8} are there')
    at, end, out = 8, 8 + size, []
    while at + 24 <= end:
        name, length, _ = struct.unpack_from('<16sII', blob, at)
        name = name.rstrip(b'\0').decode(errors='replace')
        if not name:
            break
        at += 24
        if at + length > end:
            raise ImageError(f'payload entry {name}: {length} bytes run past the payload\'s end')
        out.append((name, blob[at:at + length]))
        at += length + (-length % 16)
    return out


# --- the Android boot image ------------------------------------------------------------------
def android_image(kernel: bytes, header_version: int = 1, dtb: bytes = b'', os_version: int = 0,
                  cmdline: str = CMDLINE, page: int = PAGE) -> bytes:
    """An Android boot image, header v0 to v4, as mkbootimg makes it. DTB goes into v2's dtb section; v0 and v1 carry
    the trees appended to the kernel (the caller's), v3 and v4 have none: ABL takes them from vendor_boot.
    OS_VERSION (os_version_of) and CMDLINE fill the header's own; OpenDuet reads neither. (A Pixel's bootloader takes
    the OS version from the AVB footer instead: OcAvbLib.)"""
    if header_version not in (0, 1, 2, 3, 4):
        raise ImageError(f'header version {header_version}: 0 to 4 are made here')
    if page not in PAGES:
        raise ImageError(f'page size {page}: one of {", ".join(map(str, PAGES))}')

    def pad(data, page):
        return data + b'\0' * (-len(data) % page)
    if header_version >= 3:
        # v3/v4: a 4K page, no addresses (ABL places everything), no second stage, no dtb (vendor_boot's)
        header = struct.pack('<8s4I4I I1536s', b'ANDROID!', len(kernel), len(RAMDISK), os_version,
                             1580 + (4 if header_version == 4 else 0), 0, 0, 0, 0, header_version,
                             cmdline.encode()[:1535])
        if header_version == 4:
            header += struct.pack('<I', 0)                   # signature_size: unsigned (an unlocked bootloader)
        return pad(header, 4096) + pad(kernel, 4096) + pad(RAMDISK, 4096)
    dtb = dtb if header_version == 2 else b''
    sha = hashlib.sha1()
    for part in (kernel, RAMDISK, b''):
        sha.update(part)
        sha.update(struct.pack('<I', len(part)))
    if header_version >= 1:
        sha.update(struct.pack('<I', 0))                  # (the recovery dtbo: none)
    if header_version >= 2:
        sha.update(dtb)
        sha.update(struct.pack('<I', len(dtb)))
    header = struct.pack('<8s10I16s512s32s1024s', b'ANDROID!', len(kernel), BASE + KERNEL_OFFSET, len(RAMDISK),
                         BASE + RAMDISK_OFFSET, 0, 0, BASE + TAGS_OFFSET, page, header_version, os_version, b'',
                         cmdline.encode()[:511], sha.digest(), b'')
    if header_version >= 1:
        header += struct.pack('<IQI', 0, 0, len(header) + 16 + (12 if header_version >= 2 else 0))
    if header_version >= 2:
        header += struct.pack('<IQ', len(dtb), BASE + DTB_OFFSET)
    return pad(header, page) + pad(kernel, page) + pad(RAMDISK, page) + (pad(dtb, page) if dtb else b'')


def os_version_of(release: str, patch: str) -> int:
    """The header's os_version, as mkbootimg packs it: Android A.B.C and its security patch level YYYY-MM.
    0 for what cannot be read."""
    numbers = [int(n) for n in re.findall(r'\d+', release or '')[:3]] + [0, 0, 0]
    level = re.match(r'(\d{4})-(\d{2})', patch or '')
    if not numbers[0] or not level:
        return 0
    a, b, c = (min(n, 127) for n in numbers[:3])
    year, month = int(level.group(1)) - 2000, int(level.group(2))
    return (a << 14 | b << 7 | c) << 11 | (year & 0x7f) << 4 | (month & 0xf)


def stock_os_version(boot_partition_start: bytes) -> int:
    """The os_version of the phone's own boot image (its first bytes), or 0."""
    if boot_partition_start[:8] != b'ANDROID!' or len(boot_partition_start) < 48:
        return 0
    version = struct.unpack_from('<I', boot_partition_start, 40)[0]
    return struct.unpack_from('<I', boot_partition_start, 16 if version >= 3 else 44)[0]


def stock_page(boot_partition_start: bytes) -> int | None:
    """The page size of the phone's own boot image (header 0 to 2), or None."""
    if boot_partition_start[:8] != b'ANDROID!' or len(boot_partition_start) < 44:
        return None
    if struct.unpack_from('<I', boot_partition_start, 40)[0] >= 3:
        return None
    page = struct.unpack_from('<I', boot_partition_start, 36)[0]
    return page if page in PAGES else None


def header_version(boot_partition_start: bytes) -> int | None:
    """The header version of a boot partition's first bytes (an image of the phone's own boot), or None."""
    if boot_partition_start[:8] != b'ANDROID!' or len(boot_partition_start) < 44:
        return None
    return struct.unpack_from('<I', boot_partition_start, 40)[0]


# --- the phone's own device trees ------------------------------------------------------------------
DTB_MAGIC = b'\xd0\x0d\xfe\xed'


def _dtbs_at(blob: bytes, at: int) -> bytes:
    """The device trees one after another from AT, each whole by its own totalsize."""
    out = bytearray()
    while at + 40 <= len(blob) and blob[at:at + 4] == DTB_MAGIC:
        size = struct.unpack_from('>I', blob, at + 4)[0]
        if size < 40 or at + size > len(blob):
            break
        out += blob[at:at + size]
        at += size
    return bytes(out)


def stock_dtbs(boot: bytes, vendor_boot: bytes = b'') -> bytes:
    """The device trees of a stock boot image: v2's dtb section; v0/v1's, appended to the kernel (gzip'd or raw); v3
    and v4 keep them in vendor_boot. b'' when there are none."""
    if boot[:8] != b'ANDROID!' or len(boot) < 1660:
        return b''
    kernel_size, _, ramdisk_size, _, second_size, _, _, page, version = struct.unpack_from('<9I', boot, 8)
    if version >= 3:
        if vendor_boot[:8] != b'VNDRBOOT' or len(vendor_boot) < 2112:
            return b''
        page = struct.unpack_from('<I', vendor_boot, 12)[0]
        vendor_ramdisk = struct.unpack_from('<I', vendor_boot, 24)[0]
        header_size, dtb_size = struct.unpack_from('<II', vendor_boot, 2096)
        at = -(-header_size // page) * page + -(-vendor_ramdisk // page) * page
        return _dtbs_at(vendor_boot[:at + dtb_size], at)
    if page not in (2048, 4096, 16384):
        return b''

    def pages(n):
        return -(-n // page) * page
    kernel_at = page
    if version == 2:
        dtbo_size = struct.unpack_from('<I', boot, 1632)[0]
        dtb_size = struct.unpack_from('<I', boot, 1648)[0]
        at = kernel_at + pages(kernel_size) + pages(ramdisk_size) + pages(second_size) + pages(dtbo_size)
        if dtb_size:
            return _dtbs_at(boot[:at + dtb_size], at)
    kernel = boot[kernel_at:kernel_at + kernel_size]
    if kernel[:2] == b'\x1f\x8b':
        inflate = zlib.decompressobj(31)
        try:
            inflate.decompress(kernel)
        except zlib.error:
            return b''
        rest = inflate.unused_data
        return _dtbs_at(rest, rest.find(DTB_MAGIC)) if DTB_MAGIC in rest else b''
    if kernel[56:60] == b'ARMd':
        image_size = struct.unpack_from('<Q', kernel, 16)[0]
        at = kernel.find(DTB_MAGIC, min(image_size, len(kernel)) if image_size else 64)
        return _dtbs_at(kernel, at) if at >= 0 else b''
    return b''


# --- reading an image back -------------------------------------------------------------------------
def header_of(image: bytes) -> dict:
    """An Android boot image's header: version, page, sizes, os_version and command line."""
    if image[:8] != b'ANDROID!' or len(image) < 1660:
        raise ImageError('not an Android boot image')
    version = struct.unpack_from('<I', image, 40)[0]
    if version >= 3:
        kernel, ramdisk, os_version, header_size = struct.unpack_from('<4I', image, 8)
        cmdline = image[44:44 + 1536]
        page = 4096
    else:
        kernel, _, ramdisk, _, _, _, _, page = struct.unpack_from('<8I', image, 8)
        os_version = struct.unpack_from('<I', image, 44)[0]
        cmdline = image[64:64 + 512]
    return {'version': version, 'page': page, 'kernel_size': kernel, 'ramdisk_size': ramdisk,
            'os_version': os_version, 'cmdline': cmdline.split(b'\0', 1)[0].decode(errors='replace')}


def os_version_text(os_version: int) -> str:
    """os_version as Android A.B.C and its patch level YYYY-MM; '' for 0."""
    if not os_version:
        return ''
    version, level = os_version >> 11, os_version & 0x7ff
    return f'{version >> 14}.{version >> 7 & 0x7f}.{version & 0x7f}, patch {2000 + (level >> 4)}-{level & 0xf:02}'

