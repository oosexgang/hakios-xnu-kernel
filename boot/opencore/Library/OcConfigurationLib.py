"""config.plist: where it is, what it holds, and how it is read and checked, as OpenCorePkg's OcConfigurationLib and
ocvalidate do it. Docs/Configuration.md says what each key means; Docs/Sample.plist has every key.

The sections are OpenCore's, with a phone's contents:

  Booter        how the phone gets to the loader: fastboot, the boot image, the loader
  DeviceTree    the phone's hardware description (on a Mac: ACPI)
  Kernel        the kernel, its RAM disk or Darwin root, and the phone's firmware
  Misc          the boot picker, logs, security, the startup commands (Tools)
  NVRAM         boot-args, under Apple's GUID, as on a Mac
  PlatformInfo  the phone (Phone) and the Apple device whose files Darwin uses (Generic)
  UEFI          OpenDuet, the UEFI the loader runs under: the screen, the payload's place, ABL's device trees

Keys starting with # are comments, as in OpenCore: never read. A missing key takes its failsafe (SCHEMA).
Paths are from the EFI folder.
"""
from __future__ import annotations

import difflib
import hashlib
import plistlib
import re
from pathlib import Path

from . import OcSocLib as socs

CONFIG = 'OC/config.plist'
OLD_CONFIG = 'HAKIOS/config.plist'                   # (a folder made by OpenCore 0.1)
APPLE_GUID = '7C436110-AB2A-4BBB-A880-FE41995C9F82'   # Apple's NVRAM variables, boot-args among them

# the EFI folder (Docs/Configuration.md, "The EFI folder")
LOADER = 'BOOT/BOOTAA64.EFI'
KERNEL = 'OC/Kernel/kernel'
DEVICE_TREE = 'OC/DeviceTree'
RAMDISK = 'OC/RamDisk/root.img'
LAUNCHD = 'OC/RamDisk/launchd'
STARTUP = 'OC/Tools/startup.sh'
FIRMWARE = 'OC/Firmware'
DARWIN_ROOT = 'OC/Darwin/root.apfs'
IDENTITY = 'OC/Darwin/identity.bin'
RESIDENT = 'OC/Darwin/resident.apfs'
UEFI_DIR = 'OC/UEFI'
DUET = 'OC/UEFI/OpenDuet.bin'
BOOT_DTB = 'OC/UEFI/device-tree.dtb'
PAYLOAD_BASE = 0xF0000000           # where HackiOS's loader looks for its payload (its conventions.h)
PAYLOAD_ROOM = 0x04000000 - 0x1000  # what OpenDuet keeps for it there (OcDuetLib.PAYLOAD_MAX, less its headers)
LOGS = 'OC/Logs'

# A first boot: the kernel's log and launchd's picker on the screen. thermal=0: HackiOS's thermal limiter is on by
# default and writes a line a second, which scrolls launchd's screen away (seen on a POCO X5 Pro)
# console_scale=2: the console's 8 x 16 font drawn at 16 x 32, as OpenCore's UIScale 2 (a HackiOS kernel from the
# console-scale change on; an older one ignores it)
DEFAULT_ARGS = ['-v', 'cpus=1', 'console_screen=1', 'console_scale=2', 'launchd_unsecure_cache=1', 'thermal=0']
NEVER = ('ufs_write',)           # the one argument that writes to the phone's storage: only with AllowFlashWrite
# (and then only for a Darwin data volume on the flash: the kernel confines ufs_write=1 to var_apfs's window of its own
# partition, past the system image)
FLASH_WRITE_NEEDS = ('var_apfs=1', 'root_apfs=')

# What each key is, and its failsafe: the value taken when the key is missing, as in OpenCore (a missing key is a
# warning; a key of the wrong type, an error). A dictionary's keys are its own; an array's entries all have the one
# schema in it; '?' after a name: left out, it is simply not there (no failsafe).
SCHEMA = {
    'Booter': {
        'Fastboot': {'Product': (str, ''), 'HeaderVersion': (int, 1), 'OsVersion': (int, 0),
                     'Cmdline': (str, 'opencore'), 'PageSize': (int, 2048),
                     'Avb': {'Footer': (bool, False), 'PartitionSize': (int, 0), 'Properties': (dict, {}),
                             'KernelCmdline': [(str, '')]}},
        'Loader': {'Path': (str, LOADER), 'FramebufferBase': (int, 0)},
    },
    'DeviceTree': {'Board': (str, f'{DEVICE_TREE}/board.dts'), 'SoC': (str, f'{DEVICE_TREE}/soc.dtsi')},
    'Kernel': {'Path': (str, KERNEL), 'RamDisk': (str, RAMDISK), 'RootImage': (str, DARWIN_ROOT),
               'Identity': (str, IDENTITY), 'Resident': (str, ''), 'BootLogo': (str, ''),
               'Firmware': [{'Comment': (str, ''), 'Path': (str, ''), 'Files': (int, 0)}]},
    'Misc': {
        'Boot': {'PickerMode': (str, 'Builtin'), 'ShowPicker': (bool, True), 'Timeout': (int, 5),
                 'HideAuxiliary': (bool, False), 'Screen?': {'Columns': (int, 0), 'Rows': (int, 0)}},
        'Debug': {'Logs': (str, LOGS), 'ReturnAfter': (int, 0)},
        'Security': {'AllowFlashWrite': (bool, False)},
        'Tools': [{'Comment': (str, ''), 'Enabled': (bool, False), 'Path': (str, '')}],
    },
    'NVRAM': {'Add': {APPLE_GUID: {'boot-args': (str, ' '.join(DEFAULT_ARGS))}}},
    'PlatformInfo': {
        'Generic': {'SystemProductName': (str, 'iPhone12,1'), 'SystemName': (str, 'iPhone 11'),
                    'System': (str, 'iOS'), 'Build': (str, '24B119')},
        'Phone': {k: (str, '') for k in ('Codename', 'Maker', 'Model', 'MarketName', 'Vendor', 'SoC', 'SoCName',
                                         'Android', 'Fingerprint')},
    },
    'UEFI': {'Driver': (str, DUET), 'DeviceTree': (str, BOOT_DTB), 'DeviceTreeFrom': (str, ''),
             'PayloadBase': (int, PAYLOAD_BASE),
             'Output': {'Width': (int, 0), 'Height': (int, 0), 'Stride': (int, 0)}},
}


def failsafe(schema):
    """The value a missing key takes."""
    if isinstance(schema, dict):
        return {k: failsafe(s) for k, s in schema.items() if not k.endswith('?')}
    if isinstance(schema, list):
        return []
    return schema[1]


def with_failsafes(value, schema):
    """VALUE with every missing key given its failsafe (VALUE itself is left as it is)."""
    if isinstance(schema, dict):
        if not isinstance(value, dict):
            return failsafe(schema)
        out = dict(value)
        for key, sub in schema.items():
            name = key.rstrip('?')
            if name in value:
                out[name] = with_failsafes(value[name], sub)
            elif not key.endswith('?'):
                out[name] = failsafe(sub)
        return out
    if isinstance(schema, list):
        return [with_failsafes(item, schema[0]) for item in value] if isinstance(value, list) else []
    return value


class ConfigError(RuntimeError):
    pass


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


# --- read and write --------------------------------------------------------------------------
def read(path: Path) -> dict:
    """config.plist as a dictionary. ConfigError when it is not a plist, or its top is not a dictionary."""
    try:
        with open(path, 'rb') as f:
            config = plistlib.load(f)
    except OSError as error:
        raise ConfigError(f'{path}: {error.strerror or error}') from None
    except Exception as error:                   # (plistlib raises expat's, ValueError, InvalidFileException...)
        raise ConfigError(f'{path}: not a plist OpenCore can read ({type(error).__name__}: {error}); '
                          'Docs/Sample.plist shows one') from None
    if not isinstance(config, dict):
        raise ConfigError(f'{path}: its top is not a dictionary')
    return config


def load(efi: Path) -> dict:
    path = efi / CONFIG
    if not path.is_file():
        if (efi / OLD_CONFIG).is_file():
            raise ConfigError(f'{efi}: made by OpenCore 0.1 (HAKIOS/config.plist): build it again (opencore build DUMP)')
        raise ConfigError(f'{path}: no config.plist (opencore build makes one)')
    return with_failsafes(read(path), SCHEMA)


def save(efi: Path, config: dict):
    (efi / CONFIG).parent.mkdir(parents=True, exist_ok=True)
    with open(efi / CONFIG, 'wb') as f:
        plistlib.dump(config, f, sort_keys=False)


def merge(made: dict, current: dict, made_before: dict | None, where: str = '') -> tuple[dict, list[str]]:
    """A config made again (MADE), with what was changed by hand in CURRENT kept: a value that differs from what the
    last build made (MADE_BEFORE) was changed by hand, and stays; keys added by hand stay too. Without MADE_BEFORE
    (a folder from an OpenCore before 0.7.3) nothing can be told apart: MADE is taken. (config, the keys kept)"""
    if made_before is None:
        return made, []
    out, kept = dict(made), []
    for key, value in current.items():
        if key == '#Generated':
            continue
        path = f'{where} > {key}' if where else key
        before = made_before.get(key, _ABSENT) if isinstance(made_before, dict) else _ABSENT
        if key not in made:
            if before is _ABSENT:
                out[key] = value                        # (added by hand: kept)
                kept.append(path)
        elif isinstance(value, dict) and isinstance(made[key], dict):
            out[key], more = merge(made[key], value, before if isinstance(before, dict) else {}, path)
            kept += more
        elif value != before:
            out[key] = value
            if value != made[key]:
                kept.append(path)
    return out, kept


_ABSENT = object()


def record_files(efi: Path, config: dict) -> dict:
    """#Generated > Files: each file's SHA-256 (the logs and the config itself left out), so that validate can tell
    what was changed by hand since."""
    config.setdefault('#Generated', {})['Files'] = {
        path.relative_to(efi).as_posix(): sha256(path) for path in sorted(efi.rglob('*'))
        if path.is_file() and path.name != 'config.plist' and not path.relative_to(efi).as_posix().startswith(LOGS)}
    return config


def changed_by_hand(efi: Path, paths: list[str]) -> list[str]:
    """Those of PATHS (from the EFI folder) changed since opencore build wrote them: their SHA-256 is not the one
    #Generated > Files keeps. A file never recorded is not said to be changed."""
    try:
        generated = read(efi / CONFIG).get('#Generated', {})
    except ConfigError:
        return []
    # (MadeFiles: what the build wrote, even where it kept your file; Files: what was there after it)
    recorded = {**generated.get('Files', {}), **generated.get('MadeFiles', {})}
    return [path for path in paths if path in recorded and (efi / path).is_file()
            and sha256(efi / path) != recorded[path]]


def refresh_files(efi: Path):
    load(efi)                                   # (only to say what is wrong with the folder)
    save(efi, record_files(efi, read(efi / CONFIG)))


# --- values ----------------------------------------------------------------------------------
def arguments(given: list[str], allow_write: bool = False) -> list[str]:
    """One of each name, the later winning, in the order first given; never one of NEVER unless ALLOW_WRITE."""
    found: dict[str, str] = {}
    for argument in given:
        name = argument.split('=', 1)[0]
        if argument and (allow_write or name not in NEVER):
            found[name] = argument
    return list(found.values())


def boot_args(config: dict) -> list[str]:
    return config.get('NVRAM', {}).get('Add', {}).get(APPLE_GUID, {}).get('boot-args', '').split()


def set_boot_args(config: dict, args: list[str]):
    """Store NVRAM > Add > boot-args cleanly in CONFIG."""
    config.setdefault('NVRAM', {}).setdefault('Add', {}).setdefault(APPLE_GUID, {})['boot-args'] = ' '.join(args)


def console_scale(args: list[str]) -> int:
    """The console's scale the boot arguments ask for: 2 with console_scale=2, else 1."""
    return 2 if 'console_scale=2' in args else 1


def startup_scripts(config: dict) -> list[str]:
    """Misc > Tools: the enabled entries' paths, in order: their commands run at the start."""
    return [t['Path'] for t in config.get('Misc', {}).get('Tools', []) if isinstance(t, dict) and t.get('Enabled')]


def ramdisk_of(efi: Path, config: dict) -> Path | None:
    """What the kernel is booted with: Darwin's root, when there is one, else OpenCore's RAM disk."""
    kernel = config.get('Kernel', {})
    for key in ('RootImage', 'RamDisk'):
        if kernel.get(key) and (efi / kernel[key]).is_file():
            return efi / kernel[key]
    return None


# --- checks ----------------------------------------------------------------------------------
def _types(kind) -> str:
    kinds = kind if isinstance(kind, tuple) else (kind,)
    names = {str: 'a string', int: 'a number', bool: 'true or false', list: 'an array', dict: 'a dictionary'}
    return ' or '.join(names[k] for k in kinds)


def _shown(value) -> str:
    if isinstance(value, bool):
        return 'true' if value else 'false'
    if isinstance(value, str):
        return f'"{value}"'
    return 'empty' if value in ([], {}) else str(value)


def check_schema(value, schema, where: str, errors: list, warnings: list):
    """Each key against SCHEMA: missing (a warning: its failsafe is taken), of the wrong type (an error), unknown (a
    warning: it is left as it is)."""
    inside = (where + ' > ') if where else ''
    if isinstance(schema, dict):
        if not isinstance(value, dict):
            errors.append(f'{where}: a dictionary is needed')
            return
        wanted = {k.rstrip('?'): (k.endswith('?'), s) for k, s in schema.items()}
        for key, (optional, sub) in wanted.items():
            if key in value:
                check_schema(value[key], sub, inside + key, errors, warnings)
            elif not optional:
                warnings.append(f'{inside}{key}: missing; its failsafe ({_shown(failsafe(sub))}) is taken')
        for key in value:
            if key not in wanted and not str(key).startswith('#'):
                near = difflib.get_close_matches(str(key), list(wanted), 1, 0.7)
                warnings.append(f'{inside}{key}: not a key OpenCore knows (left as it is)'
                                + (f'; {near[0]}?' if near else ''))
    elif isinstance(schema, list):
        if not isinstance(value, list):
            errors.append(f'{where}: an array is needed')
            return
        for i, item in enumerate(value):
            check_schema(item, schema[0], f'{where}[{i}]', errors, warnings)
    else:
        kind = schema[0]
        # (plist's true is a bool, and Python's bool is an int: neither stands for the other)
        if not isinstance(value, kind) or (isinstance(value, bool) and kind is not bool):
            errors.append(f'{where}: {_types(kind)} is needed')


def check_config(config: dict) -> tuple[list[str], list[str]]:
    """(errors, warnings) of the config alone, as ocvalidate checks a config.plist."""
    errors, warnings = [], []
    check_schema(config, SCHEMA, '', errors, warnings)
    if errors:
        return errors, warnings
    config = with_failsafes(config, SCHEMA)
    if not config['Booter']['Fastboot']['Product']:
        errors.append('Booter > Fastboot > Product: empty; nothing is booted on a phone that cannot be told')
    given = boot_args(config)
    allow = config['Misc']['Security']['AllowFlashWrite']
    for argument in given:
        if argument.split('=', 1)[0] in NEVER and not allow:
            errors.append(f'NVRAM > boot-args: {argument} writes to the phone\'s storage; only with Misc > Security > '
                          'AllowFlashWrite')
    if allow and not all(any(a.startswith(n) for a in given) for n in FLASH_WRITE_NEEDS):
        errors.append('Misc > Security > AllowFlashWrite: only for a Darwin data volume on the flash (boot-args with '
                      'var_apfs=1 and root_apfs=, the kernel then writes nowhere else)')
    vendor = config['PlatformInfo']['Phone']['Vendor']
    if vendor not in socs.SUPPORTED:
        errors.append(f'PlatformInfo > Phone > Vendor: HackiOS does not boot {vendor or "unknown"} chips yet (the folder '
                      'is a draft for a port)')
    boot = config['Misc']['Boot']
    if boot['PickerMode'] != 'Builtin':
        errors.append('Misc > Boot > PickerMode: Builtin is the one there is (OpenCore\'s text picker)')
    if boot['Timeout'] < 0:
        errors.append('Misc > Boot > Timeout: 0 or more seconds')
    elif boot['ShowPicker'] and boot['Timeout'] == 0:
        warnings.append('Misc > Boot > Timeout: 0 waits for a choice; a phone has no keyboard, it will wait for ever')
    fastboot = config['Booter']['Fastboot']
    avb = fastboot['Avb']
    avb_version = avb['Footer'] and 'com.android.build.boot.os_version' in avb['Properties']
    if not fastboot['OsVersion'] and not avb_version:
        (errors if fastboot['HeaderVersion'] >= 3 else warnings).append(
            'Booter > Fastboot > OsVersion: 0, and no AVB footer with com.android.build.boot.os_version; a bootloader '
            'may refuse the image ("missing cmdline or OS version": a Pixel\'s does). opencore dump --root, then '
            'opencore build, takes both from the phone\'s own boot image')
    for key, value in avb['Properties'].items():
        if not isinstance(value, str):
            errors.append(f'Booter > Fastboot > Avb > Properties > {key}: a string is needed')
        elif key.endswith('.os_version') and not re.fullmatch(r'\d+(\.\d+){0,2}', value):
            warnings.append(f'Booter > Fastboot > Avb > Properties > {key}: "{value}"; Android\'s version is A, A.B or '
                            'A.B.C (13, 14.0.1)')
        elif key.endswith('.security_patch') and not re.fullmatch(r'\d{4}-\d{2}-\d{2}', value):
            warnings.append(f'Booter > Fastboot > Avb > Properties > {key}: "{value}"; a patch level is YYYY-MM-DD')
    if avb['PartitionSize'] < 0 or avb['PartitionSize'] % 4096:
        errors.append('Booter > Fastboot > Avb > PartitionSize: 0, or the boot partition\'s size (a multiple of 4096)')
    if not fastboot['Cmdline'].strip():
        warnings.append('Booter > Fastboot > Cmdline: empty; a bootloader may refuse the image (a Pixel\'s does)')
    if fastboot['PageSize'] not in (2048, 4096, 16384):
        errors.append('Booter > Fastboot > PageSize: 2048, 4096 or 16384')
    if config['Booter']['Fastboot']['HeaderVersion'] not in (0, 1, 2, 3, 4):
        errors.append('Booter > Fastboot > HeaderVersion: 0 to 4')
    for where, path in named_paths(config):
        if path.startswith(('/', '\\')) or ':' in path[:3] or '..' in path.replace('\\', '/').split('/'):
            errors.append(f'{where}: {path} is outside the EFI folder; paths are from it (OC/...)')
    base = config['UEFI']['PayloadBase']
    if base <= 0 or base % 0x200000 or base + 0x04000000 > 1 << 39:
        errors.append(f'UEFI > PayloadBase: {base:#x}; a 2 MiB-aligned address under 512 GiB is needed (HackiOS\'s '
                      f'loader looks at {PAYLOAD_BASE:#x})')
    elif base != PAYLOAD_BASE:
        warnings.append(f'UEFI > PayloadBase: {base:#x}; HackiOS\'s loader looks for its payload at {PAYLOAD_BASE:#x} '
                        'unless it was built otherwise')
    output = config['UEFI']['Output']
    if config['Booter']['Loader']['FramebufferBase'] and not (output['Width'] and output['Height']):
        warnings.append('UEFI > Output: no width and height; OpenDuet gives the loader no screen (GOP)')
    if output['Stride'] and output['Stride'] < output['Width']:
        errors.append('UEFI > Output > Stride: fewer pixels a line than Width')
    if any(not 0 <= output[k] <= 16384 for k in ('Width', 'Height', 'Stride')):
        errors.append('UEFI > Output: Width, Height and Stride are pixels, 0 to 16384')
    fb_base = config['Booter']['Loader']['FramebufferBase']
    if fb_base < 0 or fb_base % 4096:
        errors.append(f'Booter > Loader > FramebufferBase: {fb_base:#x}; a framebuffer starts on a 4 KiB page')
    if not config['Booter']['Loader']['FramebufferBase']:
        warnings.append('Booter > Loader > FramebufferBase: unknown; the loader may take the phone for another board')
    if not startup_scripts(config):
        warnings.append('Misc > Tools: none enabled; the phone goes straight to its shell')
    return errors, warnings


def named_paths(config: dict) -> list[tuple[str, str]]:
    """(where, path) of every path the config names, the empty ones left out."""
    kernel, uefi = config['Kernel'], config['UEFI']
    found = [('Booter > Loader > Path', config['Booter']['Loader']['Path']),
             ('DeviceTree > Board', config['DeviceTree']['Board']), ('DeviceTree > SoC', config['DeviceTree']['SoC']),
             ('Misc > Debug > Logs', config['Misc']['Debug']['Logs']),
             ('UEFI > Driver', uefi['Driver']), ('UEFI > DeviceTree', uefi['DeviceTree'])]
    found += [(f'Kernel > {key}', kernel[key]) for key in ('Path', 'RamDisk', 'RootImage', 'Identity', 'Resident',
                                                           'BootLogo')]
    found += [(f'Kernel > Firmware[{i}] > Path', f['Path']) for i, f in enumerate(kernel['Firmware'])]
    found += [(f'Misc > Tools[{i}] > Path', t['Path']) for i, t in enumerate(config['Misc']['Tools'])]
    return [(where, path) for where, path in found if path]


def check_files(efi: Path, config: dict) -> tuple[list[str], list[str]]:
    """(errors, warnings) of the files the config names."""
    errors, warnings = [], []
    uefi = config['UEFI']
    paths = {'Booter > Loader > Path': config['Booter']['Loader']['Path'], 'Kernel > Path': config['Kernel']['Path'],
             'UEFI > Driver': uefi['Driver'], 'DeviceTree > Board': config['DeviceTree']['Board']}
    if config['Booter']['Fastboot']['HeaderVersion'] < 3:       # (v3, v4: ABL takes the trees from vendor_boot)
        paths['UEFI > DeviceTree'] = uefi['DeviceTree']
    for key, path in paths.items():
        if not (efi / path).is_file():
            errors.append(f'{key}: {path} is missing')
    commands = ''
    for path in startup_scripts(config):
        if not (efi / path).is_file():
            warnings.append(f'Misc > Tools: {path} is missing')
        else:
            commands += (efi / path).read_text(errors='replace')
    if len(commands.encode()) > 16383:
        warnings.append(f'Misc > Tools: the startup commands are {len(commands.encode())} bytes; launchd reads 16 KiB '
                        'of them, the rest is left out')
    for line in commands.splitlines():
        if len(line.encode()) > 255:
            warnings.append(f'Misc > Tools: a command of {len(line.encode())} bytes; launchd runs the first 255')
            break
    # each part what it says it is: a file put in the wrong place boots nothing, and says nothing on the phone
    for key, magic, at, what in (('Booter > Loader > Path', b'MZ', 0, 'a UEFI program (PE)'),
                                 ('Kernel > Path', b'\xcf\xfa\xed\xfe', 0, 'an arm64 Mach-O kernel')):
        path = efi / paths[key]
        if path.is_file():
            with open(path, 'rb') as f:
                f.seek(at)
                if f.read(len(magic)) != magic:
                    errors.append(f'{key}: {paths[key]} is not {what}')
    driver, dtb = efi / uefi['Driver'], efi / uefi['DeviceTree']
    if driver.is_file():
        head = driver.read_bytes()[:0x48]
        if head[56:60] != b'ARMd' or head[0x40:0x44] != b'ODCF':
            errors.append(f'UEFI > Driver: {uefi["Driver"]} is not OpenDuet (opencore build makes it)')
    if dtb.is_file():
        blob = dtb.read_bytes()
        if blob[:4] != b'\xd0\x0d\xfe\xed':
            errors.append(f'UEFI > DeviceTree: {uefi["DeviceTree"]} is not a device tree')
        else:
            clash = payload_clash(blob, uefi['PayloadBase'])
            if clash:
                errors.append(f'UEFI > PayloadBase: {uefi["PayloadBase"]:#x} is in the phone\'s reserved region {clash}')
        if uefi['DeviceTreeFrom'] == 'live' and config['Booter']['Fastboot']['HeaderVersion'] < 3:
            warnings.append('UEFI > DeviceTree: the live tree (dtbo\'s overlays already on it): ABL may refuse it; '
                            'opencore dump --root reads the boot image\'s own')
    name = config['PlatformInfo']['Phone']['Codename']
    for key in ('Booter > Loader > Path', 'Kernel > Path'):
        path = efi / paths[key]
        if path.is_file() and b'\0' + name.encode() + b'\0' not in path.read_bytes():
            warnings.append(f'{paths[key]} does not name the board "{name}": built before its package was there, it '
                            'will not know the phone (HackiOS: tools/device.py add EFI/OC/DeviceTree, then build again)')
    for path, digest in config.get('#Generated', {}).get('Files', {}).items():
        if (efi / path).is_file() and sha256(efi / path) != digest:
            warnings.append(f'{path}: changed since opencore build')
    root = ramdisk_of(efi, config)
    if root is None:
        warnings.append(f'Kernel > RamDisk: {config["Kernel"]["RamDisk"]} is missing: the kernel will start and wait '
                        'for a root (opencore root EFI)')
    elif root.stat().st_size > 60 << 20:
        errors.append(f'{root.relative_to(efi)}: over 60 MiB, it does not fit in a boot image')
    # the payload as opencore pack makes it: the loader, the kernel, the RAM disk, behind OpenDuet in 64 MiB
    parts = [efi / paths['Booter > Loader > Path'], efi / paths['Kernel > Path']] + ([root] if root else [])
    if root is not None and root == efi / config['Kernel']['RootImage'] and (efi / config['Kernel']['Identity']).is_file():
        parts.append(efi / config['Kernel']['Identity'])
    logo = config['Kernel']['BootLogo']
    if logo:
        import zlib
        from Library import OcBootLogoLib
        try:
            OcBootLogoLib.from_source(efi / logo)
        except (OSError, ValueError, IndexError, zlib.error, OcBootLogoLib.LogoError) as e:
            errors.append(f'Kernel > BootLogo: {logo}: {e}')
    resident = config['Kernel']['Resident']
    if resident:
        if not (efi / resident).is_file():
            errors.append(f'Kernel > Resident: {resident} is missing')
        else:
            parts.append(efi / resident)
            with open(efi / resident, 'rb') as f:
                f.seek(32)
                if f.read(4) != b'NXSB':
                    errors.append(f'Kernel > Resident: {resident} is not an APFS image')
            if root is None:
                warnings.append('Kernel > Resident: no RAM disk beside it; the resident image is the root alone (md0)')
    total = sum(p.stat().st_size for p in parts if p.is_file())
    if total > PAYLOAD_ROOM:
        errors.append(f'the loader, kernel and RAM disk are {total >> 20} MiB together; OpenDuet keeps '
                      f'{PAYLOAD_ROOM >> 20} MiB for them')
    if root is not None and root.stat().st_size <= 60 << 20:
        with open(root, 'rb') as f:
            f.seek(32)
            if f.read(4) != b'NXSB':
                errors.append(f'{root.relative_to(efi)}: not an APFS image (opencore root EFI makes the RAM disk)')
    return errors, warnings


def validate(efi: Path) -> tuple[list[str], list[str]]:
    """(errors, warnings) of an EFI folder: an error stops a boot, a warning does not."""
    try:
        load(efi)
        config = read(efi / CONFIG)
    except (ConfigError, plistlib.InvalidFileException, ValueError) as error:
        return [str(error)], []
    schema_errors: list[str] = []
    check_schema(config, SCHEMA, '', schema_errors, [])
    errors, warnings = check_config(config)
    if schema_errors:
        return errors, warnings                    # (the files cannot be told from a config of the wrong types)
    more_errors, more_warnings = check_files(efi, with_failsafes(config, SCHEMA))
    return errors + more_errors, warnings + more_warnings


def payload_clash(dtb: bytes, base: int, size: int = 0x04000000) -> str:
    """The name of a reserved region of the device tree(s) DTB that [BASE, BASE + SIZE) falls in, or ''."""
    from . import OcDeviceTreeLib as fdt, OcProfileLib
    at = 0
    while at + 40 <= len(dtb) and dtb[at:at + 4] == b'\xd0\x0d\xfe\xed':
        total = int.from_bytes(dtb[at + 4:at + 8], 'big')
        try:
            root = fdt.parse_dtb(dtb[at:at + total])
            for name, b, s in OcProfileLib.reserved(root, OcProfileLib.regs_by_path(root)):
                if b < base + size and b + s > base:
                    return f'{name} ({b:#x}, {s:#x} bytes)'
        except fdt.TreeError:
            pass                                    # (a damaged tree: nothing said of its regions)
        at += max(total, 40)
    return ''
