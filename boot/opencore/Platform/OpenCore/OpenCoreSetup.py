"""Universal OpenCore configurator and new-device scaffolding (`opencore configure` & `opencore init-device`).

Allows any user or porter to tune boot profiles, display refresh rate, OpenCore picker, console scale,
persistent storage flags, and Snapdragon product manifests without hand-editing XML plists.
"""
from __future__ import annotations

import json
from pathlib import Path

from Library import OcConfigurationLib as C
from Library import OcHakiosLib, OcProfileLib, OcRamDiskLib, OcSocLib

from .OpenCoreUi import Stop, say, step, yes

PRESET_ARGS: dict[str, list[str]] = {
    'bringup': ['-v', 'cpus=1', 'console_screen=1', 'console_scale=2', 'launchd_unsecure_cache=1', 'thermal=0'],
    'smp': ['console_screen=1', 'console_scale=2', 'launchd_unsecure_cache=1', 'cpufreq=1', 'ufs=2',
            'thermal=2', 'th_trip=800', 'th_clear=740'],
    'arcturus': ['console_screen=1', 'console_scale=2', 'launchd_unsecure_cache=1', 'cpufreq=1', 'ufs=2',
                 'thermal=2', 'th_trip=800', 'th_clear=740', 'gpu=1', 'metal=1', 'fb_hz=120',
                 'metal_gmem_binning=1', 'wifi=1'],
    'save': ['console_screen=1', 'console_scale=2', 'launchd_unsecure_cache=1', 'cpufreq=1', 'ufs=2',
             'thermal=2', 'th_trip=800', 'th_clear=740', 'gpu=1', 'metal=1', 'fb_hz=120',
             'metal_gmem_binning=1', 'wifi=1', 'root_apfs=ufs_darwin', 'var_apfs=1', 'ufs_write=1', 'ufs_native=1'],
}


def _arg_key(arg: str) -> str:
    parts = arg.split('=', 2)
    return '='.join(parts[:2]) if len(parts) == 3 else parts[0]


def _merge_args(existing: list[str], updates: list[str], drop_keys: set[str] | None = None) -> list[str]:
    drop = drop_keys or set()
    table: dict[str, str] = {}
    for item in existing:
        k = _arg_key(item)
        if k not in drop:
            table[k] = item
    for item in updates:
        k = _arg_key(item)
        if k not in drop:
            table[k] = item
    return list(table.values())


def _default_cpu_count(cfg: dict, hakios: Path | None) -> int:
    codename = cfg.get('PlatformInfo', {}).get('Phone', {}).get('Codename', '')
    dev = OcHakiosLib.device_manifest(hakios, codename)
    known = OcProfileLib.known(codename)
    return int(dev.get('cpus') or known.get('cpus') or 8)


def configure_efi(
    efi: Path,
    profile: str | None = None,
    hz: int | None = None,
    cpus: int | None = None,
    scale: int | None = None,
    picker: bool | None = None,
    timeout: int | None = None,
    save_data: bool | None = None,
    add_args: list[str] | None = None,
    drop_args: list[str] | None = None,
    hakios: Path | None = None,
    ask=input,
) -> Path:
    """Update EFI/OC/config.plist cleanly using presets or interactive prompts, then refresh ramdisk and validate."""
    if not (efi / C.CONFIG).is_file():
        raise Stop(f'{efi}: missing {C.CONFIG}')

    cfg = C.load(efi)
    interactive = all(
        x is None for x in (profile, hz, cpus, scale, picker, timeout, save_data)
    ) and not add_args and not drop_args

    if interactive:
        step(f'Configure OpenCore ({efi})')
        say('  Profiles: bringup (safe 1-core console), smp (multi-core + thermal), arcturus (120Hz GPU), save (+ flash var)')
        chosen = ask('Boot profile [bringup/smp/arcturus/save, Enter to keep current]: ').strip().lower()
        if chosen:
            if chosen not in PRESET_ARGS:
                raise Stop(f'unknown profile {chosen!r} (expected one of: {", ".join(PRESET_ARGS)})')
            profile = chosen
        hz_ans = ask('Display refresh rate [60/120, Enter to keep current]: ').strip()
        if hz_ans:
            if hz_ans not in ('60', '120'):
                raise Stop('refresh rate must be 60 or 120')
            hz = int(hz_ans)
        picker_ans = yes(ask, 'Show OpenCore boot picker at startup?')
        picker = picker_ans
        if picker:
            to_ans = ask('Picker timeout seconds [5]: ').strip()
            timeout = int(to_ans) if to_ans else 5
        if profile != 'save' and yes(ask, 'Enable persistent /private/var storage on UFS (ufs_write=1)?'):
            save_data = True

    current_args = C.boot_args(cfg)
    drop_keys = set(drop_args or [])
    updates: list[str] = []

    if profile:
        preset = list(PRESET_ARGS[profile])
        if profile in ('smp', 'arcturus', 'save') and cpus is None:
            n_cpus = _default_cpu_count(cfg, hakios)
            preset.extend([f'cpus={n_cpus}', 'bootcpu=7' if n_cpus >= 8 else 'bootcpu=0'])
        if profile != 'save':
            drop_keys.update({'var_apfs', 'ufs_write', 'ufs_native'})
        if profile == 'bringup':
            drop_keys.update({'gpu', 'metal', 'arcturus', 'fb_hz', 'metal_gmem_binning', 'wifi', 'cpufreq', 'ufs'})
        current_args = []
        updates.extend(preset)

    if cpus is not None:
        if cpus < 1 or cpus > 16:
            raise Stop(f'cpus={cpus} out of range (1..16)')
        updates.append(f'cpus={cpus}')
    if hz is not None:
        updates.append(f'fb_hz={hz}')
    if scale is not None:
        if scale not in (1, 2):
            raise Stop(f'console_scale={scale} must be 1 or 2')
        updates.append(f'console_scale={scale}')
    if save_data is True:
        updates.extend(['root_apfs=ufs_darwin', 'var_apfs=1', 'ufs_write=1', 'ufs_native=1'])
    elif save_data is False:
        drop_keys.update({'var_apfs', 'ufs_write', 'ufs_native'})
    if add_args:
        updates.extend(add_args)

    merged = _merge_args(current_args, updates, drop_keys)
    C.set_boot_args(cfg, merged)

    # Keep AllowFlashWrite synchronized with ufs_write=1 so validation succeeds automatically.
    has_ufs_write = any(a.startswith('ufs_write=') and a != 'ufs_write=0' for a in merged)
    cfg['Misc']['Security']['AllowFlashWrite'] = bool(has_ufs_write)

    if picker is not None:
        cfg['Misc']['Boot']['ShowPicker'] = bool(picker)
    if timeout is not None:
        if timeout < 0 or timeout > 60:
            raise Stop(f'picker timeout {timeout} out of range (0..60)')
        cfg['Misc']['Boot']['Timeout'] = int(timeout)

    C.save(efi, cfg)
    resolved_hakios = OcHakiosLib.find(hakios)
    if resolved_hakios and (efi / C.LAUNCHD).is_file():
        OcRamDiskLib.make(efi, resolved_hakios, say=say, search=False)
    C.refresh_files(efi)

    step('Updated OpenCore configuration')
    say(f'  ShowPicker:      {cfg["Misc"]["Boot"]["ShowPicker"]} (timeout {cfg["Misc"]["Boot"]["Timeout"]}s)')
    say(f'  AllowFlashWrite: {cfg["Misc"]["Security"]["AllowFlashWrite"]}')
    say(f'  boot-args:       {" ".join(C.boot_args(cfg))}')
    errors, warnings = C.validate(efi)
    for w in warnings:
        say(f'  warning {w}')
    for e in errors:
        say(f'  ERROR   {e}')
    if not errors:
        say('  ok      config.plist validated')
    return efi


def init_device(
    codename: str,
    soc: str,
    vendor: str = 'qcom',
    title: str | None = None,
    width: int = 1080,
    height: int = 2400,
    framebuffer: str = '',
    cpus: int = 8,
    defconfig: str = 'qcom_generic',
    hakios: Path | None = None,
) -> Path:
    """Create starter SETUP/device/<vendor>/<codename>/ files (product.json, board.mk, hakios_<codename>.mk)."""
    root = OcHakiosLib.find(hakios)
    if root is None:
        raise Stop('no HackiOS repository checkout found (pass --hakios DIR)')
    slug = OcProfileLib.slug(codename)
    if not slug:
        raise Stop('device codename is required')
    soc_id = OcSocLib.from_text(soc) or soc.strip().lower()
    soc_fam = OcSocLib.family(soc_id)
    v_slug = OcProfileLib.slug(vendor) or 'qcom'
    dev_dir = root / 'SETUP/device' / v_slug / slug
    dev_dir.mkdir(parents=True, exist_ok=True)

    human = title or f'{v_slug.capitalize()} {slug}'
    manifest = {
        'codename': slug,
        'vendor': v_slug,
        'title': human,
        'product': f'hakios_{slug}',
        'soc': soc_id,
        'soc_family': soc_fam,
        'cpus': cpus,
        'display': {'width': width, 'height': height},
        'default_defconfig': defconfig,
        'boot': {'fastboot_product': slug, 'header_version': 1, 'page': 4096, 'ab': True},
        'bootargs': list(PRESET_ARGS['bringup']),
        'apple': {'name': 'iPhone 11', 'model': 'iPhone12,1', 'system': 'iOS', 'build': '24B119'},
    }
    if framebuffer:
        manifest['framebuffer'] = framebuffer

    (dev_dir / 'product.json').write_text(json.dumps(manifest, indent=2) + '\n')
    (dev_dir / 'board.mk').write_text(
        f'# Board hardware config for {human} ({slug})\n'
        'include SETUP/device/common/DarwinConfig.mk\n\n'
        f'TARGET_BOOTLOADER_BOARD_NAME := {slug}\n'
        f'TARGET_SOC := {soc_id}\n'
        f'TARGET_DEVICE_DIR := SETUP/device/{v_slug}/{slug}\n'
        f'TARGET_DEFAULT_DEFCONFIG := {defconfig}\n'
        f'BOARD_DISPLAY_WIDTH := {width}\n'
        f'BOARD_DISPLAY_HEIGHT := {height}\n'
    )
    (dev_dir / f'hakios_{slug}.mk').write_text(
        f'# Product makefile for hakios_{slug}\n'
        f'PRODUCT_NAME := hakios_{slug}\n'
        f'PRODUCT_DEVICE := {slug}\n'
        f'PRODUCT_MANUFACTURER := {v_slug.capitalize()}\n'
        f'PRODUCT_MODEL := {human}\n'
        f'PRODUCT_DEFAULT_DEFCONFIG := {defconfig}\n'
    )
    return dev_dir
