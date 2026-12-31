#!/usr/bin/env python3
"""Build a pre-populated read-write APFS Data volume (/private/var) for stock /sbin/launchd.

usage: [IOS=DIR] mkdata.py [--ios DIR] [--slack BLOCKS] [--tz ZONE] [--allow L...] OUT.apfs

Pre-populates an unsealed RW APFS volume named "Data" using tools/apfs/mkapfs.py with:
  - /private/var directory tree, modes, ownership, and symlinks from $IOS/var.skel
  - /private/var/keybags/persona.kb (empty default persona manifest for usermanagerd)
  - /private/var/mobile/Library/Preferences/{com.apple.migration.plist,com.apple.imdsmsrecordstore.plist}
  - /private/var/preferences/FeatureFlags/Domain/MobileTimerFlags.plist
  - /private/var/db/com.apple.xpc.launchd/disabled.plist (native launchd override disabling
    hardware-absent Apple daemons so stock System/Library/LaunchDaemons + launchd.plist stay uncut)
"""
import argparse
import os
import plistlib
import shutil
import stat
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
DEFAULT_IOS = os.environ.get('IOS') or os.environ.get('DARWIN_FW') or os.path.join(os.path.dirname(REPO), 'ios27')
MKAPFS = os.path.join(REPO, 'tools/apfs/mkapfs.py')

# Hardware-absent / unusable daemons on Qualcomm devices without Secure Enclave / Apple baseband.
# These are written cleanly into launchd's native disabled.plist override rather than deleting or
# rewriting Apple's stock plists on the system volume.
HARDWARE_ABSENT = (
    'watchdog', 'CommCenter', 'wifi', 'WiFi', 'BTServer', 'softwareupdate',
    'backupd', 'nfcd', 'biometrickitd', 'pearld', 'obliterat', 'storage_mounter',
    'com.apple.fud', 'sepd', 'seputil', 'camerad', 'cameraispd', 'restore',
    'jetsamproperties', 'usb', 'syncdefaultsd', 'osanalytics', 'PerfPowerServices',
)


def read_system_version(rootfs):
    """Return (product_version, product_build) from SystemVersion.plist, or sensible iOS 27 defaults."""
    svp = os.path.join(rootfs, 'System/Library/CoreServices/SystemVersion.plist')
    if os.path.isfile(svp):
        with open(svp, 'rb') as f:
            sv = plistlib.load(f)
        return str(sv.get('ProductVersion', '27.0')), str(sv.get('ProductBuildVersion', '24B119'))
    return '27.0', '24B119'


def disabled_daemons(rootfs, allow=()):
    """Discover exact launchd job Labels on rootfs matching HARDWARE_ABSENT (minus allow)."""
    allow_set = set(allow)
    patterns = tuple(w for w in HARDWARE_ABSENT if w not in allow_set)
    disabled = {}
    ld_dir = os.path.join(rootfs, 'System/Library/LaunchDaemons')
    if not os.path.isdir(ld_dir):
        return disabled
    for fn in sorted(os.listdir(ld_dir)):
        if not fn.endswith('.plist'):
            continue
        if not any(p in fn for p in patterns):
            continue
        path = os.path.join(ld_dir, fn)
        try:
            with open(path, 'rb') as f:
                job = plistlib.load(f)
            label = job.get('Label') or fn[:-len('.plist')]
        except Exception:
            label = fn[:-len('.plist')]
        if label not in allow_set:
            disabled[label] = True
    return disabled


def load_var_skel(skel_path, tz='UTC'):
    """Convert var.skel entries into (mode_with_type, uid, gid, relpath, link_target_or_none) tuples."""
    entries = []
    seen = set()

    def add(mode, uid, gid, rel, target=None):
        rel = rel.strip('/')
        if not rel or rel in seen:
            return
        seen.add(rel)
        entries.append((mode, uid, gid, rel, target))

    prefix = '/private/var/'
    if os.path.isfile(skel_path):
        with open(skel_path, 'r', encoding='utf-8') as f:
            for line in f:
                parts = line.rstrip('\n').split('\t')
                if not parts:
                    continue
                kind = parts[0]
                if kind == 'd' and len(parts) >= 5 and parts[4].startswith(prefix):
                    rel = parts[4][len(prefix):]
                    add(stat.S_IFDIR | int(parts[1], 8), int(parts[2]), int(parts[3]), rel)
                elif kind == 'l' and len(parts) >= 3 and parts[2].startswith(prefix):
                    rel = parts[2][len(prefix):]
                    target = parts[1]
                    if rel == 'db/timezone/zoneinfo':
                        target = '/usr/share/zoneinfo.default'
                    elif rel == 'db/timezone/localtime':
                        target = f'/var/db/timezone/zoneinfo/{tz}'
                    add(stat.S_IFLNK | 0o777, 0, 0, rel, target)

    # Extra runtime directories required for stock /sbin/launchd, caches, and overrides
    extra = [
        (0o700, 0, 0, 'keybags'),
        (0o755, 0, 0, 'db'),
        (0o755, 0, 0, 'db/com.apple.xpc.launchd'),
        (0o1777, 0, 0, 'db/arcturus-engine-cache'),
        (0o1777, 0, 0, 'db/darwin-metal-cache'),
        (0o755, 0, 0, 'preferences'),
        (0o755, 0, 0, 'preferences/FeatureFlags'),
        (0o755, 0, 0, 'preferences/FeatureFlags/Domain'),
        (0o755, 501, 501, 'mobile'),
        (0o755, 501, 501, 'mobile/Library'),
        (0o755, 501, 501, 'mobile/Library/Preferences'),
        (0o755, 501, 501, 'mobile/Library/Preferences/ByHost'),
        (0o700, 501, 501, 'mobile/tmp'),
        (0o700, 0, 0, 'root'),
        (0o700, 0, 0, 'root/Library'),
        (0o700, 0, 0, 'root/Library/Preferences'),
        (0o700, 0, 0, 'root/Library/Preferences/ByHost'),
    ]
    for mode, uid, gid, rel in extra:
        add(stat.S_IFDIR | mode, uid, gid, rel)
    return entries


def build_data_tree(work, ios_dir, tz='UTC', allow=()):
    """Populate work directory with /private/var state and write manifest file for mkapfs.py."""
    rootfs = os.path.join(ios_dir, 'rootfs')
    skel = os.path.join(ios_dir, 'var.skel')
    ver, build = read_system_version(rootfs)
    major = int(ver.split('.', 1)[0]) if ver.split('.', 1)[0].isdigit() else 27

    entries = load_var_skel(skel, tz=tz)

    def ensure_dir(rel, mode, uid, gid):
        os.makedirs(os.path.join(work, rel), exist_ok=True)
        entries.append((stat.S_IFDIR | mode, uid, gid, rel, None))

    # Materialize directories so parent directories exist for files written below
    for mode, uid, gid, rel, target in list(entries):
        if stat.S_ISDIR(mode):
            os.makedirs(os.path.join(work, rel), exist_ok=True)

    file_meta = []

    def write_plist(rel, obj, mode=0o644, uid=0, gid=0):
        full = os.path.join(work, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, 'wb') as f:
            plistlib.dump(obj, f, fmt=plistlib.FMT_BINARY)
        file_meta.append((stat.S_IFREG | mode, uid, gid, rel))

    # persona.kb for usermanagerd
    write_plist('keybags/persona.kb', {
        'UsePersonaManifestVersion': 1,
        'UsePersonaGenerationID': 1,
        'UserPersonaDictionary': {},
    }, mode=0o600, uid=0, gid=0)

    # Migration & Messages state
    write_plist('mobile/Library/Preferences/com.apple.migration.plist', {
        'LastSystemVersion': build,
        'DMLastMigrationResults': {'success': True, 'buildVersion': build},
    }, mode=0o644, uid=501, gid=501)
    for rel in (
        'mobile/Library/Preferences/com.apple.imdsmsrecordstore.plist',
        'mobile/Library/Preferences/ByHost/com.apple.imdsmsrecordstore..plist',
    ):
        write_plist(rel, {'kIMDPersistenceLastBuild': build}, mode=0o600, uid=501, gid=501)

    # Feature flags
    write_plist('preferences/FeatureFlags/Domain/MobileTimerFlags.plist', {
        'core_data': {'Enabled': major >= 27},
    }, mode=0o644, uid=0, gid=0)

    # Native launchd disabled.plist override for hardware-absent services
    disabled = disabled_daemons(rootfs, allow=allow)
    write_plist('db/com.apple.xpc.launchd/disabled.plist', disabled, mode=0o644, uid=0, gid=0)

    # Ensure every parent of extra dirs/files is present in manifest sorted shallowest first
    manifest_lines = []
    # Sort so parent dirs precede child dirs/links/files
    seen_paths = set()
    all_rows = sorted(entries, key=lambda e: (e[3].count('/'), e[3]))
    for mode, uid, gid, rel, target in all_rows:
        if rel in seen_paths:
            continue
        seen_paths.add(rel)
        if target is not None:
            manifest_lines.append(f'{mode:o}\t{uid}\t{gid}\t{rel}\t{target}')
        else:
            manifest_lines.append(f'{mode:o}\t{uid}\t{gid}\t{rel}')
    for mode, uid, gid, rel in sorted(file_meta, key=lambda e: e[3]):
        manifest_lines.append(f'{mode:o}\t{uid}\t{gid}\t{rel}')

    manifest_path = os.path.join(work, '.data.manifest')
    with open(manifest_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(manifest_lines) + '\n')
    return manifest_path, len(disabled)


def build_image(out_path, ios_dir=DEFAULT_IOS, slack=65536, tz='UTC', allow=()):
    """Build RW APFS Data container image at out_path."""
    with tempfile.TemporaryDirectory(prefix='mkdata-') as tmp:
        tree = os.path.join(tmp, 'tree')
        os.makedirs(tree, exist_ok=True)
        manifest, ndisabled = build_data_tree(tree, ios_dir, tz=tz, allow=allow)
        subprocess.run([
            sys.executable, MKAPFS,
            '--slack', str(slack),
            '-o', out_path,
            f'Data={tree},manifest={manifest}',
        ], check=True)
        print(f'mkdata: {out_path} ({os.path.getsize(out_path) / 1e6:.1f} MB, {ndisabled} disabled daemons, slack={slack} blocks)')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--ios', default=DEFAULT_IOS, help='unpacked IPSW directory (default: $IOS or ../ios27)')
    ap.add_argument('--slack', type=int, default=65536, help='free 4K blocks to leave (default: 65536 = 256 MiB)')
    ap.add_argument('--tz', default='UTC', help='timezone target under /var/db/timezone/zoneinfo (default: UTC)')
    ap.add_argument('--allow', nargs='*', default=[], help='job labels/substrings to keep enabled in disabled.plist')
    ap.add_argument('output', help='output APFS image path (e.g. data27.apfs)')
    args = ap.parse_args()
    allow = list(args.allow)
    if os.environ.get('MODEM') == '1' and 'CommCenter' not in allow:
        allow.append('CommCenter')
    build_image(args.output, ios_dir=args.ios, slack=args.slack, tz=args.tz, allow=allow)


if __name__ == '__main__':
    main()
