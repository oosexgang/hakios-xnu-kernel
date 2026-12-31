#!/usr/bin/env python3
"""The GSI's layered build (gsi/), run through without an NDK, an IPSW, e2fsprogs or a phone.

What the layers make cannot be made here; that they fit together can be seen: the table of the image's files against the
builds that make them and the script that uses them on the phone, what `list' and `check' say with nothing installed,
which NDK and SDK sdk.sh picks, and mkgsi.sh from one end to the other over a stand-in for debugfs and avbtool, whose
"image" is a JSON file. What only the real tools know (the ext4 itself, the footer) is not shown here.
"""
import base64
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GSI = ROOT / 'gsi'
LAYERS = ['base', 'kernel', 'host', 'gpu', 'darwin', 'image']

# debugfs and avbtool over a JSON file: PATH -> the file's bytes, mode, owner and label
FAKE = r'''#!%s
import base64, json, os, re, shlex, sys
name, args = os.path.basename(sys.argv[0]), sys.argv[1:]
def load(p): return json.load(open(p))
def save(p, d): json.dump(d, open(p, 'w'))
if name == 'debugfs':
    if args[0] == '-R':
        image, words = load(args[2])['files'], args[1].split()
        f = image.get(words[1])
        if words[0] == 'ls':
            print('  '.join(p.rsplit('/', 1)[1] for p in image if p.rsplit('/', 1)[0] == words[1]))
        elif f is None:
            print(words[1] + ': File not found by ext2_lookup', file=sys.stderr)
        elif words[0] == 'cat':
            sys.stdout.buffer.write(base64.b64decode(f['data']))
        elif words[0] == 'dump':
            open(words[2], 'wb').write(base64.b64decode(f['data']))
        elif words[0] == 'stat':
            print('Inode: 9   Type: regular    Mode:  0%%s   Flags: 0x0' %% f['mode'][-3:])
            print('User: %%5s   Group: %%5s   Project:     0   Size: 1' %% (f.get('uid', 0), f.get('gid', 0)))
            print('  security.selinux (26) = "%%s\\000"' %% f.get('label', ''))
    else:
        assert args[:2] == ['-w', '-f'], args
        d = load(args[3])
        for line in open(args[2]):
            w = line.split()
            if w[0] == 'rm':
                if d['files'].pop(w[1], None) is None: print('rm: File not found by ext2_lookup while trying to resolve filename')
            elif w[0] == 'write':
                if w[2] in d['files']: print('error: exists', w[2])
                d['files'][w[2]] = {'data': base64.b64encode(open(w[1], 'rb').read()).decode()}
            elif w[0] == 'sif': d['files'].setdefault(w[1], {'data': ''})[w[2]] = w[3]
            elif w[0] == 'ea_set': d['files'][w[3]]['label'] = open(w[2]).read().rstrip('\0')
            elif w[0] == 'mkdir': d['files'][w[1]] = {'data': ''}
            else: print('error: unknown request', line)
        save(args[3], d)
elif name == 'avbtool':
    image = args[args.index('--image') + 1]
    if args[0] == 'info_image': print("    Prop: com.android.build.system.os_version -> '17'")
    if args[0] == 'add_hashtree_footer':
        d = load(image)
        d['footer'] = args[1:]
        save(image, d)
'''

NETBPFLOAD = '''on load_bpf_programs
    exec_start bpfloader
    wait_for_prop bpf.progs_loaded 1
    exec_start netd1shot
    start netd
'''


def table():
    rows = []
    for line in (GSI / 'files.list').read_text().splitlines():
        if line.strip() and not line.startswith('#'):
            rows.append(line.split())
    return rows


def bash():
    """a bash of version 4 or newer (macOS's own is 3.2)"""
    for b in ('/opt/homebrew/bin/bash', '/usr/local/bin/bash', shutil.which('bash')):
        if b and os.path.exists(b):
            major = subprocess.run([b, '-c', 'echo ${BASH_VERSINFO[0]}'], capture_output=True, text=True).stdout
            if int(major) >= 4:
                return b
    return None


@unittest.skipIf(bash() is None, 'no bash 4')
class Layers(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp)
        self.bin = self.tmp / 'bin'
        self.bin.mkdir()
        (self.bin / 'bash').symlink_to(bash())
        self.env = {'HOME': str(self.tmp / 'home'), 'PATH': f'{self.bin}:/usr/bin:/bin:/usr/sbin:/sbin', 'LC_ALL': 'C',
                    'GSI_OUT': str(self.tmp / 'out'), 'XNU_SRC': str(self.tmp / 'no-xnu'), 'IOS': str(self.tmp / 'no-ios')}

    def run_(self, *args, ok=True, **env):
        r = subprocess.run([str(a) for a in args], capture_output=True, text=True, env={**self.env, **env}, cwd=self.tmp)
        if ok is not None:
            self.assertEqual(r.returncode == 0, ok, r.stdout + r.stderr)
        return r.stdout + r.stderr

    def build(self, *args, **kw):
        return self.run_(bash(), GSI / 'build.sh', *args, **kw)

    def fakes(self):
        for name in ('debugfs', 'avbtool'):
            p = self.bin / name
            p.write_text(FAKE % sys.executable)
            p.chmod(0o755)
        for name in ('resize2fs', 'e2fsck'):
            p = self.bin / name
            p.write_text('#!/bin/sh\nexit 0\n')
            p.chmod(0o755)

    def google(self, **more):
        """a system.img of Google's, as far as mkgsi.sh looks at one"""
        text = {'/system/build.prop': 'ro.adb.secure=1\nro.secure=1\nro.build.id=X\n', '/system/bin/secilc': 'aosp',
                '/system/bin/surfaceflinger': 'sf', '/system/etc/selinux/plat_sepolicy.cil': '(type init)\n',
                '/system/etc/init/hw/init.rc': 'on init\n    exec_start apexd-bootstrap\n    start x\n',
                '/system/etc/init/netbpfload.rc': NETBPFLOAD, '/system/etc/init/bootanim.rc': 'service bootanim\n',
                '/system/etc/init/surfaceflinger.rc': 'service surfaceflinger /system/bin/surfaceflinger\n    class core\n',
                '/system/system_ext/etc/gsi/init.vndk-nodef.rc': 'reboot\n', **more}
        files = {p: {'data': base64.b64encode(t.encode()).decode(), 'mode': '0100644'} for p, t in text.items()}
        for z in ('zygote32', 'zygote64', 'zygote64_32'):
            files[f'/system/etc/init/hw/init.{z}.rc'] = {'data': base64.b64encode(b'service zygote\n').decode(), 'mode': '0100644'}
        p = self.tmp / 'system.img'
        p.write_text(json.dumps({'files': files}))
        return p

    def machine(self, need=('must', 'image')):
        d = self.tmp / 'machine'
        d.mkdir(exist_ok=True)
        for _, f, *_, n in table():
            if n in need:
                (d / f).write_text('bytes of ' + f)
        return d

    def image(self, p):
        d = json.loads(Path(p).read_text())
        return {k: base64.b64decode(v['data']).decode() for k, v in d['files'].items()}, d

    # ---- the table

    def test_the_table(self):
        rows = table()
        self.assertTrue(all(len(r) == 8 for r in rows), rows)
        for layer, f, path, mode, uid, gid, label, need in rows:
            self.assertIn(layer, LAYERS[1:5], f)
            self.assertRegex(mode, r'^01007[05][05]$|^0100644$', f)
            self.assertIn(label, ('system', 'lib'), f)
            self.assertIn(need, ('must', 'may', 'image', 'phone'), f)
            self.assertEqual(label == 'lib', path.startswith('/system/lib64/'), f)
            # an executable is root's and the shell's, a file that is read root's
            self.assertEqual((uid, gid), ('0', '2000') if mode == '0100755' else ('0', '0'), f)
        for column in (1, 2):
            names = [r[column] for r in rows]
            self.assertEqual(len(names), len(set(names)), 'named twice')
        # only the GPU layer and optional host utilities (darwin-place) have files an image can be without
        self.assertEqual({r[0] for r in rows if r[7] == 'may'}, {'gpu', 'host'})
        self.assertEqual({r[0] for r in rows if r[7] == 'must'}, {'kernel', 'host', 'darwin'})
        # iOS is in the one kind of image; what puts it on the phone in the other
        self.assertEqual({r[1] for r in rows if r[7] == 'image'}, {'system.apfs', 'identity.idnt'})
        self.assertEqual({r[1] for r in rows if r[7] == 'phone'},
                         {'recipe', 'sums', 'darwin-setup', 'darwin-installer', 'darwin-fetch.dex'})

    def test_each_layer_makes_its_files(self):
        """every file of the table is named by a build of its layer, and what the host's build makes is in the table"""
        made = {'kernel': [GSI / 'layers/kernel.sh'], 'gpu': [GSI / 'layers/gpu.sh', ROOT / 'gsi/gpud/turnip.sh'],
                'darwin': [GSI / 'layers/darwin.sh', GSI / 'setup/recipe.sh'],
                'host': [ROOT / f'gsi/{p}/build.sh' for p in ('host', 'stub', 'daemons/sfshow', 'daemons/gnssd', 'daemons/sensord', 'daemons/btd')]}
        for layer, f, *_ in table():
            self.assertTrue(any(f in p.read_text() for p in made[layer]), f'{layer}: nothing makes {f}')
        host = set(re.findall(r'"\$OUT/([\w.-]+)"', ''.join(p.read_text() for p in made['host'])))
        self.assertGreater(len(host), 10)
        named = {r[1] for r in table()}
        self.assertEqual(host - named, {'dsuput'}, 'made, and not in files.list (dsuput: run on the phone\'s own Android)')

    def test_what_a_layer_runs_may_be_run(self):
        ran = 0
        for layer in (GSI / 'layers').glob('*.sh'):
            for top, path in re.findall(r'(?m)(?:^\s*|&& |\|\| |[A-Z_]+=\S+ )"\$(DARWIN_TREE|GSI)/([^" ]+\.sh)"', layer.read_text()):
                script = {'DARWIN_TREE': GSI.parent, 'GSI': GSI}[top] / path
                self.assertTrue(os.access(script, os.X_OK), f'{layer.name} runs {path}, which is not executable')
                ran += 1
        self.assertGreater(ran, 5)

    def test_what_the_builds_define_is_read(self):
        # (a macro renamed in the sources and not in the script is defined for nobody: the launcher's build time was 0)
        # (gsi/setup has the kernel tools' pacstrip in it)
        sources = [*GSI.glob('**/*.[ch]*'), ROOT / 'tools/arm64/pacstrip.c']
        for script in sorted(GSI.glob('**/build.sh')):
            if script == GSI / 'build.sh':
                continue
            for name in re.findall(r'-D([A-Z][A-Z0-9_]*)', script.read_text()):
                if name.startswith('RGFX_'):    # (reims-vgpu's headers', which are not here)
                    continue
                read = [p for p in sources if re.search(rf'\b{name}\b', p.read_text(errors='replace'))]
                self.assertTrue(read, f'{script}: -D{name}, and no source reads it')

    def test_start_sh_uses_what_is_there(self):
        """the paths of the machine start.sh and darwin.rc give are the table's (or what mkgsi.sh puts itself)"""
        paths = {r[2] for r in table()} | {'/system/darwin/start.sh'}
        text = (GSI / 'image/start.sh').read_text() + (GSI / 'image/darwin.rc').read_text()
        code = '\n'.join(line for line in text.splitlines() if not line.lstrip().startswith('#'))
        self.assertIn('H=/system/darwin', code)
        used = set(re.findall(r'/system/(?:bin|framework)/darwin[\w./-]+', code))
        used |= {'/system/darwin/' + m for m in re.findall(r'\$H/([\w.-]+)', code)}
        used |= set(re.findall(r'/system/darwin/[\w.-]+', code))
        self.assertGreater(len(used), 10)
        self.assertEqual(used - paths, set())

    def test_a_layer_says_what_it_is(self):
        for l in LAYERS:
            text = (GSI / 'layers' / f'{l}.sh').read_text()
            for f in ('layer_about', 'layer_needs', 'layer_build'):
                self.assertRegex(text, rf'(?m)^{f}\(\)', l)
        self.assertEqual({p.stem for p in (GSI / 'layers').iterdir()}, set(LAYERS))

    # ---- build.sh with nothing there

    def test_list_and_check_with_nothing(self):
        said = self.build('list')
        for i, l in enumerate(LAYERS):
            self.assertRegex(said, rf'(?m)^{i}  {l} ')
        self.assertNotIn('[x]', said)
        self.assertIn('darwin-gpud', said)
        self.assertIn('arcturus', said)
        said = self.build('check', ok=False)
        for what in ('GSI_BASE=system.img', "Android's NDK", "Android's SDK", 'GSI_KERNEL=FILE', 'the IPSW you have', 'avbtool'):
            self.assertIn(what, said)
        self.assertIn('GSI_GPU=none', self.build('list', GSI_GPU='none'))
        self.assertIn('gpu: off', self.build('check', ok=False, GSI_GPU='none'))
        self.assertFalse((self.tmp / 'out').exists(), 'list and check make nothing')

    def test_all_stops_before_the_first(self):
        said = self.build(ok=False)
        self.assertIn('nothing built', said)
        self.assertIn("Android's NDK", said, 'a later layer\'s needs are said too')
        self.assertFalse((self.tmp / 'out/0-base/given').exists())

    def test_a_wrong_name(self):
        self.assertIn('nope: no layer', self.build('nope', ok=False))
        self.assertIn('nope: no layer', self.build('check', 'nope', ok=False))

    def test_gpu_layer_asked_for(self):
        said = self.build('check', 'gpu', ok=False, GSI_GPU='gpud')
        for what in ('REIMS=DIR', 'MACOS_SDK=DIR'):
            self.assertIn(what, said)
        self.assertIn('GSI_GPU to be none, arcturus or gpud', self.build('check', 'gpu', ok=False, GSI_GPU='yes'))
        said = self.build('check', 'gpu', ok=False, GSI_GPU='arcturus')
        self.assertIn("Android's NDK", said)
        self.assertIn('meson', said)
        self.assertNotIn('REIMS', said, 'the way through kgsl is this tree\'s own')

    def test_gpud_without_reims_vgpu(self):
        """what gpud is built of without REIMS has nothing of reims-vgpu's, and with it reims.cpp too"""
        ndk = self.tmp / 'ndk'
        b = ndk / 'toolchains/llvm/prebuilt' / (os.uname().sysname.lower() + '-x86_64') / 'bin'
        b.mkdir(parents=True)
        for name in ('clang', 'clang++', 'llvm-strip'):
            (b / name).write_text(f'#!/bin/sh\necho {name} "$@"\n')
            (b / name).chmod(0o755)
        said = self.run_(bash(), GSI / 'gpud/build.sh', self.tmp / 'gpud', ANDROID_NDK=str(ndk))
        sources = {Path(p) for p in re.findall(r'\S+\.cpp', said)}
        # (and of the engine what plays its streams, all of it)
        engine = {p.name for p in (GSI.parent / 'userland/arcturus/vulkan/driver').glob('*.cpp')}
        self.assertIn('serve.cpp', engine)
        self.assertEqual({p.name for p in sources}, {'gpud.cpp', 'kgsl.cpp', 'kbase.cpp', 'gles.cpp', 'vulkan.cpp'} | engine)
        for p in [*sources, GSI / 'gpud/gpud.h']:
            self.assertNotRegex(p.read_text(), r'#include .*(reims|Rgfx)|\brvg_|\brgfx[A-Z]', p.name)
        reims = self.tmp / 'reims'
        self.assertIn('no ' + str(reims), self.run_(bash(), GSI / 'gpud/build.sh', self.tmp / 'gpud', ok=False,
                                                    ANDROID_NDK=str(ndk), REIMS=str(reims)))
        lib, rt = reims / 'target/aarch64-linux-android/release', b.parent / 'lib/clang/18/lib/linux'
        for d, f in ((lib, 'libreims_vgpu_c.a'), (rt, 'libclang_rt.builtins-aarch64-android.a')):
            d.mkdir(parents=True)
            (d / f).write_text('')
        said = self.run_(bash(), GSI / 'gpud/build.sh', self.tmp / 'gpud', ANDROID_NDK=str(ndk), REIMS=str(reims))
        for what in ('-DDARWIN_GPUD_REIMS=1', '/reims.cpp', 'libreims_vgpu_c.a', 'libclang_rt.builtins'):
            self.assertIn(what, said)

    def test_the_engine_alone_in_the_small_image(self):
        """mkroot.sh with ARCTURUS and no plug-in of reims-vgpu's: the bundle within the bundle, as the kernel names it"""
        tree, plugin, mkapfs = self.tmp / 'tree', self.tmp / 'engine', self.bin / 'mkapfs'
        for d in ('lib', 'etc', 'fw'):
            (tree / d).mkdir(parents=True)
        (tree / 'etc/inject.conf').write_text('/darwin/lib/x.dylib SpringBoard\n')
        (tree / 'etc/var.skel').write_text('')
        plugin.write_text('engine')
        # (an empty volume's first block is all mkvarapfs.py asks of it)
        mkapfs.write_text(f'#!{sys.executable}\nimport sys\nf = open(sys.argv[-1], "r+b")\nf.write(b"NXSB" * 1024)\n')
        mkapfs.chmod(0o755)
        out = self.tmp / 'root.apfs'
        said = self.run_(bash(), GSI / 'image/mkroot.sh', tree, '-', out, ARCTURUS=str(plugin), VAR_MB='64', SHARE='1')
        self.assertIn('lib/DarwinMetal.bundle/ArcturusEngine.bundle', said)
        self.assertNotIn('on the processors', said)
        self.assertTrue(out.exists())

    def test_a_sparse_base_is_refused(self):
        p = self.tmp / 'sparse.img'
        p.write_bytes(bytes.fromhex('3aff26ed') + bytes(2000))
        self.assertIn('ext4 image', self.build('check', 'base', ok=False, GSI_BASE=str(p)))
        p.write_bytes(bytes(1080) + b'\x53\xef' + bytes(100))
        self.assertIn('base: everything it needs is here', self.build('check', 'base', GSI_BASE=str(p)))

    # ---- sdk.sh

    def sdk(self, what, **env):
        return self.run_(bash(), '-c', f'source {ROOT}/gsi/sdk.sh; {what}', ok=None, **env)

    def test_the_newest_ndk_for_this_machine(self):
        host = os.uname().sysname.lower() + '-x86_64'
        ndk = self.tmp / 'home/Android/Sdk/ndk'
        for v, h in (('9.0.1', host), ('26.1.10909125', host), ('27.2.12479018', host)):
            b = ndk / v / 'toolchains/llvm/prebuilt' / h / 'bin'
            b.mkdir(parents=True)
            (b / 'clang').write_text('#!/bin/sh\n')
            (b / 'clang').chmod(0o755)
        self.assertIn('/ndk/27.2.12479018/toolchains', self.sdk('gsi_ndk && echo $NDK_BIN'))
        self.assertIn('/ndk/26.1.10909125/toolchains', self.sdk('gsi_ndk && echo $NDK_BIN', ANDROID_NDK=str(ndk / '26.1.10909125')))
        # another machine's NDK is not taken for this one's
        other = self.tmp / 'other/toolchains/llvm/prebuilt/windows-x86_64/bin'
        other.mkdir(parents=True)
        self.assertIn('no NDK for this machine', self.sdk('gsi_ndk && echo $NDK_BIN', ANDROID_NDK=str(self.tmp / 'other')))

    def test_the_newest_sdk(self):
        sdk = self.tmp / 'sdk'
        for v in ('9', '36', '35'):
            (sdk / f'platforms/android-{v}').mkdir(parents=True)
            (sdk / f'platforms/android-{v}/android.jar').write_text('')
        for v in ('34.0.0', '100.0.0'):
            (sdk / f'build-tools/{v}').mkdir(parents=True)
            (sdk / f'build-tools/{v}/d8').write_text('')
        (self.bin / 'javac').write_text('#!/bin/sh\nexit 0\n')
        (self.bin / 'javac').chmod(0o755)
        said = self.sdk('gsi_sdk && echo $JAR $D8', ANDROID_HOME=str(sdk))
        self.assertIn('android-36/android.jar', said)
        self.assertIn('build-tools/100.0.0/d8', said)
        (self.bin / 'javac').write_text('#!/bin/sh\nexit 1\n')     # (a Mac's, where there is no JDK)
        self.assertIn('javac is needed', self.sdk('gsi_sdk', ANDROID_HOME=str(sdk)))

    # ---- mkgsi.sh

    def test_an_image_without_a_gpu(self):
        self.fakes()
        out = self.tmp / 'gsi.img'
        said = self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), out, self.machine())
        self.assertIn('no darwin-gpud', said)
        text, raw = self.image(out)
        labels = {'system': 'u:object_r:system_file:s0', 'lib': 'u:object_r:system_lib_file:s0'}
        for _, f, path, mode, uid, gid, label, need in table():
            if need in ('may', 'phone'):
                self.assertNotIn(path, text)
                continue
            self.assertEqual(text[path], 'bytes of ' + f)
            e = raw['files'][path]
            self.assertEqual((e['mode'], e['uid'], e['gid'], e['label']), (mode, uid, gid, labels[label]), path)
        self.assertEqual(text['/system/bin/secilc.aosp'], 'aosp')
        self.assertEqual(text['/system/darwin/start.sh'], (GSI / 'image/start.sh').read_text())
        rc = text['/system/etc/init/hw/init.rc']
        self.assertRegex(rc, r'    start darwin-kmsg\n    exec_start apexd-bootstrap\n    start x\n')
        net = text['/system/etc/init/netbpfload.rc'].splitlines()
        self.assertEqual(len(net), 5)
        self.assertTrue(all(line.startswith('    # ') for line in net[1:]), net)
        self.assertRegex(text['/system/etc/init/surfaceflinger.rc'], r'^service surfaceflinger .*\n    # .*\n    disabled\n    class core\n$')
        self.assertIn('ro.adb.secure=0\nro.secure=0\n', text['/system/build.prop'])
        self.assertNotIn('service', text['/system/etc/init/hw/init.zygote64.rc'])
        self.assertNotIn('/system/etc/init/bootanim.rc', text)
        self.assertIn((GSI / 'image/darwin.cil').read_text(), text['/system/etc/selinux/plat_sepolicy.cil'])
        self.assertIn('com.android.build.system.os_version:17', raw['footer'])

    def test_a_finished_image_is_read_back(self):
        self.fakes()
        out, m = self.tmp / 'gsi.img', self.machine()
        for f in m.iterdir():       # (an arm64 ELF file's first bytes, linked to nothing)
            f.write_bytes(b'\x7fELF\x02\x01'.ljust(18, b'\0') + b'\xb7\0' + bytes(44) + f.name.encode())
        self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), out, m)
        verify = [sys.executable, GSI / 'image/verify.py', out, m]
        self.assertIn('all as they should be', self.run_(*verify))
        good = out.read_text()
        launcher, rc = '/system/darwin/darwin-launcher', '/system/etc/init/surfaceflinger.rc'

        def spoiled(change):
            d = json.loads(good)
            change(d['files'])
            out.write_text(json.dumps(d))
            return self.run_(*verify, ok=False)

        def data(text):
            return base64.b64encode(text).decode()
        self.assertRegex(spoiled(lambda f: f.pop(launcher)), 'darwin-launcher: not in the image')
        self.assertRegex(spoiled(lambda f: f[launcher].update(mode='0100644')), 'darwin-launcher: 0100644 0 2000')
        self.assertRegex(spoiled(lambda f: f[launcher].update(label='u:object_r:x:s0')), 'darwin-launcher: .*:x:s0, not')
        longer = base64.b64decode(json.loads(good)['files'][launcher]['data']) + b'x'
        self.assertRegex(spoiled(lambda f: f[launcher].update(data=data(longer))), 'not darwin-launcher, from byte')
        self.assertRegex(spoiled(lambda f: f[rc].update(data=data(b'service surfaceflinger x\n    class core\n'))),
                         'surfaceflinger.rc: not disabled')
        self.assertRegex(spoiled(lambda f: f.update({'/system/bin/darwin-gpud': f[launcher]})), 'has no darwin-gpud')

    def test_a_missing_file_is_named_with_its_layer(self):
        self.fakes()
        m = self.machine()
        (m / 'darwin-launcher').unlink()
        said = self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), self.tmp / 'gsi.img', m, ok=False)
        self.assertRegex(said, r'darwin-launcher is missing \(gsi/build.sh host makes it\)')
        self.assertFalse((self.tmp / 'gsi.img').exists())

    def test_an_update_changes_what_changed(self):
        self.fakes()
        first, second = self.tmp / 'first.img', self.tmp / 'second.img'
        m = self.machine(('must', 'image', 'may'))
        self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), first, m)
        (m / 'kernel').write_text('a newer kernel')
        (m / 'darwin-gpud').unlink()
        said = self.run_(bash(), GSI / 'image/mkgsi.sh', first, second, m, UPDATE='1')
        was, now = self.image(first)[0], self.image(second)[0]
        self.assertEqual({p for p in was if now.get(p) != was[p]}, {'/system/darwin/kernel', '/system/bin/darwin-gpud'}, said)
        self.assertEqual(now['/system/darwin/kernel'], 'a newer kernel')

    def test_an_image_for_the_phone_to_fill(self):
        """GSI_IOS=phone: what installs iOS is in it and iOS is not, whatever lies in the machine's directory"""
        self.fakes()
        out, m = self.tmp / 'phone.img', self.machine(('must', 'phone', 'image'))
        self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), out, m, GSI_IOS='phone')
        text = self.image(out)[0]
        for _, f, path, *_, need in table():
            self.assertEqual(path in text, need in ('must', 'phone'), path)
        (m / 'recipe').unlink()
        said = self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), self.tmp / 'other.img', m, ok=False, GSI_IOS='phone')
        self.assertRegex(said, r'recipe is missing \(gsi/build.sh darwin makes it\)')
        # an update of one kind into the other takes iOS out
        full = self.tmp / 'full.img'
        self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), full, self.machine(('must', 'image')))
        (m / 'recipe').write_text('bytes of recipe')
        self.run_(bash(), GSI / 'image/mkgsi.sh', full, out, m, UPDATE='1', GSI_IOS='phone')
        self.assertNotIn('/system/darwin/system.apfs', self.image(out)[0])
        self.assertIn('/system/darwin/recipe', self.image(out)[0])

    def test_the_debug_image(self):
        self.fakes()
        out = self.tmp / 'gsi.img'
        self.run_(bash(), GSI / 'image/mkgsi.sh', self.google(), out, self.machine(), DARWIN_DEBUG='1')
        self.assertIn('/system/bin/darwin-klog -s -p -m /data/local/tmp/darwin/boot.log -f ', self.image(out)[0]['/system/etc/init/darwin.rc'])

    # ---- the last layer over the others' directories, as build.sh runs it

    def test_the_image_layer(self):
        self.fakes()
        base = self.google()
        # (the check of layer 0 looks for ext4's magic, which a JSON file has not: this layer asks only for the others')
        said = self.build('image', ok=False, GSI_BASE=str(base))
        self.assertIn('darwin-launcher, of the host layer', said)
        for layer, f, *_, need in table():
            if need in ('must', 'image'):
                d = self.tmp / 'out' / f'{LAYERS.index(layer)}-{layer}'
                d.mkdir(parents=True, exist_ok=True)
                (d / f).write_text('bytes of ' + f)
        self.assertEqual(self.build('list', GSI_GPU='none').count('[ ]'), 3, 'the base, optional darwin-place, and the image alone are left')
        self.build('image', GSI_BASE=str(base))
        out = self.tmp / 'out/5-image/darwin-gsi.img'
        self.assertEqual(self.image(out)[0]['/system/darwin/kernel'], 'bytes of kernel')
        self.assertRegex(Path(f'{out}.sha256').read_text(), r'^[0-9a-f]{64}  darwin-gsi.img\n$')
        key = self.tmp / 'out/avb.pem'
        self.assertEqual(key.stat().st_mode & 0o777, 0o600)
        # a second build has the same key, and so the same salt
        kept = key.read_bytes()
        self.build('image', GSI_BASE=str(base))
        self.assertEqual(key.read_bytes(), kept)


if __name__ == '__main__':
    unittest.main()
