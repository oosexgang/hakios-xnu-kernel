"""opencore: the phone's EFI folder for HackiOS, from the phone itself.

  opencore                          the whole of it, asking at each step: find the phone, dump it, read the dump,
                                    build the EFI folder, check it, boot it
  opencore doctor                   what this computer has (Python, adb, fastboot, dtc) and how to get what it lacks
  opencore devices                  the phones HackiOS has a port for
  opencore dump [--root]            read the phone over adb into out/NAME/dump (read-only on the phone)
  opencore info DUMP                what the dump says: chip, memory, screen, boot, and what is missing
  opencore info EFI                 the EFI folder in a few lines: the phone, the boot, the payload's parts
  opencore info boot.img            what an image holds: header, OpenDuet's config, payload, device trees, AVB footer
  opencore build DUMP               the EFI folder (out/NAME/EFI) and its OC/config.plist
  opencore configure EFI            apply presets (--profile bringup|smp|arcturus|save, --hz, --picker, --save-data)
  opencore init-device NAME         scaffold SETUP/device/<vendor>/<NAME>/ for any Snapdragon phone (--soc sm8550)
  opencore validate EFI             the folder held to its config.plist (Utilities/ocvalidate)
  opencore pack EFI [-o boot.img]   the image fastboot boot takes
  opencore boot EFI [--secs N]      pack it and boot it from RAM (asks first; nothing is written to the phone);
                                    --secs: the kernel comes back after N s and its log is kept in logdump
  opencore run EFI [--secs N]       run the kernel through the resident loader for N s and bring its log back
  opencore log [out/NAME]           the logdump log, read from Android (root, read only)
  opencore root EFI                 the RAM disk made again (after OC/Tools/startup.sh or Misc > Boot changed)
  opencore shell EFI                a terminal here for the phone: its commands (ls, cd, cat, ps, ...) run on the
                                    phone's screen, their output comes back here
  opencore exec EFI CMD...          the same for commands given at once
  opencore qemu EFI                 the EFI's kernel and RAM disk in QEMU, its shell live on this terminal
  opencore qemu EFI --duet          the phone's own boot in QEMU: OpenDuet as ABL starts it, the loader, the kernel

Options of build: --hakios DIR (a HackiOS kernel checkout: its built kernel and loader, its board tool), --kernel FILE,
--loader FILE, --dtb FILE (the device trees for ABL), --root-image FILE, --identity FILE,
--arg ARG (a boot argument, again for more), --add-board (a phone HackiOS does not know: its package into the
HackiOS checkout, the kernel and loader built with it). Docs/Install.md walks through it.
"""
from __future__ import annotations

import argparse
import json
import shutil
import sys
from pathlib import Path

from Library import __version__, OcBootImageLib, OcDuetLib, OcHakiosLib, OcProfileLib, OcRamDiskLib
from Library import OcConfigurationLib as C
from Library.OcAdbLib import HELP, Device, DeviceError, find_tool
from Library.OcDumpLib import Dump
from Library.OcHakiosLib import find, newer_bash, python312

from . import OpenCoreBoot, OpenCoreSetup, OpenCoreShell
from .OpenCoreBuild import BuildError, build, teach_hakios
from .OpenCoreUi import Stop, say, step, yes

HERE = Path(__file__).resolve().parents[2]


def doctor() -> int:
    step(f'HackiOS OpenCore {__version__}')
    bad = 0
    say(f'  ok      Python {sys.version.split()[0]}')
    hints = {'adb': 'platform-tools: brew install --cask android-platform-tools / sudo apt install adb fastboot / '
                    'winget install Google.PlatformTools',
             'fastboot': 'the same platform-tools',
             'dtc': 'only for a readable phone.dts with a HackiOS checkout: brew install dtc / sudo apt install '
                    'device-tree-compiler'}
    for tool in ('adb', 'fastboot', 'dtc'):
        found = find_tool(tool)
        hard = tool != 'dtc'
        bad += 0 if found or not hard else 1
        say(f'  {"ok     " if found else "MISSING" if hard else "-      "} {tool:9} {found or hints[tool]}')
    try:
        OcDuetLib.tools()
        say('  ok      LLVM      clang, ld.lld, llvm-objcopy (OpenDuet is built with them)')
    except OcDuetLib.DuetError as error:
        bad += 1
        say(f'  MISSING LLVM      {error}')
    python = python312()
    say(f'  {"ok     " if python else "-      "} {"python3":9} {python or "for the RAM disk and HackiOS tools: brew install python@3.12 / sudo apt install python3"}')
    qemu = find_tool('qemu-system-aarch64') or shutil.which('qemu-system-aarch64')
    say(f'  {"ok     " if qemu else "-      "} {"qemu":9} {qemu or "only for opencore qemu: brew install qemu / sudo apt install qemu-system-arm"}')
    bash = newer_bash()
    hint = 'only for opencore qemu (the HackiOS script it runs): brew install bash'
    say(f'  {"ok     " if bash else "-      "} {"bash 4+":9} {bash or hint}')
    hakios = find(None)
    say(f'  {"ok     " if hakios else "-      "} HackiOS    {hakios or "no kernel checkout found (--hakios DIR)"}')
    if hakios:
        built = OcHakiosLib.parts(hakios, '')
        for part, how in (('loader', 'boot/loader/build.sh'), ('kernel', 'makedefs/build.sh')):
            say(f'  {"ok     " if part in built else "MISSING"}   {part:7} {built.get(part) or "not built: " + how}')
            bad += 0 if part in built else 1
    return 1 if bad else 0


def devices() -> int:
    step('Phones with a HackiOS port')
    for name, entry in OcProfileLib.DEVICES.items():
        if name.startswith('_'):
            continue
        seen = ', '.join(OcProfileLib.BUILDS.get(b, b) for b in entry.get('darwin', {}).get('seen', []))
        system = entry.get('apple', {}).get('system', 'iOS')
        say(f'  {name:9} {entry["soc"]:8} {entry["title"]:22} {system} {seen + " seen" if seen else "not seen yet"}')
    say('  Any other Snapdragon phone: plug it in and run opencore; OpenDuet boots it, nothing per phone is needed.')
    say('  A MediaTek phone: it is dumped and its port drafted; HackiOS does not boot MediaTek chips yet.')
    return 0


def efi_summary(efi: Path) -> list[str]:
    """An EFI folder in a few lines: the phone, how it is booted, what goes into the payload, whether it is ready."""
    config = C.load(efi)
    phone, fastboot, uefi = config['PlatformInfo']['Phone'], config['Booter']['Fastboot'], config['UEFI']
    lines = [f'{phone["Maker"]} {phone["MarketName"] or phone["Model"]} ({phone["Codename"]}), {phone["SoC"]} '
             f'{phone["SoCName"]}'.strip(),
             f'fastboot product {fastboot["Product"]}, header v{fastboot["HeaderVersion"]}, page {fastboot["PageSize"]}, '
             f'os_version {OcBootImageLib.os_version_text(fastboot["OsVersion"]) or "none"}'
             + (f', AVB footer ({len(fastboot["Avb"]["Properties"])} properties)' if fastboot['Avb']['Footer'] else ''),
             f'payload at {uefi["PayloadBase"]:#x}; screen ' + (f'{uefi["Output"]["Width"]}x{uefi["Output"]["Height"]} at '
                                                                f'{config["Booter"]["Loader"]["FramebufferBase"]:#x}'
                                                                if config['Booter']['Loader']['FramebufferBase'] else 'none'),
             'boot-args: ' + ' '.join(C.boot_args(config))]
    for what, path in (('loader', config['Booter']['Loader']['Path']), ('kernel', config['Kernel']['Path']),
                       ('RAM disk', config['Kernel']['RamDisk']), ('OpenDuet', uefi['Driver']),
                       ('device trees', uefi['DeviceTree'])):
        found = efi / path
        lines.append(f'  {what:13} ' + (f'{OpenCoreBoot.size_text(found.stat().st_size):10} {path}' if found.is_file()
                                         else f'{"missing":10} {path}'))
    errors, warnings = C.validate(efi)
    lines.append('ready to boot' if not errors else f'not ready: {len(errors)} error(s)'
                 + (f', {len(warnings)} warning(s)' if warnings else '') + ' (opencore validate EFI)')
    return lines


def stock_image_text(p: dict) -> str:
    """What the phone's own boot image says: its header, page, OS version and AVB footer."""
    boot = p['boot']
    if boot.get('header_version') is None and not boot.get('avb'):
        return 'not read (dump --root, or the stock boot.img at DUMP/boot/boot.img)'
    parts = []
    if boot.get('header_version') is not None:
        parts.append(f'header v{boot["header_version"]}' + (f', page {boot["page"]}' if boot.get('page') else ''))
    version = OcBootImageLib.os_version_text(boot.get('os_version') or 0)
    parts.append(f'os_version {version}' if version else 'no os_version')
    avb = boot.get('avb')
    if avb:
        said = avb['properties'].get('com.android.build.boot.os_version')
        parts.append(f'AVB footer ({len(avb["properties"])} properties' + (f', OS {said}' if said else '') + ')')
    return ', '.join(parts)


def show(p: dict, efi: Path | None = None):
    step(f'{p["maker"]} {p["marketname"] or p["model"]} ({p["codename"]})')
    rows = [('Chip', f'{p["soc"] or "?"} {p["soc_name"]}'.strip() + f'  ({p["soc_from"]})'),
            ('Android', f'{p["android"]} (first API {p["first_api"]})'),
            ('Bootloader', {True: 'unlocked', False: 'LOCKED', None: 'unknown'}[p['boot']['unlocked']] +
             (f' (the bootloader says {p["boot"]["verified_boot"]}; Android\'s properties say '
              f'{p["boot"]["android_says"]}: rewritten by the ROM)' if p['boot'].get('android_says') else '') +
             (' (Android\'s properties; fastboot getvar unlocked decides)'
              if p['boot']['unlocked'] is False and not p['boot'].get('unlocked_from') else '') +
             (f', slot {p["boot"]["slot"]}' if p['boot']['slot'] else '') +
             (f', boot header v{p["boot"]["header_version"]}' if p['boot'].get('header_version') is not None else '')),
            ('Cores', f'{p["cpus"].get("cores", "?")}' + (f', small mask {p["cpus"]["small_cores"]:#x}'
                                                         if 'small_cores' in p['cpus'] else '')),
            ('Memory', f'{p["memory"]["total"] / (1 << 30):.1f} GiB' if 'total' in p['memory'] else '?'),
            ('Screen', ' '.join(filter(None, [
                f'{p["display"]["width"]}x{p["display"]["height"]}' if 'width' in p['display'] else '',
                f'panel {p["display"]["panel"]}' if 'panel' in p['display'] else '',
                f'framebuffer {p["display"]["framebuffer"]:#x}' if 'framebuffer' in p['display'] else ''])) or '?'),
            ('Boot', 'OpenDuet, with ' + ('the stock boot image\'s device trees' if p['files'].get('stock_dtb')
                                         else 'the live device tree (dump --root for the stock ones)')),
            ('Boot image', stock_image_text(p)),
            ('Darwin', f'{p["apple"].get("system", "iOS")} with the files of the {p["apple"]["name"]} '
                       f'({p["apple"]["model"]}), build 24B119')]
    for key, value in rows:
        say(f'  {key:11} {value}')
    step('Checklist')
    for state, what, how in OcProfileLib.checklist(p, efi):
        say(f'  {state:8} {what}' + (f'\n           -> {how}' if how else ''))


def show_validation(efi: Path) -> bool:
    errors, warnings = C.validate(efi)
    for line in errors:
        say(f'  ERROR   {line}')
    for line in warnings:
        say(f'  warning {line}')
    if not errors:
        say('  ok      ready to boot' + (' (with the warnings above)' if warnings else ''))
    return not errors


def product_names(config: Path) -> list[str]:
    """The names Booter > Fastboot > Product gives the phone, in a config.plist (none when it cannot be read)."""
    try:
        product = C.read(config).get('Booter', {}).get('Fastboot', {}).get('Product', '')
    except C.ConfigError:
        return []
    return [n.strip() for n in product.split(',') if n.strip()] if isinstance(product, str) else []


def reuse_dump(dump: Path, ask) -> bool:
    """A dump of this phone already there: used again when asked (reading the phone again takes minutes)."""
    try:
        manifest = json.loads((dump / 'manifest.json').read_text())
    except (OSError, ValueError):
        return False
    made = manifest.get('date', '?').replace('T', ' ')
    how = 'with root' if manifest.get('root') else 'without root'
    if yes(ask, f'A dump of this phone from {made} ({how}) is here. Use it, rather than read the phone again?'):
        say(f'  using {dump}')
        return True
    return False


def wizard(a, device: Device, ask) -> int:
    out_root = (a.out or HERE / 'out').resolve()
    step('Phone')
    state = device.state()
    if state != 'android':
        existing = sorted(out_root.glob('*/EFI/' + C.CONFIG))
        if state == 'fastboot' and existing:
            product = device.getvar('product')
            match = next((c for c in existing if c.parents[2].name == product or product in product_names(c)), None)
            if match and yes(ask, f'An EFI for {product} is here. Boot it?'):
                return OpenCoreBoot.boot(device, match.parents[1], ask)
        raise Stop(HELP.get(state, f'the phone is {state}') +
                   ('' if state == 'absent' else '\nA dump is made with the phone in Android.'))
    props = device.props()
    name = OcProfileLib.slug(props.get('ro.product.vendor.device') or props.get('ro.product.device', ''))
    say(f'  {props.get("ro.product.manufacturer", "")} {props.get("ro.product.model", "")} ({name}), '
        f'Android {props.get("ro.build.version.release", "?")}')
    out = out_root / name
    if not reuse_dump(out / 'dump', ask):
        # (asked before su is tried: trying it is what makes Magisk ask on the phone)
        root = a.root or yes(ask, 'Use root, if the phone has it, to read the live device tree, the partitions and the '
                                  'stock boot image (its device trees and AVB footer; read only)?')
        step(f'Dump into {out / "dump"}')
        Dump(device, out / 'dump', say).run(root=root, firmware=not a.no_firmware)
    p = OcProfileLib.profile(out / 'dump')
    if p.get('vendor') not in OcProfileLib.socs.RECOGNISED:
        show(p)
        raise Stop(f'This phone has a {p.get("vendor") or "unknown"} chip: HackiOS runs on Qualcomm Snapdragon phones, '
                   'and OpenCore drafts MediaTek ones; this one it cannot.')
    step('EFI folder')
    efi = build(out / 'dump', out, a.hakios, a.kernel, a.loader, a.dtb, a.root_image, a.identity, a.arg, say,
                a.resident)
    offer_board(efi, a, p['codename'], ask)
    show(OcProfileLib.profile(out / 'dump'), efi)
    step('Validate')
    if show_validation(efi):
        return OpenCoreBoot.boot(device, efi, ask)
    say(f'\nThe EFI folder is at {efi}; what it lacks is above and in {out / "REPORT.md"}.')
    return 0


def offer_board(efi: Path, a, name: str, ask, asked: bool = False) -> bool:
    """When the built kernel or loader does not know this phone: its package into the HackiOS checkout, both built
    again (asked first, or --add-board)."""
    hakios = find(a.hakios)
    unknown = any('does not name the board' in w for w in C.validate(efi)[1])
    if not unknown or hakios is None:
        return False
    if not (asked or a.add_board or yes(ask, f'HackiOS\'s kernel and loader do not know the {name} yet. Add its package to '
                                            f'{hakios} and build them with it (a few minutes)?')):
        say('  the kernel and loader were left as they are: the phone would not be known')
        return False
    step(f'The {name} brought into HackiOS')
    return teach_hakios(efi, hakios, say)


COMMANDS = ('all', 'doctor', 'devices', 'dump', 'info', 'build', 'configure', 'setup', 'init-device',
            'validate', 'pack', 'boot', 'run', 'log', 'root', 'shell', 'exec', 'qemu')


def parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(prog='opencore', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--version', action='version', version=f'HackiOS OpenCore {__version__}')
    ap.add_argument('-s', '--serial', help='the phone, when more than one is plugged in')
    ap.add_argument('command', nargs='?', default='all', choices=COMMANDS)
    ap.add_argument('path', nargs='?', type=Path, help='DUMP or EFI, as the command says')
    ap.add_argument('commands', nargs='*', help='exec: the commands, each one argument ("ls /")')
    ap.add_argument('--via', choices=('logdump', 'usb'), default='logdump',
                    help='shell, exec: how the output comes back (logdump: root in Android; usb: the resident loader)')
    ap.add_argument('--type', dest='typed', help='qemu: type these commands (; between them) instead of a live shell')
    ap.add_argument('--screenshot', type=Path, help='qemu: the screen as a PNG when it is done')
    ap.add_argument('--until', help='qemu: stop once the log shows this text (with --screenshot: the screen then)')
    ap.add_argument('--no-picker', action='store_true', help='qemu: straight past the boot picker')
    ap.add_argument('--duet', action='store_true', help='qemu: the phone\'s own boot, OpenDuet and all, on the serial port')
    ap.add_argument('-o', '--out', type=Path)
    ap.add_argument('--root', action='store_true', help='dump: read with root as well (read only)')
    ap.add_argument('--no-firmware', action='store_true', help='dump: leave the firmware out')
    ap.add_argument('--hakios', type=Path)
    ap.add_argument('--kernel', type=Path)
    ap.add_argument('--loader', type=Path)
    ap.add_argument('--dtb', type=Path, help='build: the device trees ABL is given (default: the dump\'s)')
    ap.add_argument('--root-image', type=Path)
    ap.add_argument('--identity', type=Path)
    ap.add_argument('--resident', type=Path, help='build: an image the loader puts at its resident place as the root '
                    '(md0), the RAM disk then md1: the RAM part of a Darwin boot whose system is on the phone (flashboot.apfs)')
    ap.add_argument('--defconfig', help='build: merge kernel boot-args from SETUP/configs/NAME_defconfig')
    ap.add_argument('--device', help='build: synthesize EFI from SETUP/device/*/<NAME>/product.json when no ADB dump exists')
    ap.add_argument('--arg', action='append')
    ap.add_argument('--add-board', action='store_true', help='build: a phone HackiOS does not know yet: its package '
                    'into the HackiOS checkout, the kernel and loader built again with it')
    ap.add_argument('--json', action='store_true', help='info: the profile as JSON; validate: the errors and warnings '
                    'as JSON')
    ap.add_argument('--secs', type=int, help='run, boot: seconds the kernel runs before it comes back to the loader (run: 60); '
                    'qemu --duet --until: seconds to wait for the text (300)')
    ap.add_argument('--profile', choices=tuple(OpenCoreSetup.PRESET_ARGS),
                    help='configure: apply a named boot preset (bringup, smp, arcturus, save)')
    ap.add_argument('--hz', type=int, choices=(60, 120), help='configure: panel refresh rate (60 or 120)')
    ap.add_argument('--cpus', type=int, help='configure/init-device: CPU core count (1..16)')
    ap.add_argument('--scale', type=int, choices=(1, 2), help='configure: console font scale (1 or 2)')
    ap.add_argument('--picker', dest='picker', action='store_true', default=None, help='configure: show boot picker')
    ap.add_argument('--hide-picker', dest='picker', action='store_false', help='configure: hide boot picker')
    ap.add_argument('--timeout', type=int, help='configure: OpenCore boot picker timeout seconds')
    ap.add_argument('--save-data', dest='save_data', action='store_true', default=None,
                    help='configure: enable persistent /private/var + AllowFlashWrite')
    ap.add_argument('--no-save-data', dest='save_data', action='store_false',
                    help='configure: keep /private/var in RAM (AllowFlashWrite=False)')
    ap.add_argument('--drop-arg', action='append', help='configure: remove boot-arg key')
    ap.add_argument('--soc', help='init-device: Qualcomm SoC identifier (e.g. sm8550, sm7325)')
    ap.add_argument('--vendor', default='qcom', help='init-device: device vendor folder (default: qcom)')
    ap.add_argument('--title', help='init-device: human-readable device name')
    ap.add_argument('--width', type=int, default=1080, help='init-device: screen width (default: 1080)')
    ap.add_argument('--height', type=int, default=2400, help='init-device: screen height (default: 2400)')
    ap.add_argument('--framebuffer', default='', help='init-device: splash framebuffer hex address')
    return ap


def located(path: Path | None) -> Path | None:
    """PATH as given, from where opencore was run; a relative one not there but in OpenCore's own folder (out/NAME/...,
    as HackiOS's tools/opencore.sh gives it) is taken from there."""
    if path is None or path.is_absolute() or path.exists() or not (HERE / path).exists():
        return path
    return HERE / path


def need(path: Path | None, what: str) -> Path:
    if path is None or not path.exists():
        raise Stop(f'which {what}? opencore {"build" if what == "dump" else "validate"} PATH ("opencore --help")')
    return path.resolve()


def main(argv=None, device: Device | None = None, ask=input) -> int:
    a = parser().parse_args(argv)
    a.path = located(a.path)
    if a.path and a.path.is_file() and a.path.name == 'config.plist' and a.path.parent.name == 'OC':
        a.path = a.path.parents[1]                  # (EFI/OC/config.plist given: its EFI folder)
    device = device or Device(a.serial)
    try:
        if a.command == 'all':
            return wizard(a, device, ask)
        if a.command == 'doctor':
            return doctor()
        if a.command == 'devices':
            return devices()
        if a.command == 'dump':
            props = device.props() if device.state() == 'android' else {}
            name = OcProfileLib.slug(props.get('ro.product.vendor.device') or props.get('ro.product.device', '')) or 'phone'
            out = a.out or HERE / 'out' / name / 'dump'
            step(f'Dump into {out}')
            Dump(device, out, say).run(root=a.root, firmware=not a.no_firmware)
            show(OcProfileLib.profile(out))
            return 0
        if a.command == 'info' and a.path and a.path.is_file():
            for line in OpenCoreBoot.describe(a.path.read_bytes()):
                say(line)
            return 0
        if a.command == 'info' and a.path and (a.path / C.CONFIG).is_file():
            for line in efi_summary(a.path):
                say(line)
            return 0
        if a.command == 'info':
            p = OcProfileLib.profile(need(a.path, 'dump'))
            if a.json:
                print(json.dumps(p, indent=1, default=str))
            else:
                show(p)
            return 0
        if a.command == 'build':
            if a.device and a.path is None:
                p = OcProfileLib.profile_from_product(a.device, a.hakios)
                out = a.out or HERE / 'out' / p['codename']
                step(f'EFI folder in {out / "EFI"}')
                efi = build(None, out, a.hakios, a.kernel, a.loader, a.dtb, a.root_image, a.identity, a.arg, say,
                            a.resident, a.defconfig, profile_data=p)
                if a.add_board:
                    offer_board(efi, a, p['codename'], ask, asked=True)
                show(p, efi)
            else:
                dump = need(a.path, 'dump')
                out = a.out or dump.parent
                step(f'EFI folder in {out / "EFI"}')
                efi = build(dump, out, a.hakios, a.kernel, a.loader, a.dtb, a.root_image, a.identity, a.arg, say,
                            a.resident, a.defconfig)
                if a.add_board:
                    offer_board(efi, a, OcProfileLib.profile(dump)['codename'], ask, asked=True)
                show(OcProfileLib.profile(dump), efi)
            step('Validate')
            show_validation(efi)
            return 0
        if a.command in ('configure', 'setup'):
            efi = need(a.path, 'EFI folder')
            picker_val = False if a.no_picker else a.picker
            OpenCoreSetup.configure_efi(
                efi,
                profile=a.profile,
                hz=a.hz,
                cpus=a.cpus,
                scale=a.scale,
                picker=picker_val,
                timeout=a.timeout,
                save_data=a.save_data,
                add_args=a.arg,
                drop_args=a.drop_arg,
                hakios=a.hakios,
                ask=ask,
            )
            return 0
        if a.command == 'init-device':
            codename = str(a.path or a.device or '')
            if not codename or not a.soc:
                raise Stop('usage: opencore init-device CODENAME --soc sm8550 [--vendor xiaomi] [--title "Xiaomi 13"]')
            dev_dir = OpenCoreSetup.init_device(
                codename,
                soc=a.soc,
                vendor=a.vendor,
                title=a.title,
                width=a.width,
                height=a.height,
                framebuffer=a.framebuffer,
                cpus=a.cpus or 8,
                defconfig=a.defconfig or 'qcom_generic',
                hakios=a.hakios,
            )
            say(f'device scaffolded: {dev_dir}')
            return 0
        if a.command == 'validate' and a.json:
            errors, warnings = C.validate(need(a.path, 'EFI folder'))
            print(json.dumps({'ready': not errors, 'errors': errors, 'warnings': warnings}, indent=1))
            return 1 if errors else 0
        if a.command == 'validate':
            step('Validate')
            return 0 if show_validation(need(a.path, 'EFI folder')) else 1
        if a.command == 'pack':
            efi = need(a.path, 'EFI folder')
            image = OpenCoreBoot.pack(efi, a.out or efi.parent / 'boot.img', a.arg)
            say(f'{image}: {OpenCoreBoot.size_text(image.stat().st_size)}')
            for line in OpenCoreBoot.describe(image.read_bytes())[:2]:
                say(f'  {line}')
            return 0
        if a.command == 'boot':
            return OpenCoreBoot.boot(device, need(a.path, 'EFI folder'), ask, a.secs)
        if a.command == 'run':
            return OpenCoreBoot.run(device, need(a.path, 'EFI folder'), ask, a.secs or 60)
        if a.command == 'log':
            target = a.out or (a.path / 'logs' if a.path else HERE / 'out' / 'logs')
            return OpenCoreBoot.read_log(device, target, ask)
        if a.command == 'root':
            image = OcRamDiskLib.make(need(a.path, 'EFI folder'), a.hakios, say=say)
            if image is None:
                return 1
            say(f'{image}: {image.stat().st_size >> 10} KiB')
            return 0
        if a.command in ('shell', 'exec'):
            if a.command == 'exec' and not a.commands:
                raise Stop('which commands? opencore exec EFI "ls /" "df"')
            return OpenCoreShell.shell(device, need(a.path, 'EFI folder'), ask, a.via, a.secs or 45,
                                       a.commands if a.command == 'exec' else None, a.hakios)
        if a.command == 'qemu' and a.duet:
            return OpenCoreShell.qemu_duet(need(a.path, 'EFI folder'), a.until, a.secs or 300)
        if a.command == 'qemu':
            return OpenCoreShell.qemu(need(a.path, 'EFI folder'), a.screenshot,
                                      a.typed.replace(';', '\n') if a.typed else None, a.until, not a.no_picker,
                                      a.hakios)
    except (Stop, DeviceError, BuildError, C.ConfigError, OcDuetLib.DuetError, OcBootImageLib.ImageError,
            OcProfileLib.ProfileError) as why:
        say(f'\n{why}')
        return 1
    except (KeyboardInterrupt, EOFError):
        say('\nStopped.')
        return 1
    return 0
