#!/usr/bin/env python3
"""gsi/install.sh with a phone made of a directory: a stand-in for adb runs what is sent to the phone in this computer's sh.

What the script asks a phone is run, its paths turned to the directory's, with stand-ins for getprop, su, stat and uname;
dsuput is one too, that keeps what it is sent. Seen: a phone everything is right with; each thing that can be wrong with
one, named, and nothing sent or changed then; an image that arrives damaged. Not shown: a phone's own shell and su.
"""
import hashlib
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MB = 1 << 20

ADB = r'''#!%(python)s
import os, re, subprocess, sys
phone, args = %(phone)r, sys.argv[1:]
open(phone + '/said', 'a').write(' '.join(args)[:200].replace('\n', ' ') + '\n')
def there(s):
    return re.sub(r'(?<![\w.%%/])/(?=(data|metadata|proc|sys|dev/block)\b(?!\)))', phone + '/root/', s)
if args[0] == 'get-state':
    state = open(phone + '/state').read()
    print(state) if ':' not in state else print(state, file=sys.stderr)
    sys.exit(':' in state)
if args[0] == 'push':
    os.makedirs(os.path.dirname(there(args[2])), exist_ok=True)
    open(there(args[2]), 'wb').write(open(args[1], 'rb').read())
elif args[0] == 'shell':
    assert args[1] == '-T', args
    env = dict(os.environ, PATH=phone + '/bin:/usr/bin:/bin', PHONE=phone)
    command = there(' '.join(args[2:]))
    if command in ('sh', "su -c 'sh'"):
        sys.exit(subprocess.run(['sh', '-c', command], env=env, input=there(sys.stdin.read()).encode()).returncode)
    sys.exit(subprocess.run(['sh', '-c', command], env=env).returncode)
'''
TOOLS = {
    'su': '[ -e "$PHONE/noroot" ] && { echo "su: denied" >&2; exit 1; }\nROOT=1 exec sh -c "$2"',
    'id': 'if [ -n "$ROOT" ] || [ -e "$PHONE/adbroot" ]; then echo 0; else echo 2000; fi',
    'getprop': 'sed -n "s/^$1=//p" "$PHONE/props"',
    'uname': 'sed -n "s/^uname$1=//p" "$PHONE/props"',
    'getconf': 'sed -n "s/^page=//p" "$PHONE/props"',
    'stat': 'cat "$PHONE/room"',
}
DSUPUT = r'''#!%s
import hashlib, os, sys
phone, args = os.environ['PHONE'], sys.argv[1:]
status = phone + '/root/metadata/gsi/dsu/install_status'
if args == ['-e']:
    if not os.path.exists(status): sys.exit('dsuput: nothing installed to boot')
    print('dsuput: the next boot boots the GSI, once', file=sys.stderr)
elif args == ['-r']:
    if os.path.exists(status): os.remove(status)
else:
    assert args[:3] == ['-u', '4096', '-'], args
    data = sys.stdin.buffer.read()
    assert len(data) == int(args[3])
    if os.path.exists(phone + '/full'): sys.exit('dsuput: /data: No space left on device')
    if os.path.exists(phone + '/damages'): data = data[:-1] + b'?'
    open(phone + '/image', 'wb').write(data)
    os.makedirs(os.path.dirname(status), exist_ok=True)
    open(status, 'w').write('0')
    print('dsuput: system_gsi: sha256 ' + hashlib.sha256(data).hexdigest(), file=sys.stderr)
    print('dsuput: the next boot boots the GSI, once (1 MB and 4096 MB of userdata in 2 extents)', file=sys.stderr)
'''
PROPS = {
    'ro.product.model': 'Phone 5', 'ro.product.device': 'phone', 'ro.build.version.release': '17', 'ro.vendor.build.version.sdk': '33',
    'ro.boot.verifiedbootstate': 'orange', 'ro.boot.flash.locked': '0', 'ro.crypto.state': 'encrypted', 'uname-m': 'aarch64',
    'uname-r': '5.4.289-g0123abc', 'page': '4096',
}
MOUNTS = ['21 1 254:3 / / ro,relatime shared:1 - ext4 /dev/block/dm-3 ro',
          '40 21 8:9 / /metadata rw,nosuid shared:20 - ext4 /dev/block/sda9 rw',
          '41 21 8:34 / /data rw,nosuid shared:21 - f2fs /dev/block/sda34 rw,lazytime',
          '42 41 8:34 /x /data/user/0 rw shared:21 - f2fs /dev/block/sda34 rw']


class Install(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.dir = Path(os.path.realpath(self.temporary.name))
        self.phone = self.dir / 'phone'
        self.root = self.phone / 'root'
        (self.phone / 'bin').mkdir(parents=True)
        self.program(self.dir / 'adb', ADB % {'python': sys.executable, 'phone': str(self.phone)})
        for name, body in TOOLS.items():
            self.program(self.phone / 'bin' / name, '#!/bin/sh\n' + body + '\n')
        self.program(self.dir / 'dsuput', DSUPUT % sys.executable)
        self.image = self.dir / 'darwin-gsi.img'
        self.image.write_bytes(bytes(range(256)) * 4096)
        self.sum = hashlib.sha256(self.image.read_bytes()).hexdigest()
        (self.dir / 'darwin-gsi.img.sha256').write_text(self.sum + '  darwin-gsi.img\n')
        (self.phone / 'state').write_text('device')
        self.props()
        self.room(free_mb=40000)
        self.put_there('/proc/self/mountinfo', '\n'.join(MOUNTS) + '\n')
        self.put_there('/proc/cpuinfo', 'Features\t: fp asimd aes crc32 atomics fphp\n')
        self.put_there('/dev/block/by-name/userdata', '')
        self.put_there('/sys/class/power_supply/battery/capacity', '80\n')
        self.put_there('/sys/class/power_supply/battery/status', 'Discharging\n')

    def program(self, path, text):
        path.write_text(text)
        path.chmod(0o755)

    def props(self, **changed):
        self.phone.joinpath('props').write_text(''.join(f'{k}={v}\n' for k, v in {**PROPS, **changed}.items()))

    def room(self, free_mb, total_mb=110000):
        (self.phone / 'room').write_text(f'4096 {free_mb * 256} {total_mb * 256}\n')

    def put_there(self, path, text):
        there = self.root / path[1:]
        there.parent.mkdir(parents=True, exist_ok=True)
        there.write_text(text)

    def run_it(self, *args, **env):
        e = dict(os.environ, ADB=str(self.dir / 'adb'), IMAGE=str(self.image), DSUPUT=str(self.dir / 'dsuput'))
        e.pop('USERDATA_MB', None)
        r = subprocess.run([str(ROOT / 'gsi' / 'install.sh'), *args], env={**e, **env}, cwd=self.dir, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        return r.returncode, r.stdout

    def said(self):
        return (self.phone / 'said').read_text()

    def refused(self, *words):
        """put is refused with WORDS, and nothing was sent"""
        status, out = self.run_it('put')
        self.assertNotEqual(status, 0, out)
        for w in words:
            self.assertIn(w, out)
        self.assertNotIn('push', self.said())
        self.assertFalse((self.phone / 'image').exists())
        return out

    def test_a_phone_that_takes_it(self):
        before = sorted(p for p in self.root.rglob('*'))
        status, out = self.run_it('check')
        self.assertEqual(status, 0, out)
        self.assertNotIn('  NO ', out)
        self.assertIn('Phone 5 (phone), Android 17', out)
        self.assertIn('f2fs, straight on its partition', out)
        self.assertEqual(before, sorted(p for p in self.root.rglob('*')))   # (check only reads)
        self.assertNotIn('push', self.said())
        status, out = self.run_it('put')
        self.assertEqual(status, 0, out)
        self.assertEqual((self.phone / 'image').read_bytes(), self.image.read_bytes())
        self.assertNotIn('reboot', self.said())
        self.assertEqual(self.run_it('boot')[0], 0)
        self.assertTrue(self.said().endswith('reboot\n'))
        self.assertIn('there already', self.run_it('put')[1])
        self.assertEqual(self.run_it('remove')[0], 0)
        self.assertEqual(self.run_it('check')[0], 0)

    def test_adb_as_root_needs_no_su(self):
        (self.phone / 'adbroot').touch()
        (self.phone / 'noroot').touch()
        self.assertEqual(self.run_it('put')[0], 0)
        self.assertNotIn('su -c', self.said())

    def test_no_phone_to_speak_with(self):
        for state, word in (('error: no devices/emulators found', 'the cable'), ('error: device unauthorized.', 'say yes on its screen'),
                            ('error: more than one device/emulator', 'adb -s SERIAL'), ('recovery', 'recovery')):
            (self.phone / 'state').write_text(state)
            self.refused(word)
        (self.phone / 'state').write_text('device')
        (self.phone / 'noroot').touch()
        self.refused('no root')

    def test_what_a_phone_can_lack(self):
        for changed, word in (({'ro.boot.verifiedbootstate': 'green', 'ro.boot.flash.locked': '1'}, 'locked (green)'),
                              ({'uname-m': 'armv8l'}, 'only 64-bit ARM'), ({'page': '16384'}, 'pages of 16384'),
                              ({'ro.vendor.build.version.sdk': '30'}, 'API 30'), ({'ro.vendor.build.version.sdk': ''}, 'API unknown'),
                              ({'ro.gsid.image_running': '1'}, 'what runs now')):
            self.props(**changed)
            self.assertIn('1 in the way', self.refused(word))
        self.props()
        self.put_there('/proc/cpuinfo', 'Features\t: atomics paca pacg\n')
        self.refused('pointer authentication')
        self.props(**{'uname-r': '6.1.75-android14'})
        self.assertEqual(self.run_it('check')[0], 0)

    def test_where_data_lies(self):
        def mounted(*lines):
            self.put_there('/proc/self/mountinfo', '\n'.join(lines) + '\n')
        mounted(MOUNTS[0], MOUNTS[2])
        self.refused('no /metadata')
        mounted(MOUNTS[0], MOUNTS[1])
        self.refused('not where it is looked for')
        mounted(MOUNTS[1], MOUNTS[2].replace('f2fs', 'xfs'))
        self.refused('/data is xfs')
        mounted(MOUNTS[1], MOUNTS[2].replace('8:34', '254:50'))
        (self.root / 'sys/dev/block/254:50/dm').mkdir(parents=True)
        self.refused('DSU Sideloader installs')

    def test_room_as_dsuput_counts_it(self):
        self.room(free_mb=1 + 4096 + 5500, total_mb=110000)      # the image, its userdata, a twentieth of /data
        self.assertEqual(self.run_it('check')[0], 0)
        self.room(free_mb=4096 + 5500, total_mb=110000)
        self.refused('9596 MB free, 9597 are needed')
        self.room(free_mb=1 + 4096 + 2048, total_mb=20000)       # (2 GB at least)
        self.assertEqual(self.run_it('check')[0], 0)
        self.room(free_mb=4096 + 2048, total_mb=20000)
        self.refused('are needed')

    def test_the_battery(self):
        self.put_there('/sys/class/power_supply/battery/capacity', '12\n')
        self.refused('12%')
        self.put_there('/sys/class/power_supply/battery/status', 'Charging\n')
        self.assertEqual(self.run_it('check')[0], 0)

    def test_an_image_that_is_not_the_builds(self):
        self.image.write_bytes(b'x' * MB)
        self.refused('not what the build made')
        self.image.write_bytes(b'x' * 1000)
        self.refused('cut short')
        self.image.unlink()
        self.refused('gsi/build.sh makes it')

    def test_what_goes_wrong_on_the_way(self):
        (self.phone / 'full').touch()
        status, out = self.run_it('put')
        self.assertNotEqual(status, 0)
        self.assertIn('No space left', out)
        (self.phone / 'full').unlink()
        (self.phone / 'damages').touch()
        status, out = self.run_it('put')
        self.assertNotEqual(status, 0)
        self.assertIn('taken off again', out)
        self.assertFalse((self.root / 'metadata/gsi/dsu/install_status').exists())
        self.assertNotEqual(self.run_it('boot')[0], 0)
        self.assertNotIn('reboot', self.said())

    def test_the_logs(self):
        self.assertIn('no log', self.run_it('logs')[1])
        self.put_there('/metadata/darwin/boot.log', 'init\n')
        status, out = self.run_it('logs', 'there')
        self.assertEqual(status, 0, out)
        self.assertIn('while the GSI runs', out)
        self.put_there('/data/local/tmp/darwin/console.log', 'Darwin\n')
        self.assertEqual(self.run_it('logs', 'there')[0], 0)
        self.assertEqual(sorted(p.name for p in (self.dir / 'there').iterdir()), ['boot.log', 'console.log'])
        self.assertEqual((self.dir / 'there/console.log').read_text(), 'Darwin\n')


if __name__ == '__main__':
    unittest.main()
