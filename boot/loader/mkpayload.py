#!/usr/bin/env python3
"""
Build the "XNUP" payload consumed by the boot shim and the XNU loader.

  header : u32 magic "XNUP", u32 size (bytes after the header)
  entries: char name[16], u32 size, u32 reserved, data padded to 16 bytes
  end    : an entry whose name is empty

A payload with a kernel also has an entry "firmware": which of the phone's own files the loader is to read from its
partitions beside those the phone's device tree names, a pattern a line (FIRMWARE below; firmware=FILE replaces it).
The files themselves are never in a payload.

usage: mkpayload.py -o payload.bin name=file [name=file ...] [--cmdline "..."]
"""
import argparse, struct

# (the zap shader's name is in Android's GPU driver alone, by the GPU's model: no device tree says it, and without the file no
# Adreno of these generations starts)
FIRMWARE = b'a*_zap.*\n'
# The modem's image, its data path's (the IPA) and the table of its services: read only when the modem is asked for, as they
# are 85 MB of the phone's memory.
FIRMWARE_MODEM = b'modem.mdt\nmodem.b*\n*_ipa_fws.*\n*.jsn\n'

ap = argparse.ArgumentParser()
ap.add_argument('-o', '--output', required=True)
ap.add_argument('--cmdline', default='')
ap.add_argument('--physbase', default='', help='hex: force XNU physical base (testing)')
ap.add_argument('--usb', action='store_true', help='make the loader stay resident and take commands over USB')
ap.add_argument('--rdres', default='', help='hex size of a root image already placed at the resident address (QEMU)')
ap.add_argument('--checkpoint', default='', help='kernel checkpoint to stop at; 999 = loader self test')
ap.add_argument('items', nargs='*')
args = ap.parse_args()

body = b''
def add(name, data):
    global body
    body += struct.pack('<16sII', name.encode(), len(data), 0) + data + b'\0' * (-len(data) % 16)

for item in args.items:
    name, path = item.split('=', 1)
    add(name, open(path, 'rb').read())
names = [item.split('=', 1)[0] for item in args.items]
if 'kernel' in names and 'firmware' not in names:
    add('firmware', FIRMWARE + (FIRMWARE_MODEM if 'modem=1' in args.cmdline.split() else b''))
if args.cmdline:
    add('cmdline', args.cmdline.encode() + b'\0')
if args.physbase:
    add('physbase', args.physbase.lower().replace('0x', '').encode() + b'\0')
if args.rdres:
    add('rdres', args.rdres.lower().replace('0x', '').encode() + b'\0')
if args.usb:
    add('usb', b'1\0')
if args.checkpoint:
    add('checkpoint', args.checkpoint.encode() + b'\0')
body += b'\0' * 24
open(args.output, 'wb').write(struct.pack('<II', 0x50554E58, len(body)) + body)
print(f'{args.output}: {len(body) + 8} bytes')
