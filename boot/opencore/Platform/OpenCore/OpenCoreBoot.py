"""opencore pack, boot, run, log: the EFI folder as the one image `fastboot boot` takes, started from RAM.

  boot.img = Android boot image ( gzip( OpenDuet + payload ) + the phone's device trees )
  payload  = XNUP: the loader, the kernel, the RAM disk (or Darwin's root), the identity, and boot-args

fastboot boot puts it in RAM; ABL starts OpenDuet as it would start Linux, with the phone's device tree. OpenDuet maps
the free memory, puts the payload where the loader looks, gives it a small UEFI and starts it; the loader starts the
kernel. No Mu-Silicium, nothing per phone, nothing written to the phone: a restart brings Android back.
"""
from __future__ import annotations

import time
import zlib
from pathlib import Path

from Library import OcAvbLib, OcBootImageLib, OcBootLogoLib, OcDuetLib
from Library import OcConfigurationLib as C
from Library.OcAdbLib import HELP, Device

from .OpenCoreUi import Stop, say, yes


def size_text(n: int) -> str:
    """N bytes said as people read it: 512 bytes, 37 KiB, 96 MiB."""
    if n < 1024:
        return f'{n} bytes'
    if n < 1 << 20:
        return f'{n / 1024:.0f} KiB'
    return f'{n / (1 << 20):.1f} MiB'.replace('.0 MiB', ' MiB')


def _duet_lines(inner: bytes) -> list[str]:
    """OpenDuet's config block and the payload behind it, as describe says them."""
    (_, version, payload_at, base, room, fb, width, height, stride, bpp, uart,
     flags, epoch) = OcDuetLib.CONFIG.unpack_from(inner, OcDuetLib.CONFIG_AT)
    lines = [f'OpenDuet config v{version}: payload at +{payload_at:#x} to {base:#x} (room {size_text(room)}), '
             + (f'screen {width}x{height} stride {stride} at {fb:#x}' if fb else 'no screen given (no GOP: Booter > Loader > FramebufferBase and UEFI > Output)')
             + (f', UART {uart:#x}' if uart else ''),
             'clock: ' + (time.strftime('%Y-%m-%d %H:%M:%S UTC, when it was packed', time.gmtime(epoch)) if epoch
                          else 'none (GetTime unsupported)')]
    if payload_at:
        try:
            for name, data in OcBootImageLib.payload_entries(inner[payload_at:]):
                shown = data.rstrip(b'\0').decode(errors='replace') if name in ('cmdline', 'usb') else size_text(len(data))
                lines.append(f'  {name:12} {shown}')
        except OcBootImageLib.ImageError as error:
            lines.append(f'  payload: {error}')
    return lines


def describe(image: bytes) -> list[str]:
    """What a boot image holds, line by line: its header, OpenDuet's config and payload (or what the kernel is, for a
    stock image), the device trees, the AVB footer (opencore info boot.img)."""
    h = OcBootImageLib.header_of(image)
    lines = [f'header v{h["version"]}, page {h["page"]}, kernel {size_text(h["kernel_size"])}, '
             f'ramdisk {size_text(h["ramdisk_size"])}, {size_text(len(image))} in all',
             f'os_version {h["os_version"]:#x} ({OcBootImageLib.os_version_text(h["os_version"]) or "none"}), '
             f'cmdline "{h["cmdline"]}"']
    kernel = image[h['page']:h['page'] + h['kernel_size']]
    trees = b''
    inner = kernel
    if kernel[:2] == b'\x1f\x8b':
        inflate = zlib.decompressobj(31)
        try:
            inner = inflate.decompress(kernel)
            trees = inflate.unused_data
        except zlib.error as error:
            lines.append(f'the kernel does not inflate: {error}')
    if inner[OcDuetLib.CONFIG_AT:OcDuetLib.CONFIG_AT + 4] == b'ODCF':
        lines += _duet_lines(inner)
    elif inner[56:60] == b'ARMd':
        # (a stock image: Linux's arm64 Image, its trees after it when they are appended)
        lines.append('kernel: an arm64 Linux image, not OpenDuet (a stock boot image)')
        trees = trees or OcBootImageLib.stock_dtbs(image)
    elif kernel:
        lines.append('kernel: not OpenDuet, not an arm64 Linux image')
    else:
        lines.append('kernel: none (a header 3 or 4 image with its kernel elsewhere)')
    if h['version'] == 2:
        trees = OcBootImageLib.stock_dtbs(image)
    count = 0
    at = trees.find(OcBootImageLib.DTB_MAGIC)
    while 0 <= at < len(trees) - 8:
        count += 1
        at = trees.find(OcBootImageLib.DTB_MAGIC, at + int.from_bytes(trees[at + 4:at + 8], 'big'))
    lines.append(f'device trees: {count} ({size_text(len(trees))})' if count else
                 'device trees: none' + (' (vendor_boot\'s)' if h['version'] >= 3 else ''))
    try:
        footer = OcAvbLib.read_footer(image)
    except OcAvbLib.AvbError as error:
        return lines + [f'AVB footer: not readable ({error})']
    if footer:
        lines.append(f'AVB footer: partition {size_text(footer["partition_size"])}, image {size_text(footer["image_size"])}')
        lines += [f'  {k} = {v}' for k, v in footer['properties'].items()]
        lines += [f'  kernel cmdline: {c}' for c in footer['kernel_cmdline']]
    else:
        lines.append('AVB footer: none')
    return lines


def payload_of(efi: Path, extra_args: list[str] | None = None, with_loader: bool = True) -> bytes:
    """The XNUP payload of the EFI folder (without the loader when the resident loader already runs)."""
    errors, _ = C.validate(efi)
    if errors:
        raise Stop('The EFI folder is not ready:\n  ' + '\n  '.join(errors))
    config = C.load(efi)
    kernel = config['Kernel']
    entries = ([('loader.efi', (efi / config['Booter']['Loader']['Path']).read_bytes())] if with_loader else []) + \
        [('kernel', (efi / kernel['Path']).read_bytes())]
    ramdisk = C.ramdisk_of(efi, config)
    if ramdisk is not None:
        entries.append(('ramdisk', ramdisk.read_bytes()))
    if ramdisk is not None and ramdisk == efi / kernel['RootImage'] and (efi / kernel['Identity']).is_file():
        entries.append(('identity', (efi / kernel['Identity']).read_bytes()))
    if kernel['Resident']:
        # (the image the loader copies to its resident place: the root, md0, and the RAM disk md1 -- what was sent over
        # USB to a resident loader, here in the payload: a Darwin system on the phone's flash, its RAM part)
        entries.append(('resident', (efi / kernel['Resident']).read_bytes()))
    if kernel['BootLogo']:
        # (the picture iBoot shows, from the builder's own IPSW: the loader draws it and keeps the screen quiet)
        entries.append(('bootlogo', OcBootLogoLib.from_source(efi / kernel['BootLogo'])))
    given = C.boot_args(config)
    if config['Misc']['Debug']['ReturnAfter']:
        given.append(f'loader_return_after={config["Misc"]["Debug"]["ReturnAfter"]}')
    arguments = C.arguments(given + (extra_args or []), config['Misc']['Security']['AllowFlashWrite'])
    if ramdisk is not None and not any(a.startswith('rd=') for a in arguments):
        arguments.append('rd=md0')
    return OcBootImageLib.payload(entries, ' '.join(arguments))


def image_of(efi: Path, payload_blob: bytes, out: Path) -> Path:
    config = C.load(efi)
    uefi = config['UEFI']
    fb_base, output = config['Booter']['Loader']['FramebufferBase'], uefi['Output']
    fb = (fb_base, output['Width'], output['Height'], output['Stride'] or output['Width']) \
        if fb_base and output['Width'] and output['Height'] else None
    driver = efi / uefi['Driver']
    if uefi['Driver'] == C.DUET and (not driver.is_file() or driver.stat().st_mtime < OcDuetLib.newest_source()):
        # (OpenDuet made again when its sources are newer, as opencore build does: a pack after a change to it
        # otherwise sent the one built before)
        try:
            OcDuetLib.build(driver)
            say(f'  OpenDuet built again: {driver}')
        except OcDuetLib.DuetError as error:
            raise Stop(str(error))
    try:
        dtb = efi / uefi['DeviceTree']
        image = OcDuetLib.boot_image((efi / uefi['Driver']).read_bytes(), payload_blob,
                                     dtb.read_bytes() if dtb.is_file() else b'', fb,
                                     config['Booter']['Fastboot']['HeaderVersion'], uefi['PayloadBase'],
                                     config['Booter']['Fastboot']['OsVersion'], config['Booter']['Fastboot']['Cmdline'],
                                     config['Booter']['Fastboot']['PageSize'])
        avb = config['Booter']['Fastboot']['Avb']
        if avb['Footer']:
            image = OcAvbLib.hash_footer(image, avb['PartitionSize'], avb['Properties'], avb['KernelCmdline'])
    except (OcDuetLib.DuetError, OcAvbLib.AvbError, OcBootImageLib.ImageError) as error:
        raise Stop(str(error))
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(image)
    return out


def pack(efi: Path, out: Path, extra_args: list[str] | None = None) -> Path:
    """The one image fastboot boot takes: the loader starts the kernel from it, once."""
    return image_of(efi, payload_of(efi, extra_args), out)


def pack_resident(efi: Path, out: Path) -> Path:
    """The loader alone, told to stay and take commands over USB (fastboot protocol): kernels are then sent to it and
    their logs fetched back, as HackiOS's tools/bench does."""
    payload_of(efi)                                     # (the folder validated first, as for a boot)
    loader = (efi / C.load(efi)['Booter']['Loader']['Path']).read_bytes()
    return image_of(efi, OcBootImageLib.payload([('loader.efi', loader)], usb=True), out)


def logs_of(efi: Path) -> Path:
    return efi / C.load(efi)['Misc']['Debug']['Logs']


# --- the phone -------------------------------------------------------------------------------
def to_bootloader(device: Device, product: str):
    """The phone into its own bootloader (from Android if it is there), and only if it is this EFI's phone, unlocked."""
    state = device.state()
    if state == 'android':
        say('  restarting the phone into its bootloader')
        device.run('adb', ['reboot', 'bootloader'])
        # (a POCO X5 Pro took over a minute to show up in fastboot on a Mac)
        for _ in range(60):
            if device.state() == 'fastboot':
                break
            time.sleep(2)
        state = device.state()
    if state != 'fastboot':
        raise Stop(HELP.get(state, f'the phone is {state}, not in its bootloader'))
    said = device.getvar('product')
    names = [n.strip() for n in product.split(',') if n.strip()]
    if said not in names:
        raise Stop(f'This phone says it is "{said}", the EFI is for "{product}": nothing was started. If it is the same '
                   f'phone under its bootloader\'s own name, add it: Booter > Fastboot > Product "{product},{said}"')
    unlocked = device.getvar('unlocked').lower()
    if unlocked in ('no', 'false', '0'):
        raise Stop('The bootloader is locked: fastboot boot needs it unlocked')
    if not unlocked:
        say('  the bootloader does not say whether it is unlocked; trying')


def fits(device: Device, image: Path):
    """Stop before sending an image larger than the bootloader takes in one go (fastboot boot does not split it)."""
    said = device.getvar('max-download-size')
    try:
        limit = int(said, 0)
    except ValueError:
        return
    if limit and image.stat().st_size > limit:
        raise Stop(f'{image.name} is {image.stat().st_size >> 20} MiB; this bootloader takes {limit >> 20} MiB at most. '
                   'Booter > Fastboot > Avb > PartitionSize 0 makes the image no larger than it needs to be')


def fastboot(device: Device, args: list[str], timeout: int = 60, what: str = '') -> str:
    status, text = device.run('fastboot', args, timeout)
    if status or 'FAILED' in text:
        raise Stop(f'{what or "fastboot " + args[0]} failed:\n{text.strip()[-500:]}')
    return text


def boot(device: Device, efi: Path, ask, secs: int | None = None) -> int:
    """SECS: the kernel comes back to the loader after that many seconds, and the loader keeps both logs in the phone's
    logdump partition before it resets (opencore log reads them from Android)."""
    config = C.load(efi)
    extra = [f'loader_return_after={secs}', f'epoch={int(time.time())}'] if secs else []
    image = pack(efi, efi.parent / 'boot.img', extra)
    say(f'  {image} ({image.stat().st_size >> 20} MiB)')
    product = config['Booter']['Fastboot']['Product']
    if not yes(ask, f'Boot it on the {product} now, from RAM?'):
        say('Nothing was started.')
        return 0
    to_bootloader(device, product)
    fits(device, image)
    fastboot(device, ['boot', str(image)], 120, 'fastboot boot')
    say('Sent. The phone runs from RAM: the loader\'s frame, then the kernel\'s log. A reboot brings Android back.')
    if secs:
        say(f'In about {secs} s the kernel comes back, the log goes to the logdump partition and the phone restarts; '
            'in Android, "opencore log" brings it here.')
    return 0


def wait_for_loader(device: Device, why: str):
    for _ in range(45):
        if device.state() == 'loader':
            return
        time.sleep(2)
    raise Stop(why)


def run_resident(device: Device, efi: Path, secs: int, log: Path) -> tuple[str, bool]:
    """The kernel through the resident loader for SECS, its log into LOG: (the loader's result, whether a log came)."""
    config = C.load(efi)
    resident = pack_resident(efi, log.parent / 'resident.img')
    payload = log.parent / 'run.payload'
    payload.write_bytes(payload_of(efi, [f'loader_return_after={secs}', f'epoch={int(time.time())}'], with_loader=False))
    to_bootloader(device, config['Booter']['Fastboot']['Product'])
    say('  starting the loader')
    fits(device, resident)
    fastboot(device, ['boot', str(resident)], 120, 'fastboot boot')
    wait_for_loader(device, 'The loader did not come up on USB: this UEFI may not give it a USB device (--via logdump, '
                            'root in Android). Hold power 15 s for Android.')
    said = device.getvar('board')
    name = config['PlatformInfo']['Phone']['Codename']
    if said and said != name:
        say(f'  warning: the loader took the phone for "{said}", not "{name}"')
    fits(device, payload)                               # (the loader's own limit, now)
    fastboot(device, ['stage', str(payload)], 300, 'sending the kernel')
    fastboot(device, ['oem', 'run'], 30, 'starting the kernel')
    say(f'  the kernel runs; it comes back in {secs} s')
    deadline, result = time.time() + secs + 120, ''
    while time.time() < deadline:
        result = device.getvar('result', 15)
        if result and 'running' not in result:
            break
        time.sleep(3)
    fetched = False
    try:
        fastboot(device, ['oem', 'log'], 30)
        fastboot(device, ['get_staged', str(log)], 120)
        log.write_bytes(log.read_bytes().replace(b'\0', b''))
        fetched = log.is_file() and log.stat().st_size > 0
    except Stop:
        pass
    device.run('fastboot', ['reboot'], 20)
    return result, fetched


def run(device: Device, efi: Path, ask, secs: int = 60) -> int:
    """The kernel run through the resident loader, and its log brought back: what the screen showed, as text."""
    product = C.load(efi)['Booter']['Fastboot']['Product']
    if not yes(ask, f'Run the kernel on the {product} for {secs} s from RAM and bring its log back?'):
        say('Nothing was started.')
        return 0
    logs = logs_of(efi)
    logs.mkdir(parents=True, exist_ok=True)
    log = logs / time.strftime('run-%Y%m%d-%H%M%S.log')
    result, fetched = run_resident(device, efi, secs, log)
    say(f'  result: {result or "no answer (the kernel hung, or the phone reset)"}')
    if not fetched:
        say('  no log came back')
        return 1
    lines = log.read_text(errors='replace').splitlines()
    say(f'  log: {log} ({len(lines)} lines); its end:\n')
    for line in lines[-25:]:
        say('    ' + line)
    say('\nThe phone was sent back to Android.')
    return 0


# --- logdump ---------------------------------------------------------------------------------
def fetch_logdump(device: Device) -> str:
    """The loader's and the kernel's log of the last run, as the loader kept them in the logdump partition. Read with
    root, read only."""
    blob = b''
    for where in ('/dev/block/by-name/logdump', '/dev/block/bootdevice/by-name/logdump'):
        blob = device.su_bytes(f'cat {where}', 300)
        if blob:
            break
    if not blob:
        raise Stop('The partition logdump could not be read: no root given, or no such partition')
    text = blob.split(b'\0\0\0\0', 1)[0].replace(b'\0', b'').decode('utf-8', 'replace')
    if not text.strip():
        raise Stop('logdump is empty: no run has kept its log there yet (opencore boot EFI --secs 60)')
    return text


def keep_log(text: str, out: Path, stem: str = 'logdump') -> Path:
    """TEXT kept in OUT as STEM-date-time.log; a second log in the same second gets -2, -3, ..."""
    out.mkdir(parents=True, exist_ok=True)
    base = time.strftime(f'{stem}-%Y%m%d-%H%M%S')
    log, n = out / f'{base}.log', 2
    while log.exists():
        log, n = out / f'{base}-{n}.log', n + 1
    log.write_text(text)
    return log


def read_log(device: Device, out: Path, ask) -> int:
    if device.state() != 'android':
        raise Stop(HELP.get(device.state(), 'The log is read from the phone in Android'))
    if not yes(ask, 'Read the logdump partition with root (read only; the phone may ask to allow it)?'):
        say('Nothing was read.')
        return 0
    text = fetch_logdump(device)
    log = keep_log(text, out)
    lines = text.splitlines()
    say(f'  {log} ({len(lines)} lines); its end:\n')
    for line in lines[-30:]:
        say('    ' + line)
    return 0
