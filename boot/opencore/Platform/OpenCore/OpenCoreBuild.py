"""opencore build: the phone's EFI folder from its dump, laid out as OpenCore's EFI is for a Mac.

  EFI/
    BOOT/BOOTAA64.EFI             the loader OpenDuet starts (OpenCore: BOOTx64.efi)
    OC/
      config.plist                how the phone boots (Docs/Configuration.md)
      DeviceTree/                 the phone's device package: board.dts, soc.dtsi, README.md (OpenCore: ACPI/)
      Kernel/kernel               the HackiOS kernel
      RamDisk/                    root.img, the RAM disk with OpenCore's launchd (picker, shell), and that launchd
      Tools/startup.sh            commands the phone runs at every start (OpenCore: Tools/)
      Firmware/fw-*/              the phone's own firmware, by part
      UEFI/                       OpenDuet.bin (OpenCore's own UEFI, built from Platform/OpenDuet) and
                                  device-tree.dtb (the phone's own trees, which ABL picks from)
      Darwin/                     root.apfs, identity.bin: Darwin from your IPSW, when given
      Logs/                       what the phone said, brought back
"""
from __future__ import annotations

import datetime
import re
import shutil
import subprocess
from pathlib import Path

from Library import __version__
from Library import OcBoardLib, OcDuetLib, OcProfileLib, OcRamDiskLib
from Library import OcBootImageLib as OcBootImage
from Library import OcConfigurationLib as C
from Library.OcHakiosLib import find, first, parts, python312

# OC/Firmware's folders, by what the files are called (HackiOS's own names for them)
FIRMWARE_GROUPS = (
    ('fw-gpu', 'GPU', r'^(a[5-8]\d\d|gen7|gmu)_.*|.*zap\.(mdt|b\d\d)$'),
    ('fw-wifi', 'Wi-Fi', r'^(wpss|wlan|qca6390|wcn|amss|m3)[._].*|^bdwlan.*|^regdb\.bin$|^board.*\.bin$'
                         r'|^WIFI_RAM_CODE.*|^WIFI_.*\.bin$|^soc\d+_\d+_(patch|ram).*'),   # (the last three: MediaTek's)
    ('fw-audio', 'Audio DSP', r'^adsp[._].*'),
    ('fw-cdsp', 'Compute DSP', r'^cdsp[._].*'),
    ('fw-modem', 'Modem', r'^(modem|mba)[._].*'),
    ('fw-haptic', 'Vibration motor', r'.*haptic.*|^aw8\d{3}.*\.bin$'),
    ('fw-bt', 'Bluetooth', r'^(crbtfw|crnv|htbtfw|htnv|msbtfw|msnv|apbtfw|apnv|hpbtfw|hpnv)\w*|^BT_RAM_CODE.*'),
    ('fw-camera', 'Camera', r'^com\.qti\.(sensormodule|tuned)\..*\.bin$'),
    ('fw-touch', 'Touch screen', r'.*(goodix|focaltech|novatek|nt36|fts|gt9)\w*\.(bin|img)$'),
)


class BuildError(RuntimeError):
    pass


def place(source: Path, target: Path):
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists() or target.is_symlink():
        target.unlink()
    shutil.copy2(source, target)


unsorted: list[str] = []          # the dump's firmware files the last group_firmware put in no group


def group_firmware(dump: Path, target: Path) -> list[dict]:
    """The dump's firmware into TARGET/fw-*, and Kernel > Firmware's entries for it."""
    counts: dict[str, int] = {}
    source = dump / 'firmware'
    unsorted.clear()
    for path in sorted(source.rglob('*')) if source.is_dir() else []:
        if not path.is_file():
            continue
        group = next((g for g, _, pattern in FIRMWARE_GROUPS if re.match(pattern, path.name, re.I)), None)
        if group is not None:
            place(path, target / group / path.name)
            counts[group] = counts.get(group, 0) + 1
        else:
            unsorted.append(path.relative_to(source).as_posix())
    return [{'Comment': comment, 'Path': f'{C.FIRMWARE}/{group}', 'Files': counts[group]}
            for group, comment, _ in FIRMWARE_GROUPS if group in counts]


def header_version(p: dict) -> int:
    """The boot image header for fastboot boot: the phone's own when it is 0 to 2; else 1, with the trees appended to the
    kernel -- what ABLs of every generation take from fastboot boot (a POCO X5 Pro's, whose own boot image is newer,
    boots it). 3 and 4 are made too, for an ABL that will take nothing older (Booter > Fastboot > HeaderVersion)."""
    found = p['boot'].get('header_version')
    return found if found in (0, 1, 2) else 1


def avb_of(p: dict) -> dict:
    """Booter > Fastboot > Avb: the phone's own boot image's AVB footer, its properties and command lines, around the
    new image, padded to the same partition size; none when the phone's boot image has none."""
    stock = p['boot'].get('avb')
    if not stock:
        return {'Footer': False, 'PartitionSize': 0, 'Properties': {}, 'KernelCmdline': []}
    return {'Footer': True, 'PartitionSize': stock['partition_size'], 'Properties': dict(stock['properties']),
            'KernelCmdline': list(stock['kernel_cmdline'])}


def make_config(p: dict, args: list[str], dtb_from: str, firmware: list[dict], resident: bool = False) -> dict:
    screen = OcRamDiskLib.screen_of(p['display'].get('width'), p['display'].get('height'), C.console_scale(args))
    return {
        'Booter': {
            'Fastboot': {'Product': p['codename'], 'HeaderVersion': header_version(p), 'OsVersion': p['boot']['os_version'],
                         'Cmdline': OcBootImage.CMDLINE, 'PageSize': p['boot'].get('page') or OcBootImage.PAGE,
                         'Avb': avb_of(p)},
            'Loader': {'Path': C.LOADER, 'FramebufferBase': p['display'].get('framebuffer', 0)},
        },
        'DeviceTree': {'Board': f'{C.DEVICE_TREE}/board.dts', 'SoC': f'{C.DEVICE_TREE}/soc.dtsi'},
        'Kernel': {'Path': C.KERNEL, 'RamDisk': C.RAMDISK, 'RootImage': C.DARWIN_ROOT, 'Identity': C.IDENTITY,
                   'Resident': C.RESIDENT if resident else '',
                   'Firmware': firmware},
        'Misc': {
            'Boot': {'PickerMode': 'Builtin', 'ShowPicker': True, 'Timeout': 5, 'HideAuxiliary': False,
                     **({'Screen': {'Columns': screen[0], 'Rows': screen[1]}} if screen else {})},
            'Debug': {'Logs': C.LOGS, 'ReturnAfter': 0},
            'Security': {'AllowFlashWrite': False},
            'Tools': [{'Comment': 'Commands run at every start', 'Enabled': True, 'Path': C.STARTUP}],
        },
        'NVRAM': {'Add': {C.APPLE_GUID: {'boot-args': ' '.join(args)}}},
        'PlatformInfo': {
            'Generic': {'SystemProductName': p['apple']['model'], 'SystemName': p['apple']['name'],
                        'System': p['apple'].get('system', 'iOS'), 'Build': '24B119'},
            'Phone': {'Codename': p['codename'], 'Maker': p['maker'], 'Model': p['model'], 'MarketName': p['marketname'],
                      'Vendor': p.get('vendor') or '', 'SoC': p['soc'] or '', 'SoCName': p['soc_name'],
                      'Android': p['android'], 'Fingerprint': p['fingerprint']},
        },
        'UEFI': {'Driver': C.DUET, 'DeviceTree': C.BOOT_DTB, 'DeviceTreeFrom': dtb_from, 'PayloadBase': C.PAYLOAD_BASE,
                 'Output': {'Width': p['display'].get('width', 0), 'Height': p['display'].get('height', 0),
                            'Stride': p['display'].get('width', 0)}},
        '#Generated': {'Version': __version__, 'Made': datetime.datetime.now().isoformat(timespec='seconds'),
                       'Files': {}},
    }


def made_config_of(made: dict) -> dict:
    """What this build made, kept in #Generated > Config: the next build tells the hand's changes from it."""
    return {k: v for k, v in made.items() if k != '#Generated'}


def defconfig_args(hakios: Path | None, name: str | None) -> list[str]:
    """Read kernel boot-args from hakios/arch/arm64/configs/<NAME>_defconfig via tools/defconfig.py."""
    if not hakios or not name:
        return []
    tool = hakios / 'tools/defconfig.py'
    if not tool.is_file():
        raise BuildError(f'missing defconfig tool: {tool}')
    py = python312() or 'python3'
    done = subprocess.run([py, str(tool), name], capture_output=True, text=True)
    if done.returncode:
        raise BuildError(done.stderr.strip() or f'failed to load defconfig {name}')
    return done.stdout.strip().split()


def build(dump: Path | None, out: Path, hakios: Path | None = None, kernel: Path | None = None, loader: Path | None = None,
          dtb: Path | None = None, root_image: Path | None = None, identity: Path | None = None,
          args: list[str] | None = None, say=print, resident: Path | None = None,
          defconfig: str | None = None, profile_data: dict | None = None) -> Path:
    p = profile_data if profile_data is not None else OcProfileLib.profile(dump)
    if not p['codename']:
        raise BuildError('the dump does not say which phone it is (no ro.product.device)')
    efi = out / 'EFI'
    if (efi / C.OLD_CONFIG).is_file():
        # (OpenCore 0.1's folder: made again in the new layout, its logs kept)
        for log in sorted((efi / 'HAKIOS/Logs').glob('*')):
            if log.is_file():
                place(log, efi / C.LOGS / log.name)
        for old in ('HAKIOS', 'UEFI'):
            shutil.rmtree(efi / old, ignore_errors=True)
    efi.mkdir(parents=True, exist_ok=True)
    hakios = find(hakios)
    have = parts(hakios, p['codename'])
    have.update({k: v for k, v in (('kernel', kernel), ('loader', loader)) if v})
    # the device trees in the boot image, which ABL picks the phone's from: the stock boot image's (dump --root), or
    # the ones a HackiOS port keeps, or else the live tree (overlays already on it: ABL may refuse it)
    stock_dtb = dump / 'dtb/stock.dtb' if dump else None
    live_dtb = dump / 'dtb/android.dtb' if dump else None
    for source, path in (('given', dtb), ('the stock boot image', stock_dtb),
                         ('the HackiOS port', have.pop('device-tree.dtb', None)), ('live', live_dtb)):
        if path and Path(path).is_file():
            dtb_from = source
            place(Path(path), efi / C.BOOT_DTB)
            break
    else:
        dtb_from = ''
    if 'loader' in have:
        place(have['loader'], efi / C.LOADER)
    if 'kernel' in have:
        place(have['kernel'], efi / C.KERNEL)
    # OpenDuet: built from Platform/OpenDuet (made again when its sources are newer)
    duet = efi / C.DUET
    if not duet.is_file() or duet.stat().st_mtime < OcDuetLib.newest_source():
        try:
            OcDuetLib.build(duet)
            say(f'  OpenDuet built: {duet}')
            for line in OcDuetLib.warnings[:10]:
                say(f'  note: {line.split("Platform/", 1)[-1]}')
        except OcDuetLib.DuetError as error:
            say(f'  note: OpenDuet was not built: {error}')
    if root_image:
        place(root_image, efi / C.DARWIN_ROOT)
    if identity:
        place(identity, efi / C.IDENTITY)
    if resident:
        place(resident, efi / C.RESIDENT)
    if not (efi / C.STARTUP).is_file():
        (efi / C.STARTUP).parent.mkdir(parents=True, exist_ok=True)
        (efi / C.STARTUP).write_text(OcRamDiskLib.STARTUP)
    (efi / C.LOGS).mkdir(parents=True, exist_ok=True)
    # Combine portable Snapdragon defaults, board/product args, optional --defconfig, and explicit --arg overrides.
    dc_args = defconfig_args(hakios, defconfig)
    base_args = p.get('portable_bootargs') or (C.DEFAULT_ARGS + p['known'].get('bootargs', []))
    board_args = C.arguments(list(base_args) + dc_args + list(args or []))
    cfg_args = C.arguments((list(base_args) if not args else list(C.DEFAULT_ARGS)) + dc_args + list(args or []))
    # the package as you changed it is kept; the one made now goes beside it (board.dts.made) to compare
    package = [f'{C.DEVICE_TREE}/{name}' for name in ('board.dts', 'soc.dtsi')]
    hand = {path: (efi / path).read_bytes() for path in C.changed_by_hand(efi, package)}
    android_dts = dump / 'dtb/android.dts' if dump else None
    OcBoardLib.make(p, hakios, android_dts, efi / C.DEVICE_TREE, board_args)
    for path, text in hand.items():
        (efi / path).replace(efi / (path + '.made'))
        (efi / path).write_bytes(text)
        say(f'  kept as changed by hand: {path} (the one made now: {path}.made)')
    made_files = {path: C.sha256(efi / (path + '.made') if path in hand else efi / path)
                  for path in package if (efi / path).is_file()}
    firmware = group_firmware(dump, efi / C.FIRMWARE) if dump else []
    made = make_config(p, cfg_args, dtb_from, firmware, (efi / C.RESIDENT).is_file())
    config, kept = made, []
    if (efi / C.CONFIG).is_file():
        try:
            current = C.read(efi / C.CONFIG)
            config, kept = C.merge(made, current, current.get('#Generated', {}).get('Config'))
        except C.ConfigError as error:
            say(f'  note: the config.plist there was not read ({error}); a new one is written')
    config['#Generated']['Config'] = made_config_of(made)
    config['#Generated']['MadeFiles'] = made_files
    if kept:
        say('  kept as changed by hand: ' + ', '.join(kept))
    C.save(efi, config)
    OcRamDiskLib.make(efi, hakios, say=say, search=False)      # (the checkout found above, or none: never another)
    C.refresh_files(efi)
    report = [f'# {p["maker"]} {p["marketname"] or p["model"]} (`{p["codename"]}`)', '',
              f'Chip: {p["soc"] or "unknown"} {p["soc_name"]} ({p["soc_from"]}). Android {p["android"]}.', '',
              '| State | What | How |', '| --- | --- | --- |']
    report += [f'| {s} | {w} | {h} |' for s, w, h in OcProfileLib.checklist(p, efi)]
    if unsorted:
        # (what HackiOS has no name for yet stays in the dump: a port that needs one of them adds a group)
        folders: dict[str, int] = {}
        for name in unsorted:
            folder = name.rsplit('/', 1)[0] if '/' in name else '.'
            folders[folder] = folders.get(folder, 0) + 1
        report += ['', f'## Firmware not in OC/Firmware ({len(unsorted)} files)', '',
                   'In no group HackiOS uses yet; they stay in the dump (`dump/firmware/`).', '',
                   '| Folder | Files |', '| --- | --- |']
        report += [f'| `{f}` | {n} |' for f, n in sorted(folders.items(), key=lambda kv: -kv[1])[:20]]
    (out / 'REPORT.md').write_text('\n'.join(report) + '\n')
    return efi


def teach_hakios(efi: Path, hakios: Path, say=print) -> bool:
    """A phone HackiOS has never seen: its package (EFI/OC/DeviceTree) brought into the HackiOS checkout with its own
    tools/device.py, the kernel and the loader built again with it (so that they know the board), and both put into
    the EFI folder. Writes into the checkout only what device.py adds (arch/arm64/boot/dts/NAME, not tracked there)."""
    python = python312()
    bash = first('/opt/homebrew/bin/bash', '/usr/local/bin/bash', 'bash')
    package = efi / C.DEVICE_TREE
    if not python or not bash or not (hakios / 'tools/device.py').is_file() or not (package / 'board.dts').is_file():
        say('  note: the board was not added: Python 3.12, bash, a HackiOS checkout and EFI/OC/DeviceTree are needed')
        return False
    steps = ((f'adding the package to {hakios}', [python, 'tools/device.py', 'add', '--from', str(package)]),
             ('building the kernel', [bash, 'kernel/build.sh']),
             ('building the loader', [bash, 'arch/arm64/boot/build.sh']))
    for what, command in steps:
        say(f'  {what}')
        done = subprocess.run(command, cwd=hakios, capture_output=True, text=True)
        if done.returncode:
            say(f'  {what} failed:\n' + (done.stderr or done.stdout)[-1500:])
            return False
    for key, target in (('loader', C.LOADER), ('kernel', C.KERNEL)):
        built = parts(hakios, '').get(key)
        if built:
            place(built, efi / target)
    C.refresh_files(efi)
    return True
