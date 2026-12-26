#!/usr/bin/env python3
"""verify.py IMAGE DIR: read a finished GSI back and compare it with what went into it.

IMAGE: mkgsi.sh's. DIR: the machine it was made of (build/gsi/machine). mkgsi.sh drives debugfs, which says little when a
request fails, so the image is asked, not the log:

  - each file of files.list that DIR has: its bytes, mode, owner and SELinux label; one that DIR has not is not there
  - what mkgsi.sh changes of Android's: start.sh, the jobs taken out, the policy with darwin.cil at its end
  - the programs: arm64, and each library they are linked to somewhere the linker of a phone finds it
  - the ext4 itself (e2fsck), and every block of it against the footer's hashtree (avbtool)

Needs debugfs, e2fsck and avbtool. What it cannot say is whether a phone boots the image. gsi/build.sh verify runs it.
"""
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
LABELS = {'system': 'u:object_r:system_file:s0', 'lib': 'u:object_r:system_lib_file:s0'}
CHUNK = 1 << 22
# the libraries of the C library's and ART's APEXes, which the image has inside their files and not in /system/lib64
IN_APEXES = {'libc.so', 'libm.so', 'libdl.so', 'libdl_android.so', 'libnativehelper.so', 'libneuralnetworks.so',
             'libicu.so', 'liblog.so'}

wrong = []
checks = 0


def check(ok, what):
    global checks
    checks += 1
    if not ok:
        wrong.append(what)
        print('verify.py: ' + what, file=sys.stderr)
    return ok


def debugfs(image, request):
    return subprocess.run(['debugfs', '-R', request, str(image)], capture_output=True).stdout


def differs_at(image, path, file):
    """the first byte in which the image's file is not FILE, None if there is none"""
    with subprocess.Popen(['debugfs', '-R', f'cat {path}', str(image)], stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL) as p, open(file, 'rb') as f:
        at = 0
        while True:
            want = f.read(CHUNK)
            # (one byte more at the end: a longer file is another one)
            have = p.stdout.read(len(want) or 1)
            if want != have:
                p.kill()
                return at + next((i for i, (a, b) in enumerate(zip(want, have)) if a != b), min(len(want), len(have)))
            if not want:
                return None
            at += len(want)


def stat(image, path):
    """(mode, uid, gid, label) as files.list writes them, None if the image has no such file"""
    text = debugfs(image, f'stat {path}').decode(errors='replace')
    kind = re.search(r'Type: (\w+)\s+Mode:\s+0*([0-7]+)', text)
    if not kind:
        return None
    owner = re.search(r'User:\s+(\d+)\s+Group:\s+(\d+)', text)
    label = re.search(r'security\.selinux \(\d+\) = "([^"\\]*)', text)
    return (f"{'0100' if kind[1] == 'regular' else '?'}{int(kind[2], 8) & 0o7777:03o}", owner[1], owner[2],
            label[1] if label else 'none')


def needed(data):
    """the libraries an arm64 ELF file is linked to; None: it is no arm64 ELF file"""
    if data[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', data, 18)[0] != 183:
        return None
    phoff, = struct.unpack_from('<Q', data, 32)
    size, count = struct.unpack_from('<HH', data, 54)
    segments = [struct.unpack_from('<IIQQQQ', data, phoff + i * size) for i in range(count)]
    tags = []
    for kind, _, offset, _, _, length in segments:
        if kind == 2:       # PT_DYNAMIC
            tags = [struct.unpack_from('<QQ', data, at) for at in range(offset, offset + length, 16)]
    strings = next((value for tag, value in tags if tag == 5), None)
    if strings is None:
        return []
    for kind, _, offset, address, _, length in segments:
        if kind == 1 and address <= strings < address + length:
            strings = strings - address + offset
            break
    return [data[strings + value:data.index(b'\0', strings + value)].decode() for tag, value in tags if tag == 1]


def files(image, folder):
    # (Linux's debugfs and a Mac's: "INODE (LENGTH) NAME" in columns)
    return set(re.findall(r'\S+\.so\b', debugfs(image, f'ls {folder}').decode(errors='replace')))


def machine(image, folder):
    libraries = files(image, '/system/lib64') | IN_APEXES
    for line in (HERE.parent / 'files.list').read_text().splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        _, name, path, mode, uid, gid, label, _ = line.split()
        file, there = folder / name, stat(image, path)
        if not file.exists():
            check(there is None, f'{path}: in the image, and {folder} has no {name}')
            continue
        if not check(there is not None, f'{path}: not in the image'):
            continue
        want = (mode, uid, gid, LABELS[label])
        check(there == want, f'{path}: {" ".join(there)}, not {" ".join(want)}')
        at = differs_at(image, path, file)
        check(at is None, f'{path}: not {name}, from byte {at} on')
        if path.startswith('/system/bin/') or name.endswith('.so') or name in ('darwin-launcher', 'darwin-stub'):
            linked = needed(file.read_bytes())
            if check(linked is not None, f'{path}: no arm64 program'):
                lost = sorted(set(linked) - libraries)
                check(not lost, f'{path}: linked to {", ".join(lost)}, which the image has not')


def android(image):
    def text(path):
        return debugfs(image, f'cat {path}').decode(errors='replace')
    start = '/system/darwin/start.sh'
    check(text(start) == (HERE / 'start.sh').read_text(), f'{start}: not gsi/image/start.sh')
    check((stat(image, start) or ('',))[0] == '0100755', f'{start}: not executable')
    check('service darwin' in text('/system/etc/init/darwin.rc'), 'darwin.rc: starts nothing of ours')
    check(text('/system/etc/selinux/plat_sepolicy.cil').endswith((HERE / 'darwin.cil').read_text()),
          "plat_sepolicy.cil: does not end with gsi/image/darwin.cil")
    for zygote in ('zygote32', 'zygote64', 'zygote64_32'):
        check(not re.search(r'(?m)^service', text(f'/system/etc/init/hw/init.{zygote}.rc')), f'init.{zygote}.rc: a service')
    check(stat(image, '/system/etc/init/bootanim.rc') is None, 'bootanim.rc: still there')
    check(re.search(r'(?m)^service surfaceflinger .*\n    # Darwin.*\n    disabled$',
                    text('/system/etc/init/surfaceflinger.rc')), 'surfaceflinger.rc: not disabled')
    check(re.search(r'(?m)^    start darwin-kmsg\n    exec_start apexd-bootstrap$', text('/system/etc/init/hw/init.rc')),
          'init.rc: the boot log is not started before the APEXes')
    check(stat(image, '/system/bin/secilc.aosp') is not None, "secilc.aosp: Android's own policy compiler is gone")


def whole(image):
    with tempfile.TemporaryDirectory() as tmp:
        # (avbtool looks for the partition the footer names, beside the file it was given)
        system = Path(tmp) / 'system.img'
        system.symlink_to(image.resolve())
        for command in (['e2fsck', '-fn', str(image)], ['avbtool', 'verify_image', '--image', str(system)]):
            r = subprocess.run(command, capture_output=True, text=True)
            check(r.returncode == 0, f'{command[0]}: {(r.stderr or r.stdout).strip()[-600:]}')


def main():
    if len(sys.argv) != 3:
        sys.exit('usage: verify.py IMAGE DIR')
    image, folder = Path(sys.argv[1]), Path(sys.argv[2])
    for path in (image, folder):
        if not path.exists():
            sys.exit(f'verify.py: no {path}')
    machine(image, folder)
    android(image)
    whole(image)
    if wrong:
        sys.exit(f'verify.py: {image}: {len(wrong)} of {checks} checks failed')
    print(f'verify.py: {image}: {checks} checks, all as they should be; not shown: a phone that boots it')


if __name__ == '__main__':
    main()
