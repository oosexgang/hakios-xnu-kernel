"""Everything a port is made from, read off the phone over adb into one folder. Read-only on the phone: getprop, cat,
ls, tar of /proc/device-tree, adb pull. With root (asked for, never assumed) it also reads the live device tree, the
memory map, the partitions' sizes, and the boot image's header and device trees.

  DUMP/manifest.json      what was read, when, with root or not, the SHA-256 of each file
  DUMP/props.json         getprop, with the serial number, IMEI and radio addresses taken out
  DUMP/proc/              cpuinfo, meminfo, version, cmdline (scrubbed), iomem (root)
  DUMP/display.json       the panel's size and density as Android reports them
  DUMP/partitions.json    the partitions by name: their block device and size
  DUMP/dtb/android.dtb    the phone's device tree (scrubbed), from /sys/firmware/fdt (root) or /proc/device-tree
  DUMP/boot/header.bin    the first 4 KiB of the active boot partition (root)
  DUMP/boot/avb.json      its AVB footer: the partition's size, its properties and kernel command lines (root)
  DUMP/dtb/stock.dtb      the device trees of the stock boot image (root): what ABL picks the phone's from
  DUMP/bootloader/lk.img  MediaTek's stock LK (root)
  DUMP/firmware/          /vendor/firmware, the modem's and DSPs' images, the cameras' module files

Vendor firmware and the stock device trees are the maker's: keep DUMP to yourself.
"""
from __future__ import annotations

import datetime
import hashlib
import io
import json
import re
import shlex
import tarfile
from pathlib import Path

from . import __version__
from . import OcAvbLib as avb, OcBootImageLib as bootimg, OcDeviceTreeLib as fdt, OcSocLib as socs
from .OcAdbLib import Device, DeviceError

PRIVATE_KEYS = re.compile(r'serial|imei|meid|iccid|imsi|wifimac|wifi\.mac|btmac|bt\.mac|macaddr|bdaddr|cpuid|uuid|'
                          r'phone_number|msisdn|ro\.ril\.oem\.|persist\.radio\.device|'
                          r'device_name|devicename|hostname|bluetooth\.name|bt\.name|owner', re.I)
PRIVATE_WORDS = ('androidboot.serialno=', 'androidboot.cpuid=', 'androidboot.ap_serial=', 'androidboot.wifimacaddr=',
                 'androidboot.btmacaddr=', 'androidboot.imei', 'androidboot.uid=')
FIRMWARE_DIRS = ('/vendor/firmware', '/vendor/firmware_mnt/image', '/vendor/dsp', '/odm/firmware', '/odm/etc/firmware',
                 '/vendor/etc/firmware', '/vendor/lib64/camera', '/vendor/bt_firmware/image')
FILE_LIMIT = 256 << 20          # a single firmware file larger than this is listed, not pulled


def redact_props(props: dict[str, str]) -> tuple[dict[str, str], list[str]]:
    kept, removed = {}, []
    for key, value in props.items():
        if PRIVATE_KEYS.search(key):
            removed.append(key)
        else:
            kept[key] = value
    return kept, removed


def redact_cmdline(text: str) -> str:
    return ' '.join(w for w in text.split() if not w.startswith(PRIVATE_WORDS))


def tree_from_tar(blob: bytes) -> fdt.Node:
    entries = []
    with tarfile.open(fileobj=io.BytesIO(blob)) as archive:
        for member in archive.getmembers():
            if member.isdir():
                entries.append((member.name + '/', None))
            elif member.isfile():
                entries.append((member.name, archive.extractfile(member).read()))
    return fdt.from_files(entries)


class Dump:
    def __init__(self, device: Device, out: Path, say=print):
        self.device, self.out, self.say = device, out, say
        self.files: dict[str, str] = {}
        self.notes: list[str] = []

    def write(self, name: str, data: bytes | str):
        path = self.out / name
        path.parent.mkdir(parents=True, exist_ok=True)
        data = data.encode() if isinstance(data, str) else data
        path.write_bytes(data)
        self.files[name] = hashlib.sha256(data).hexdigest()

    def note(self, text: str):
        self.notes.append(text)
        self.say(f'  note: {text}')

    # --- the parts ---------------------------------------------------------------------------
    def properties(self) -> dict[str, str]:
        props, removed = redact_props(self.device.props())
        if not props:
            raise DeviceError('getprop gave nothing: is the phone in Android with USB debugging allowed?')
        self.write('props.json', json.dumps(props, indent=1, sort_keys=True))
        self.say(f'  {len(props)} properties ({len(removed)} private ones left out)')
        return props

    def proc(self, root: bool):
        for name in ('cpuinfo', 'meminfo', 'version'):
            text = self.device.shell(f'cat /proc/{name}')
            if text.strip() and 'denied' not in text:
                self.write(f'proc/{name}', text)
        cmdline = self.device.shell('cat /proc/cmdline')
        if root and ('denied' in cmdline or not cmdline.strip()):
            cmdline = self.device.su('cat /proc/cmdline')
        if cmdline.strip() and 'denied' not in cmdline:
            self.write('proc/cmdline', redact_cmdline(cmdline) + '\n')
        if root:
            iomem = self.device.su('cat /proc/iomem')
            if re.search(r'[0-9a-f]{8}-[0-9a-f]{8}', iomem):
                self.write('proc/iomem', iomem)

    def display(self):
        size = self.device.shell('wm size')
        density = self.device.shell('wm density')
        found = {}
        match = re.search(r'Physical size: (\d+)x(\d+)', size)
        if match:
            found['width'], found['height'] = int(match.group(1)), int(match.group(2))
        match = re.search(r'Physical density: (\d+)', density)
        if match:
            found['density'] = int(match.group(1))
        self.write('display.json', json.dumps(found, indent=1))

    def partitions(self, root: bool) -> dict[str, dict]:
        sizes = {}
        for line in self.device.shell('cat /proc/partitions').splitlines():
            parts = line.split()
            if len(parts) == 4 and parts[2].isdigit():
                sizes[parts[3]] = int(parts[2]) * 1024
        found = {}
        for where in ('/dev/block/by-name', '/dev/block/bootdevice/by-name'):
            listing = self.device.shell(f'ls -l {where}/')
            if root and ('denied' in listing or '->' not in listing):
                listing = self.device.su(f'ls -l {where}/')
            for line in listing.splitlines():
                match = re.search(r'\s(\S+) -> (\S+)$', line)
                if match:
                    block = match.group(2).rsplit('/', 1)[-1]
                    found[match.group(1)] = {'block': match.group(2), 'size': sizes.get(block)}
            if found:
                break
        if found:
            self.write('partitions.json', json.dumps(found, indent=1, sort_keys=True))
            self.say(f'  {len(found)} partitions')
        else:
            self.note('the partitions could not be listed (root reads them)')
        return found

    def device_tree(self, root: bool) -> fdt.Node | None:
        tree = None
        if root:
            blob = self.device.su_bytes('cat /sys/firmware/fdt', 120)
            if blob[:4] == b'\xd0\x0d\xfe\xed':
                tree = fdt.parse_dtb(blob)
                source = '/sys/firmware/fdt'
        if tree is None:
            blob = self.device.raw(['exec-out', 'tar -cf - -C /proc/device-tree .'], 300)
            if root and len(blob) < 1024:
                blob = self.device.su_bytes('tar -cf - -C /proc/device-tree .', 300)
            if len(blob) >= 1024:
                try:
                    tree = tree_from_tar(blob)
                    source = '/proc/device-tree'
                except (tarfile.TarError, OSError):
                    tree = None
        if tree is None:
            self.note('the device tree could not be read (root reads it)')
            return None
        removed = fdt.scrub(tree)
        self.write('dtb/android.dtb', fdt.to_dtb(tree))
        self.write('dtb/android.dts', fdt.to_dts(tree))
        self.say(f'  device tree from {source}' + (f' ({len(removed)} private values left out)' if removed else ''))
        return tree

    def boot_image(self, props: dict[str, str], partitions: dict):
        """The stock boot image's header (boot/header.bin) and device trees (dtb/stock.dtb): ABL picks the phone's
        tree from them and lays dtbo's overlays on it, so the boot image OpenCore makes carries them as they are. The
        maker's kernel is not kept."""
        slot = props.get('ro.boot.slot_suffix', '')
        blobs = {}
        for base in ('boot', 'vendor_boot'):
            name = base + slot if base + slot in partitions else base
            if name not in partitions:
                continue
            size = partitions[name].get('size') or 0
            if size > 256 << 20:
                self.note(f'{name} is {size >> 20} MiB: not read')
                continue
            self.say(f'  reading {name}' + (f' ({size >> 20} MiB)' if size else '') + ' with root, read only')
            blobs[base] = self.device.su_bytes(f'cat {partitions[name]["block"]}', 600)
            if size and len(blobs[base]) not in (0, size):
                self.note(f'{name}: {len(blobs[base])} bytes came back of {size}; read again with a better cable')
        boot = blobs.get('boot', b'')
        if boot[:8] != b'ANDROID!':
            self.note('the boot partition was not read: the device trees for ABL are the live one')
            return
        self.write('boot/header.bin', boot[:4096])
        try:
            footer = avb.read_footer(boot)
        except avb.AvbError as error:
            footer = None
            self.note(f'the boot partition\'s AVB footer was not read: {error}')
        if footer:
            # (a Pixel's bootloader reads the OS version from here, not from the header)
            self.write('boot/avb.json', json.dumps(footer, indent=1))
            self.say(f'  AVB footer: {len(footer["properties"])} properties, partition {footer["partition_size"] >> 20} MiB')
        dtbs = bootimg.stock_dtbs(boot, blobs.get('vendor_boot', b''))
        if dtbs:
            self.write('dtb/stock.dtb', dtbs)
            self.say(f'  stock device trees: {len(dtbs) >> 10} KiB, from the boot image')
        else:
            self.note('no device tree found in the boot image')

    def stock_lk(self, props: dict[str, str], partitions: dict):
        """MediaTek's stock bootloader, LK, into bootloader/ (the start of a port)."""
        slot = props.get('ro.boot.slot_suffix', '')
        mediatek = socs.vendor(props, []) == socs.MEDIATEK
        if not mediatek:
            return
        wanted = []
        for base in ('lk',):
            for name in (base + slot, base):
                if name in partitions and name not in wanted:
                    wanted.append(name)
                    break
        if not wanted:
            self.note('no lk partition by name: the stock bootloader was not read')
        for name in wanted:
            size = partitions[name].get('size') or 0
            if size > 64 << 20:
                self.note(f'{name} is {size >> 20} MiB: not read')
                continue
            blob = self.device.su_bytes(f'cat {partitions[name]["block"]}', 600)
            if blob:
                self.write(f'bootloader/{name}.img', blob)
                self.say(f'  stock LK: {name} ({len(blob) >> 10} KiB)')

    def firmware(self):
        """The firmware folders' files, streamed as a tar over adb a hundred files at a time (one adb pull each was
        minutes for a thousand); a file the tar did not bring is pulled on its own."""
        count = total = 0
        for directory in FIRMWARE_DIRS:
            listing = self.device.shell(f'find {directory} -type f -size -{FILE_LIMIT // 1024}k 2>/dev/null', 120)
            remotes = [line.strip() for line in listing.splitlines() if line.startswith('/')]
            for at in range(0, len(remotes), 100):
                batch = remotes[at:at + 100]
                got = self.firmware_tar(batch)
                for remote in batch:
                    local = self.out / 'firmware' / remote.lstrip('/')
                    if remote not in got and not self.device.pull(remote, local):
                        continue
                    data = got.get(remote) or local.read_bytes()
                    self.files[str(local.relative_to(self.out))] = hashlib.sha256(data).hexdigest()
                    count += 1
                    total += len(data)
        self.say(f'  firmware: {count} files, {total >> 20} MiB')

    def firmware_tar(self, remotes: list[str]) -> dict[str, bytes]:
        """REMOTES (absolute paths) read in one tar over adb and written under DUMP/firmware: {remote: its bytes}.
        Only regular files that were asked for are taken from the tar."""
        wanted = {r.lstrip('/'): r for r in remotes}
        blob = self.device.raw(['exec-out', 'tar -cf - -C / ' + ' '.join(shlex.quote(n) for n in wanted) +
                                ' 2>/dev/null'], 600)
        got = {}
        try:
            with tarfile.open(fileobj=io.BytesIO(blob)) as archive:
                for member in archive.getmembers():
                    name = member.name.lstrip('./')
                    if not member.isfile() or name not in wanted:
                        continue
                    data = archive.extractfile(member).read()
                    local = self.out / 'firmware' / name
                    local.parent.mkdir(parents=True, exist_ok=True)
                    local.write_bytes(data)
                    got[wanted[name]] = data
        except (tarfile.TarError, OSError, EOFError):
            pass                                    # (what came is kept; the rest is pulled one by one)
        return got

    # --- all of it ---------------------------------------------------------------------------
    def run(self, root: bool = False, firmware: bool = True) -> Path:
        if self.device.state() != 'android':
            raise DeviceError('A dump is read from the phone in Android with USB debugging on')
        if root and not self.device.has_root():
            self.note('root was asked for and is not there (or was refused on the phone): reading without it')
            root = False
        self.out.mkdir(parents=True, exist_ok=True)
        earlier = self.earlier_files()
        props = self.properties()
        self.proc(root)
        self.display()
        partitions = self.partitions(root)
        self.device_tree(root)
        if root:
            self.boot_image(props, partitions)
            self.stock_lk(props, partitions)
        if firmware:
            self.firmware()
        if not firmware:
            self.files.update({name: digest for name, digest in self.earlier_digests().items()
                               if name.startswith('firmware/') and (self.out / name).is_file()})
        manifest = {'tool': f'HackiOS OpenCore {__version__}', 'date': datetime.datetime.now().isoformat(timespec='seconds'),
                    'root': root, 'device': props.get('ro.product.device', ''), 'notes': self.notes,
                    'files': dict(sorted(self.files.items()))}
        (self.out / 'manifest.json').write_text(json.dumps(manifest, indent=1))
        # what an earlier dump wrote and this one did not (a boot image read with root then, not now) would be read as
        # this phone's: gone
        # (--no-firmware leaves the firmware an earlier dump pulled where it is)
        stale = [name for name in earlier if name not in self.files and (self.out / name).is_file()
                 and (firmware or not name.startswith('firmware/'))]
        for name in stale:
            (self.out / name).unlink()
        if stale:
            self.say(f'  {len(stale)} files of an earlier dump that this one did not make again were taken out')
        return self.out

    def earlier_digests(self) -> dict[str, str]:
        """The files the dump already in OUT wrote (its manifest's), each inside OUT, and their SHA-256."""
        try:
            listed = json.loads((self.out / 'manifest.json').read_text()).get('files', {})
        except (OSError, ValueError):
            return {}
        out = self.out.resolve()
        return {name: digest for name, digest in listed.items() if out in (out / name).resolve().parents}

    def earlier_files(self) -> list[str]:
        return list(self.earlier_digests())
