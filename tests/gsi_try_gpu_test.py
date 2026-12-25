#!/usr/bin/env python3
"""gsi/try-gpu.sh with a phone made of a directory: a stand-in for adb, and one for darwin-gpud that says what it was given.

Seen: the report whole, on the screen and in its file, with the phone's model before it; what was sent taken away again;
a phone that is not there, one too old and one of another kind refused before anything is sent.
"""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

ADB = '''#!%(python)s
import subprocess, sys
phone, args = %(phone)r, sys.argv[1:]
there = lambda s: s.replace('/data/', phone + '/data/')
if args[0] == 'get-state':
    print(open(phone + '/state').read())
elif args[0] == 'push':
    open(there(args[2]), 'wb').write(open(args[1], 'rb').read())
elif args[1:2] == ['getprop']:
    print(dict(l.split('=') for l in open(phone + '/props').read().split())[args[2]], end='\\r\\n')
else:
    sys.exit(subprocess.run(['sh', '-c', there(' '.join(args[1:]))]).returncode)
'''


class TryGpu(unittest.TestCase):
    def setUp(self):
        dir_ = tempfile.TemporaryDirectory()
        self.addCleanup(dir_.cleanup)
        self.tmp = Path(dir_.name)
        self.phone = self.tmp / 'phone'
        (self.phone / 'data/local/tmp').mkdir(parents=True)
        (self.phone / 'state').write_text('device')
        self.props()
        (self.tmp / 'adb').write_text(ADB % {'python': sys.executable, 'phone': str(self.phone)})
        (self.tmp / 'gpud').write_text('#!/bin/sh\necho "$1 $(cat "$2")"\nexit 1\n')
        (self.tmp / 'scenes').write_text('three scenes')
        (self.tmp / 'adb').chmod(0o755)

    def props(self, abi='arm64-v8a', sdk='34'):
        (self.phone / 'props').write_text(f'ro.product.model=Phone\nro.board.platform=soc\nro.product.cpu.abi={abi}\n'
                                          f'ro.build.version.sdk={sdk}\nro.build.version.release=14\n')

    def run_(self, *args):
        return subprocess.run(['bash', str(ROOT / 'gsi/try-gpu.sh'), *map(str, args)], capture_output=True, text=True, stdin=subprocess.DEVNULL,
                              env=dict(os.environ, ADB=str(self.tmp / 'adb'), GPUD=str(self.tmp / 'gpud')))

    def test_a_report(self):
        done = self.run_(self.tmp / 'scenes', self.tmp / 'report')
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(done.stdout, 'Phone, soc, Android 14\n--try three scenes\nended with 1\n')
        self.assertEqual((self.tmp / 'report').read_text(), done.stdout)
        self.assertEqual(list((self.phone / 'data/local/tmp').iterdir()), [])

    def test_what_is_refused(self):
        for said, change in (('no phone', lambda: (self.phone / 'state').write_text('')), ('not arm64', lambda: self.props(abi='armeabi-v7a')),
                             ('before 11', lambda: self.props(sdk='29'))):
            self.setUp()
            change()
            done = self.run_(self.tmp / 'scenes')
            self.assertNotEqual(done.returncode, 0)
            self.assertIn(said, done.stderr)
            self.assertEqual(list((self.phone / 'data/local/tmp').iterdir()), [])
        self.assertIn('no ', self.run_(self.tmp / 'none').stderr)


if __name__ == '__main__':
    unittest.main()
