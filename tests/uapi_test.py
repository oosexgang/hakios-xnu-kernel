#!/usr/bin/env python3
"""bsd/sys/board/uapi: the headers a program and the kernel share. Each stands without the kernel, in C and in C++, and
says nothing that only the kernel can use; and the layout of what goes between the two is the one written down here: the
programs on a phone were built before the kernel that reads their records, so a change of it is a change of both."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UAPI = ROOT / 'bsd/sys/board/uapi'
HEADERS = sorted(UAPI.glob('*.h'))

# (what a Darwin header has and a Linux machine's compiler does not)
SHIMS = {'sys/ioccom.h': '#include <sys/ioctl.h>\n'}

# structure: its size in bytes
LAYOUT = {
    'darwin_touch': 24,
    'darwin_hid_record': 24,
    'darwin_audio_volume': 8,
    'darwin_camera_frame': 120,
    'darwin_camera_command': 24,
    'darwin_motion_sample': 40,
    'darwin_motion': 320,
    'darwin_motion_ring': 5408,
    'msm_timespec': 16,
    'msm_param': 24,
    'msm_gem_new': 16,
    'msm_gem_info': 24,
    'msm_gem_cpu_prep': 24,
    'msm_gem_submit_cmd': 32,
    'msm_gem_submit_bo': 16,
    'msm_gem_submit': 72,
    'msm_wait_fence': 32,
    'msm_gem_madvise': 12,
    'msm_submitqueue': 12,
    'msm_submitqueue_query': 24,
    'drm_gem_close': 8,
    'darwin_sms_message': 184,
    'darwin_sms_request': 184,
    'darwin_sms_answer': 24,
    'darwin_call': 44,
    'darwin_calls': 372,
    'darwin_user_memory': 24,
    'darwin_host': 24,
    'darwin_surface': 40,
    'darwin_show': 24,
    'darwin_promise': 8,
    'darwin_boot_progress': 8,
    'darwin_worked': 40,
    'darwin_motion_wait': 40,
}


def compiled(text, language, include=UAPI):
    with tempfile.TemporaryDirectory() as shims:
        for name, shim in SHIMS.items():
            path = Path(shims) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(shim)
        done = subprocess.run(['cc', '-fsyntax-only', '-Wall', '-Werror', '-x', language, '-std=gnu11' if language == 'c' else '-std=gnu++17',
                               '-I', str(include), '-idirafter', shims, '-'], input=text, capture_output=True, text=True)
    return done.returncode, done.stderr


class Uapi(unittest.TestCase):
    def test_there_are_some(self):
        self.assertGreaterEqual(len(HEADERS), 5)

    def test_each_stands_alone(self):
        # (nothing is included for it: one that uses uint32_t is to include <stdint.h> itself)
        for header in HEADERS:
            for language in ('c', 'c++'):
                code, said = compiled(f'#include <{header.name}>\n#include <{header.name}>\n', language)
                self.assertEqual(code, 0, f'{header.name} as {language}: {said}')

    def test_one_that_does_not_is_found(self):
        with tempfile.TemporaryDirectory() as bad:
            (Path(bad) / 'bad.h').write_text('struct bad { uint32_t x; };\n')
            self.assertNotEqual(compiled('#include <bad.h>\n', 'c', bad)[0], 0)

    def test_nothing_of_the_kernels(self):
        for header in HEADERS:
            text = re.sub(r'/\*.*?\*/', '', header.read_text(), flags=re.S)
            self.assertNotRegex(text, r'\bKERNEL\b', f'{header.name}: what is the kernel\'s goes into bsd/sys/board/{header.name}')
            self.assertNotRegex(text, r'^\w[^;{}]*\([^;{}]*\)\s*;', f'{header.name}: a function nobody in user space can call')

    def test_the_layout(self):
        named = {name for header in HEADERS for name in re.findall(r'^struct (\w+) \{', header.read_text(), re.M)}
        self.assertEqual(named, set(LAYOUT), 'a structure without its size here, or one that is gone')
        text = ''.join(f'#include <{header.name}>\n' for header in HEADERS)
        text += ''.join(f'_Static_assert(sizeof(struct {name}) == {size}, "struct {name}");\n' for name, size in LAYOUT.items())
        code, said = compiled(text, 'c')
        self.assertEqual(code, 0, said)

    def test_the_kernels_header_has_the_programs_in_it(self):
        for header in HEADERS:
            kernel = ROOT / 'bsd/sys/board' / header.name
            if kernel.is_file():
                self.assertIn(f'#include <sys/board/uapi/{header.name}>', kernel.read_text(), kernel)

    def test_no_copies(self):
        # a program takes these with -I bsd/sys (or by path); a structure written again elsewhere goes its own way unnoticed
        for directory in ('userland', 'bsd/dev/board', 'graphics'):
            for path in (ROOT / directory).rglob('*'):
                if path.suffix not in ('.c', '.h', '.m', '.mm', '.cpp') or not path.is_file():
                    continue
                for name in re.findall(r'^struct (darwin_\w+) \{', path.read_text(errors='replace'), re.M):
                    self.assertNotIn(name, LAYOUT, f'{path.relative_to(ROOT)} has a struct {name} of its own')


if __name__ == '__main__':
    unittest.main()
