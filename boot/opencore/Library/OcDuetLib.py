"""OpenDuet: OpenCore's own UEFI for Snapdragon phones (Platform/OpenDuet), built and packed.

ABL boots it as it boots Linux; it reads the phone's memory from the device tree ABL gives every kernel, builds the
little UEFI HackiOS's loader needs and starts the loader. Nothing in it is per phone: what is (the screen, where the
loader looks for its payload) is written into the image's config block at 0x40 when it is packed.

  build(out)                       the image, from source, with LLVM's clang, ld.lld and llvm-objcopy
  configure(image, ...)            its config block filled in
  boot_image(duet, payload, dtb)   the Android boot image fastboot boot takes: gzip(OpenDuet + payload) + the tree
"""
from __future__ import annotations

import gzip
import struct
import subprocess
import tempfile
import time
from pathlib import Path

from . import OcBootImageLib
from .OcHakiosLib import first

SOURCE = Path(__file__).resolve().parents[1] / 'Platform/OpenDuet'
CONFIG_AT = 0x40
CONFIG = struct.Struct('<4sIQQQQIIIIQI4xQ')       # OpenDuet.c, struct duet_config
PAYLOAD_BASE = 0xF0000000                         # HackiOS's loader looks for its payload there (conventions.h)
PAYLOAD_MAX = 0x04000000
FLAGS = ['--target=aarch64-none-elf', '-ffreestanding', '-fno-builtin', '-nostdlib', '-fpie', '-mstrict-align',
         '-mgeneral-regs-only', '-O2', '-fno-stack-protector', '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
         '-Wall', '-Wextra', '-Wno-unused-parameter']     # (the services OpenDuet has not got take parameters they never read)


class DuetError(RuntimeError):
    pass


warnings: list[str] = []         # what the compiler warned of in the last build (shown by opencore build)


def tools() -> tuple[str, str, str]:
    clang = first('/opt/homebrew/opt/llvm/bin/clang', '/usr/local/opt/llvm/bin/clang', 'clang')
    lld = first('ld.lld', '/opt/homebrew/opt/lld/bin/ld.lld', '/opt/homebrew/opt/llvm/bin/ld.lld', '/opt/homebrew/bin/ld.lld')
    objcopy = first('/opt/homebrew/opt/llvm/bin/llvm-objcopy', '/usr/local/opt/llvm/bin/llvm-objcopy', 'llvm-objcopy')
    if not clang or not lld or not objcopy:
        raise DuetError('building OpenDuet needs clang, ld.lld and llvm-objcopy (brew install llvm lld; sudo apt install '
                        'clang lld llvm)')
    return clang, lld, objcopy


def newest_source() -> float:
    return max(f.stat().st_mtime for f in SOURCE.iterdir() if f.is_file())


def build(out: Path) -> Path:
    """Platform/OpenDuet into OUT: a flat arm64 image, its size a multiple of 4K (the payload goes right behind)."""
    clang, lld, objcopy = tools()
    warnings.clear()
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        objects = []
        for source in ('OpenDuet.S', 'OpenDuet.c'):
            obj = work / (source + '.o')
            done = subprocess.run([clang, *FLAGS, '-c', str(SOURCE / source), '-o', str(obj)], capture_output=True,
                                  text=True)
            if done.returncode:
                raise DuetError(f'{source} did not compile:\n{done.stderr[-1500:]}')
            warnings.extend(line for line in done.stderr.splitlines() if 'warning:' in line)
            objects.append(str(obj))
        elf = work / 'OpenDuet.elf'
        done = subprocess.run([lld, '-pie', '--no-dynamic-linker', '-z', 'norelro', '-T', str(SOURCE / 'OpenDuet.ld'),
                               '-o', str(elf), *objects], capture_output=True, text=True)
        if done.returncode:
            raise DuetError(f'OpenDuet did not link:\n{done.stderr[-1500:]}')
        out.parent.mkdir(parents=True, exist_ok=True)
        # (the bss as zeros in the file: the payload goes right behind the image, never under its bss)
        done = subprocess.run([objcopy, '--set-section-flags', '.bss=alloc,load,contents', '-O', 'binary', str(elf),
                               str(out)], capture_output=True, text=True)
        if done.returncode:
            raise DuetError(f'OpenDuet was not made flat:\n{done.stderr[-1500:]}')
    image = out.read_bytes()
    image += b'\0' * (-len(image) % 4096)
    if image[56:60] != b'ARMd' or image[CONFIG_AT:CONFIG_AT + 4] != b'ODCF':
        raise DuetError('OpenDuet: the image has no arm64 header or no config block')
    out.write_bytes(image)
    return out


def configure(image: bytes, fb: tuple[int, int, int, int] | None, payload_size: int = 0, uart: int = 0,
              payload_base: int = PAYLOAD_BASE, payload_max: int = PAYLOAD_MAX, epoch: int | None = None) -> bytes:
    """IMAGE with its config block filled in: FB (base, width, height, stride in pixels) or None, the payload that
    follows it, a UART. image_size in the arm64 header is made to cover the payload, so that ABL puts nothing there."""
    if image[CONFIG_AT:CONFIG_AT + 4] != b'ODCF':
        raise DuetError('not an OpenDuet image')
    base, width, height, stride = fb or (0, 0, 0, 0)
    # (EPOCH: the time now, unless given; OpenDuet's GetTime counts on from it)
    block = CONFIG.pack(b'ODCF', 1, len(image) if payload_size else 0, payload_base, payload_max, base, width, height,
                        stride, 32, uart, 0, int(time.time()) if epoch is None else epoch)
    out = bytearray(image)
    out[CONFIG_AT:CONFIG_AT + CONFIG.size] = block
    struct.pack_into('<Q', out, 16, len(image) + payload_size + (-payload_size % 4096))
    return bytes(out)


def boot_image(duet: bytes, payload: bytes, dtb: bytes, fb: tuple[int, int, int, int] | None,
               header_version: int = 1, payload_base: int = PAYLOAD_BASE, os_version: int = 0,
               cmdline: str = OcBootImageLib.CMDLINE, page: int = OcBootImageLib.PAGE) -> bytes:
    """The Android boot image, its kernel gzip(OpenDuet, configured, + the payload). The phone's device trees go
    where its own boot image keeps them: appended to the kernel (v0, v1), the dtb section (v2), or nowhere (v3, v4:
    ABL takes them from the vendor_boot partition)."""
    if payload and struct.unpack_from('<I', payload)[0] != OcBootImageLib.PAYLOAD_MAGIC:
        raise DuetError('the payload is not an XNUP container')
    if len(payload) > PAYLOAD_MAX - 0x1000:
        raise DuetError(f'the payload is {len(payload)} bytes; {PAYLOAD_MAX:#x} is kept for it')
    if header_version < 3 and dtb[:4] != b'\xd0\x0d\xfe\xed':
        raise DuetError('the device tree is not a DTB')
    blob = configure(duet, fb, len(payload), payload_base=payload_base) + payload
    blob += b'\0' * (-len(blob) % 16)
    kernel = gzip.compress(blob, 6, mtime=0)
    if header_version < 2:
        kernel += dtb
    return OcBootImageLib.android_image(kernel, header_version, dtb if header_version == 2 else b'', os_version,
                                        cmdline, page)
