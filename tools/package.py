#!/usr/bin/env python3
"""Package Darwin OpenCore + XNU kernel + Arcturus Engine into out/target/product/<codename>/.

  tools/package.py [--device redwood] [--profile arcturus|smp|bringup|save] [--mode auto|open|full]
  tools/package.py --list-devices

Builds and collects into out/target/product/<codename>/:
  boot.img              OpenDuet + XNUP payload bootable via `fastboot boot boot.img`
  EFI/                  Validated Darwin OpenCore EFI folder (BOOTAA64.EFI, OC/config.plist, OpenDuet.bin, ...)
  kernel                Built XNU kernel binary (when available)
  loader.efi            Built Darwin AArch64 UEFI loader (when available)
  ramdisk.img           OpenLaunchd root.img (when available)
  system/               Built Arcturus artifacts (`arcturus-helper`, and `ArcturusEngine.bundle` in full mode)
  flashboot.apfs        Optional resident flashboot volume (full mode, from $IOS)
  root26-darwin.apfs    Optional Darwin small rootfs volume (full mode, from $IOS)
  boot-ram.sh           One-command RAM boot script
  manifest.json         Reproducible build metadata and SHA-256 hashes
  SHA256SUMS            Standard checksums file
  darwin-*.zip          Distributable product archive
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OPENCORE_DIR = ROOT / 'boot/opencore'
sys.path.insert(0, str(OPENCORE_DIR))

from Library import OcConfigurationLib as C  # noqa: E402
from Library import OcDarwinLib, OcProfileLib  # noqa: E402
from Platform.OpenCore import OpenCoreBoot, OpenCoreBuild, OpenCoreSetup  # noqa: E402

VERSION = '27.2'


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def git_rev(path: Path) -> str:
    try:
        out = subprocess.run(['git', '-C', str(path), 'rev-parse', '--short', 'HEAD'],
                             capture_output=True, text=True)
        return out.stdout.strip() if out.returncode == 0 else 'unknown'
    except OSError:
        return 'unknown'


def discover_devices() -> list[dict]:
    found: dict[str, dict] = {}
    for p in sorted((ROOT / 'SETUP/device').glob('*/*/product.json')):
        try:
            data = json.loads(p.read_text())
        except ValueError:
            continue
        code = data.get('codename') or p.parent.name
        found[code] = {
            'codename': code,
            'vendor': data.get('vendor') or p.parent.parent.name,
            'product': data.get('product') or f'darwin_{code}',
            'title': data.get('title') or code,
            'soc': data.get('soc') or 'qcom',
            'default_defconfig': data.get('default_defconfig') or 'qcom_generic',
            'source': str(p.relative_to(ROOT)),
        }
    for code, entry in OcProfileLib.DEVICES.items():
        if code.startswith('_') or code in found:
            continue
        found[code] = {
            'codename': code,
            'vendor': entry.get('vendor', 'qcom'),
            'product': f'darwin_{code}',
            'title': entry.get('title', code),
            'soc': entry.get('soc', 'qcom'),
            'default_defconfig': 'qcom_generic',
            'source': 'boot/opencore/Include/Devices.json',
        }
    return [found[k] for k in sorted(found)]


def find_dump(codename: str, explicit: Path | None) -> Path | None:
    if explicit:
        return explicit if (explicit / 'props.json').is_file() else None
    for candidate in sorted((OPENCORE_DIR / 'out').glob(f'{codename}*/dump')):
        if (candidate / 'props.json').is_file():
            return candidate
    return None


def copy_artifact(src: Path, dst: Path) -> Path:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_symlink() or dst.exists():
        if dst.is_dir() and not dst.is_symlink():
            shutil.rmtree(dst)
        else:
            dst.unlink()
    if src.is_dir():
        shutil.copytree(src, dst)
    else:
        shutil.copy2(src, dst)
    return dst


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--device', '-d', default='redwood', help='Device codename (default: redwood)')
    ap.add_argument('--soc', help='Qualcomm SoC override when packaging an unported device (e.g. sm8550)')
    ap.add_argument('--dump', type=Path, help='Optional OpenCore ADB dump directory')
    ap.add_argument('--defconfig', help='Kernel boot-arg defconfig under SETUP/configs/')
    ap.add_argument('--profile', choices=tuple(OpenCoreSetup.PRESET_ARGS),
                    help='Optional OpenCore preset (bringup, smp, arcturus, save) applied to generated EFI')
    ap.add_argument('--variant', default='userdebug', choices=('user', 'userdebug', 'eng'))
    ap.add_argument('--mode', default='auto', choices=('auto', 'open', 'full'),
                    help='open = distributable open artifacts only; full = include local Darwin .apfs & bundle')
    ap.add_argument('--kernel', type=Path, help='Override XNU kernel binary path')
    ap.add_argument('--loader', type=Path, help='Override loader.efi path')
    ap.add_argument('--dtb', type=Path, help='Override stock device-tree.dtb path')
    ap.add_argument('--arg', action='append', default=[], help='Extra boot argument (repeatable)')
    ap.add_argument('--out', type=Path, help='Override output product directory')
    ap.add_argument('--no-zip', action='store_true', help='Skip creating the product .zip archive')
    ap.add_argument('--list-devices', action='store_true', help='List available device targets')
    args = ap.parse_args(argv)

    if args.list_devices:
        for item in discover_devices():
            print(f"{item['product']:18} {item['codename']:10} {item['soc']:8} {item['title']} ({item['source']})")
        return 0

    codename = OcProfileLib.slug(args.device)
    product_dir = (args.out or ROOT / 'out/target/product' / codename).resolve()
    product_dir.mkdir(parents=True, exist_ok=True)

    dev_manifest = OcDarwinLib.device_manifest(ROOT, codename)
    defconfig = args.defconfig or dev_manifest.get('default_defconfig') or 'qcom_generic'
    dump = find_dump(codename, args.dump)
    profile = OcProfileLib.profile(dump) if dump else OcProfileLib.profile_from_product(
        codename, ROOT, soc_override=args.soc
    )

    print(f'package.py: target {codename} ({profile.get("soc") or "qcom"}, variant={args.variant}, defconfig={defconfig})')
    print(f'package.py: output {product_dir}')

    found_parts = OcDarwinLib.parts(ROOT, codename)
    kernel = args.kernel or found_parts.get('kernel')
    loader = args.loader or found_parts.get('loader')
    dtb = args.dtb or found_parts.get('device-tree.dtb')
    ios_dir = Path(os.environ['IOS']) if os.environ.get('IOS') else ROOT.parent / 'ios27'

    include_darwin = args.mode == 'full' or (
        args.mode == 'auto' and (ios_dir / 'flashboot.apfs').is_file() and (ios_dir / 'root26-darwin.apfs').is_file()
    )

    resident = (ios_dir / 'flashboot.apfs') if include_darwin and (ios_dir / 'flashboot.apfs').is_file() else None
    root_image = (ios_dir / 'root26-darwin.apfs') if include_darwin and (ios_dir / 'root26-darwin.apfs').is_file() else None
    identity = None
    if include_darwin:
        for id_cand in (ROOT / 'firmware' / codename / 'identity.bin', ios_dir / 'DeviceTree.bin'):
            if id_cand.is_file():
                identity = id_cand
                break

    efi = OpenCoreBuild.build(
        dump=dump,
        out=product_dir,
        darwin=ROOT,
        kernel=kernel,
        loader=loader,
        dtb=dtb,
        root_image=root_image,
        identity=identity,
        resident=resident,
        args=args.arg or None,
        defconfig=defconfig,
        profile_data=profile if dump is None else None,
        say=print,
    )
    if args.profile:
        OpenCoreSetup.configure_efi(efi, profile=args.profile, darwin=ROOT)

    errors, warnings = C.validate(efi)
    for w in warnings:
        print(f'  warning: {w}')
    for e in errors:
        print(f'  error:   {e}')

    staged_files: list[Path] = []
    boot_img = product_dir / 'boot.img'
    if not errors:
        OpenCoreBoot.pack(efi, boot_img, args.arg or None)
        staged_files.append(boot_img)
        print(f'  packed boot.img ({boot_img.stat().st_size} bytes)')
    else:
        print('  note: skipped boot.img pack because EFI validation reported missing required inputs above')

    cfg = C.load(efi)
    for src_rel, dst_name in (
        (cfg['Booter']['Loader']['Path'], 'loader.efi'),
        (cfg['Kernel']['Path'], 'kernel'),
        (cfg['Kernel']['RamDisk'], 'ramdisk.img'),
    ):
        src = efi / src_rel
        if src.is_file():
            staged_files.append(copy_artifact(src, product_dir / dst_name))

    helper_bin = ROOT / 'userland/arcturus/helper/target/release/arcturus-helper'
    if helper_bin.is_file():
        staged_files.append(copy_artifact(helper_bin, product_dir / 'system/bin/arcturus-helper'))

    if include_darwin:
        for apfs_name in ('flashboot.apfs', 'root26-darwin.apfs'):
            apfs_path = ios_dir / apfs_name
            if apfs_path.is_file():
                staged_files.append(copy_artifact(apfs_path, product_dir / apfs_name))
        bundle_src = ios_dir / 'root26-darwin-tree/lib/ArcturusEngine.bundle'
        if bundle_src.is_dir():
            copy_artifact(bundle_src, product_dir / 'system/lib/ArcturusEngine.bundle')

    boot_script = product_dir / 'boot-ram.sh'
    boot_script.write_text(
        '#!/bin/sh\n'
        'set -eu\n'
        'HERE=$(cd "$(dirname "$0")" && pwd)\n'
        'exec fastboot boot "$HERE/boot.img"\n'
    )
    boot_script.chmod(0o755)
    staged_files.append(boot_script)

    today = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%d')
    zip_name = f'darwin-{VERSION}-{today}-{codename}.zip'
    mode_label = 'full' if include_darwin else 'open'
    build_info = (
        f'PRODUCT={dev_manifest.get("product") or f"darwin_{codename}"}\n'
        f'DEVICE={codename}\n'
        f'SOC={profile.get("soc") or "qcom"}\n'
        f'VARIANT={args.variant}\n'
        f'MODE={mode_label}\n'
        f'DEFCONFIG={defconfig}\n'
        f'BOOT_ARGS={" ".join(C.boot_args(cfg))}\n'
        f'GIT_COMMIT={git_rev(ROOT)}\n'
        f'BUILD_DATE={today}\n'
    )
    info_file = product_dir / 'build_info.txt'
    info_file.write_text(build_info)
    staged_files.append(info_file)

    artifacts_meta = {}
    checksum_lines = []
    for p in sorted(set(staged_files), key=lambda x: str(x)):
        if p.is_file():
            digest = sha256_file(p)
            rel = p.relative_to(product_dir).as_posix()
            artifacts_meta[rel] = {'bytes': p.stat().st_size, 'sha256': digest}
            checksum_lines.append(f'{digest}  {rel}')

    manifest = {
        'name': 'darwin',
        'version': VERSION,
        'date': today,
        'codename': codename,
        'soc': profile.get('soc'),
        'soc_family': profile.get('soc_family'),
        'variant': args.variant,
        'mode': mode_label,
        'defconfig': defconfig,
        'git_commit': git_rev(ROOT),
        'boot_args': C.boot_args(cfg),
        'efi_ready': not errors,
        'efi_errors': errors,
        'efi_warnings': warnings,
        'artifacts': artifacts_meta,
    }
    manifest_file = product_dir / 'manifest.json'
    manifest_file.write_text(json.dumps(manifest, indent=2) + '\n')

    sums_file = product_dir / 'SHA256SUMS'
    sums_file.write_text('\n'.join(checksum_lines) + '\n')

    if not args.no_zip:
        zip_path = product_dir / zip_name
        with zipfile.ZipFile(zip_path, 'w', compression=zipfile.ZIP_DEFLATED) as zf:
            zf.write(manifest_file, 'META/manifest.json')
            zf.write(info_file, 'META/build_info.txt')
            zf.write(sums_file, 'SHA256SUMS')
            zf.write(boot_script, 'boot-ram.sh')
            if boot_img.is_file():
                zf.write(boot_img, 'IMAGES/boot.img')
            for top_name in ('kernel', 'loader.efi', 'ramdisk.img', 'flashboot.apfs', 'root26-darwin.apfs'):
                p = product_dir / top_name
                if p.is_file():
                    zf.write(p, f'IMAGES/{top_name}')
            for sub in ('EFI', 'system'):
                base = product_dir / sub
                if base.is_dir():
                    for item in sorted(base.rglob('*')):
                        if item.is_file():
                            zf.write(item, f'{sub}/{item.relative_to(base).as_posix()}')
        print(f'  package zip: {zip_path.name} ({zip_path.stat().st_size} bytes)')

    return 0


if __name__ == '__main__':
    sys.exit(main())
