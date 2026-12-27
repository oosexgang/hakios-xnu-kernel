#!/usr/bin/env python3
"""The repository's own checks, checked: tools/check-links.py finds a link and a path that lead nowhere
and nothing else, tools/check-patches.py a hunk that does not count its lines."""
import contextlib
import importlib.util
import io
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def tool(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), ROOT / 'tools' / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Sandbox(unittest.TestCase):
    """A small repository of its own, which the tool is pointed at."""

    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        subprocess.run(['git', 'init', '-q', str(self.dir)], check=True)

    def tearDown(self):
        shutil.rmtree(self.dir)

    def write(self, name, text):
        path = self.dir / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        subprocess.run(['git', '-C', str(self.dir), 'add', name], check=True)

    def run_tool(self, module, *arguments):
        said, complained = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(said), contextlib.redirect_stderr(complained):
            code = module.main(*arguments)
        return code, said.getvalue(), complained.getvalue()


class Links(Sandbox):
    def setUp(self):
        super().setUp()
        self.links = tool('check-links')
        self.links.ROOT = self.dir
        self.write('docs/guide.md', 'A guide.\n')
        self.write('tools/thing.py', '')

    def test_what_is_there_passes(self):
        self.write('README.md', 'See [the guide](docs/guide.md#part), `tools/thing.py` and `doc/`.\n'
                                'Elsewhere: [a site](https://example.org), [above](#top), `some/other/path`.\n')
        code, said, complained = self.run_tool(self.links)
        self.assertEqual((code, complained), (0, ''))
        self.assertIn('2 documents, ok', said)

    def test_a_link_that_leads_nowhere_is_named_with_its_line(self):
        self.write('README.md', 'Fine.\nSee [the guide](docs/gone.md).\n')
        code, _, complained = self.run_tool(self.links)
        self.assertEqual(code, 1)
        self.assertIn('README.md:2: link to docs/gone.md, which is not there', complained)

    def test_links_are_relative_to_the_document(self):
        self.write('docs/other.md', '[up](../README.md) and [beside](guide.md), not [this](docs/guide.md).\n')
        self.write('README.md', 'x\n')
        code, _, complained = self.run_tool(self.links)
        self.assertEqual(code, 1)
        self.assertEqual(complained.count('\n'), 1, complained)
        self.assertIn('docs/other.md:1: link to docs/guide.md', complained)

    def test_a_path_in_backticks_must_exist(self):
        self.write('README.md', 'Run `tools/gone.py`, not `tools/thing.py`.\n')
        code, _, complained = self.run_tool(self.links)
        self.assertEqual(code, 1)
        self.assertIn('README.md:1: `tools/gone.py` is not in the repository', complained)
        self.assertNotIn('thing.py', complained)

    def test_what_the_builds_make_may_be_named_before_it_is_made(self):
        # (what .gitignore keeps out at a place of its own: a fresh checkout, or a release's tree, has none of it yet)
        self.write('.gitignore', '/tools/made.h\n/tools/out/\n/tools/fw-*/\n*.o\n')
        self.write('README.md', '`tools/made.h`, `tools/out/x.bin`, `tools/fw-bt/`; not `tools/other.h`, nor `tools/a.o`\n')
        code, _, complained = self.run_tool(self.links)
        self.assertEqual(code, 1)
        self.assertNotIn('made.h', complained)
        self.assertNotIn('x.bin', complained)
        self.assertNotIn('fw-bt', complained)
        self.assertIn('`tools/other.h` is not in the repository', complained)
        self.assertIn('`tools/a.o` is not in the repository', complained, 'a pattern of no place of its own is no path')

    def test_placeholders_and_patterns_are_not_paths(self):
        self.write('README.md', '`pexpert/boards/NAME/board.dts`, `docs/NAME.md`, `makedefs/patches/*.patch`, `tools/...`\n')
        self.assertEqual(self.run_tool(self.links)[0], 0)

    def test_paths_of_the_old_layout_may_be_named_between_the_marks(self):
        self.write('README.md', '<!-- paths of the old layout -->\n`tools/moved.py` became `tools/thing.py`; '
                                '[but links](docs/gone.md) are checked.\n<!-- end -->\n`tools/moved.py`\n')
        code, _, complained = self.run_tool(self.links)
        self.assertEqual(code, 1)
        self.assertIn('README.md:2: link to docs/gone.md', complained)
        self.assertNotIn('README.md:2: `tools/moved.py`', complained)
        self.assertIn('README.md:4: `tools/moved.py` is not in the repository', complained)

    def test_a_file_of_ours_is_named_by_its_path_here(self):
        self.write('makedefs/lib.sh', 'OVERLAY_PLACES=(\n\t"bsd/dev/board/power:bsd/dev/board"\n)\n')
        self.write('bsd/dev/board/power/thermal.c', '')
        self.write('README.md', '`bsd/dev/board/thermal.c`\n`bsd/kern/kern_exec.c`, `bsd/dev/board/made.h`\n'
                                '`bsd/dev/board/power/thermal.c`, in the tree `bsd/dev/board/thermal.c`\n')
        code, _, complained = self.run_tool(self.links)
        self.assertEqual(code, 1)
        self.assertEqual(complained, 'README.md:1: `bsd/dev/board/thermal.c` is `bsd/dev/board/power/thermal.c` in the repository\n')


class Patches(unittest.TestCase):
    """tools/check-patches.py: a hunk's header counts the hunk's lines."""
    GOOD = ('diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1,2 +1,3 @@ where\n one\n+new\n two\n@@ -9 +10 @@\n-old\n+newer\n'
            '\\ No newline at end of file\ndiff --git a/g b/g\n--- a/g\n+++ b/g\n@@ -0,0 +1,2 @@\n+-- a line\n+++ another\n')

    def test_a_patch_that_counts_its_lines_is_fine(self):
        self.assertEqual(tool('check-patches').problems(self.GOOD), [])

    def test_a_line_more_than_the_header_says_is_found(self):
        # (what a merge of two branches leaves that each added one line to the same hunk)
        text = self.GOOD.replace('+new\n', '+new\n+from the other branch\n')
        self.assertEqual(tool('check-patches').problems(text), [(4, 'the hunk says -2 +3 lines and has -2 +4')])

    def test_so_is_one_that_is_missing(self):
        text = self.GOOD.replace(' two\n', '')
        self.assertEqual(tool('check-patches').problems(text), [(4, 'the hunk says -2 +3 lines and has -1 +2')])


class Repository(unittest.TestCase):
    def test_the_readmes_name_the_release_the_kernel_is_made_from(self):
        tag = re.search(r'(?m)^UPSTREAM_TAG=xnu-(\S+)$', (ROOT / 'makedefs/UPSTREAM').read_text())[1]
        self.assertIn(f'xnu-{tag}', (ROOT / 'README.md').read_text(), "README.md names another release")

    def test_the_loader_is_its_parts_and_its_readme_names_each(self):
        # every file of boot/loader/src is included by loader.c once, and has its row in the README's table
        unit = (ROOT / 'boot/loader/loader.c').read_text()
        readme = (ROOT / 'boot/loader/README.md').read_text()
        included = re.findall(r'(?m)^#include "src/([\w.]+)"', unit)
        there = sorted(path.name for path in (ROOT / 'boot/loader/src').iterdir())
        self.assertEqual(sorted(included), there)
        self.assertEqual(len(included), len(set(included)))
        for name in included:
            self.assertIn(f'| `src/{name}` |', readme, f'boot/loader/README.md has no row for src/{name}')
            first = (ROOT / 'boot/loader/src' / name).read_text().split('\n')[0]
            self.assertTrue(first.startswith('/* Part of the loader (included by loader.c, not compiled alone): '), name)
        self.assertEqual(len(re.findall(r'(?m)^\| `src/', readme)), len(included) + 1)     # (and the row of src/ itself)
        # the drivers' list: every start function it calls is called once (under its if (CONFIG_...) or not)
        calls = re.findall(r'(?m)^\t+(\w+_(?:init|start))\(\);', (ROOT / 'bsd/dev/board/core/drivers.c').read_text())
        self.assertGreater(len(calls), 20)
        self.assertEqual(len(calls), len(set(calls)))

    def test_what_the_loader_and_the_kernel_share_is_written_the_same_in_both(self):
        # The loader and the kernel are built apart and talk through pages of memory: the storage's
        # requests, the battery's state. Each side has its own copy of the page's layout and of the
        # constants; a copy that drifts is found here and not on a phone.
        def sources(*patterns):
            return [path for pattern in patterns for path in sorted(ROOT.glob(pattern))]

        def defines(paths):
            found = {}
            for path in paths:
                for name, value in re.findall(r'(?m)^#define[ \t]+(\w+)[ \t]+(.+?)[ \t]*(?:/\*.*)?$', path.read_text()):
                    found.setdefault(name, re.sub(r'\s+', ' ', value))
            return found

        def structures(paths):
            found = {}
            for path in paths:
                for name, body in re.findall(r'(?ms)^struct (\w+) \{\n(.*?)^\}', path.read_text()):
                    fields = []
                    for declaration in re.sub(r'/\*.*?\*/', '', body, flags=re.S).split(';'):
                        words = declaration.split()
                        if not words:
                            continue
                        # "int32_t a, b" is two fields of one type; a field's own "*" or "[n]" stays with its name
                        first = len(words) - 1 - sum(1 for word in words[:-1] if word.endswith(','))
                        kind = ' '.join(words[:first])
                        fields += [(kind, name.rstrip(',')) for name in words[first:]]
                    found.setdefault(name, fields)
            return found

        loader = sources('boot/loader/src/*.c', 'boot/loader/src/*.h')
        kernel = sources('bsd/dev/board/*/*.c', 'bsd/dev/board/*/*.h', 'bsd/sys/board/*.h', 'bsd/sys/board/uapi/*.h',
                         'osfmk/arm64/*.c', 'osfmk/arm64/*.h')
        ours, theirs = defines(loader), defines(kernel)
        both = sorted(set(ours) & set(theirs))
        self.assertGreater(len(both), 15)                               # (the two pages' and the firmware calls')
        for name in both:
            self.assertEqual(ours[name], theirs[name], f'{name} is not the same in the loader and in the kernel')
        for name in ('BLOCK_MAGIC', 'BLOCK_VERSION', 'LOADER_BATTERY_MAGIC', 'LOADER_BATTERY_VERSION'):
            self.assertIn(name, both)
        # the block from which the kernel may write into the port's partition is no number in either: both
        # take it from the board's file, and the kernel refuses a loader whose value is not its own
        self.assertEqual(ours['BLOCK_WRITE_FIRST'], '(PLAT->own.write_first)')
        self.assertIn('darwin_board()->storage.write_first', theirs['UFS_WRITE_FIRST'])
        ufs = (ROOT / 'bsd/dev/board/storage/ufs.c').read_text()
        self.assertIn('ufs_page->write_first != UFS_WRITE_FIRST', ufs)
        for path in loader + [ROOT / 'bsd/dev/board/storage/ufs.c']:
            self.assertIsNone(re.search(r'2042368|25374720|30617594|7c3457ef|fd6854ad', path.read_text()),
                              f'{path.name} has a number of one phone\'s partition')
        ours, theirs = structures(loader), structures(kernel)
        for name in ('loader_block', 'loader_block_part', 'loader_battery'):
            self.assertIn(name, ours)
            self.assertIn(name, theirs)
            self.assertGreater(len(ours[name]), 4)
            self.assertEqual(ours[name], theirs[name], f'struct {name} is not the same in the loader and in the kernel')

    def test_the_loader_writes_to_storage_where_its_readme_says_and_nowhere_else(self):
        places = {}
        for path in sorted((ROOT / 'boot/loader').rglob('*.[ch]')):
            count = len(re.findall(r'->write_blocks\(', path.read_text()))
            if count:
                places[path.relative_to(ROOT / 'boot/loader').as_posix()] = count
        self.assertEqual(places, {'src/logstore.c': 1, 'src/dsu_write.c': 1, 'src/ufs_service.c': 1})
        section = (ROOT / 'boot/loader/README.md').read_text().split('## What it writes to the phone\'s storage')[1]
        for place in places:
            self.assertIn(f'`{place}`', section, f'boot/loader/README.md does not say that {place} writes to the storage')

    def test_no_driver_has_an_address_of_a_chip(self):
        # Where a block of the SoC is comes from the board's data: a driver that names an address is one
        # phone's. (Offsets inside a block, which are the block's own, are not addresses of a chip.)
        named = []
        for path in sorted((ROOT / 'bsd/dev/board/core').glob('*.[ch]')):
            text = path.read_text()
            named += [f'{path.name}: {line.strip()}' for line in text.split('\n')
                      if re.search(r'#define\s+\w*(PHYS|_PA|_BASE)\s+\(?0x[0-9a-fA-F]{6,}', line) or
                      re.search(r'ml_io_map(_wcomb)?\(\s*0x', line)]
        self.assertEqual(named, [])

    def test_every_barrier_tells_the_compiler_it_touches_memory(self):
        # a volatile asm without a "memory" clobber is not ordered against the loads and stores around it: a
        # barrier or a cache instruction without one may end up on the wrong side of what it was to separate
        barrier = re.compile(r'__asm__\s+(?:__volatile__|volatile)\s*\(\s*"\s*(dsb|dmb|isb|dc\s)[^;]*?\)\s*;', re.S)
        wrong = []
        kernel_dirs = [ROOT / d for d in ('bsd/kern', 'osfmk/arm64', 'osfmk/minicrypto', 'bsd/miscfs')]
        for path in sorted([p for d in kernel_dirs for p in d.rglob('*.[ch]')] + [p for d in kernel_dirs for p in d.rglob('*.cpp')] +
                           list((ROOT / 'boot/loader').rglob('*.[ch]'))):
            text = path.read_text(errors='replace')
            for found in barrier.finditer(text):
                if '"memory"' not in found.group(0):
                    wrong.append(f'{path.relative_to(ROOT)}:{text.count(chr(10), 0, found.start()) + 1}: {found.group(0)[:60]}')
        self.assertEqual(wrong, [], 'barriers without a "memory" clobber')

    def test_the_pictures_are_pictures_and_nothing_else(self):
        pictures = sorted((ROOT / 'doc/assets').glob('*.svg'))
        self.assertIn('boot-chain.svg', [path.name for path in pictures])
        for path in pictures:
            text = path.read_text().replace('http://www.w3.org/2000/svg', '')
            for unwanted in ('<script', 'href=', '<image', 'http://', 'https://'):
                self.assertNotIn(unwanted, text, path.name)

    def test_the_loader_writes_the_boot_line_the_kernel_reads(self):
        # boot_args is written by the loader (src/xnu.h) and read by the kernel through boot.h (makedefs/patches/0002). The
        # line's length moves bootFlags and memSizeActual: when the two disagree the kernel sizes its memory
        # from whatever lies past what the loader wrote, and panics in its first second.
        # (The patch's hunk of arm64/boot.h: the length as it leaves it -- a changed line, or, where the patch keeps
        # xnu's own 1024, the unchanged line it shows around its comment.)
        loader = re.findall(r'(?m)^#define BOOT_LINE_LENGTH (\d+)$', (ROOT / 'boot/loader/src/xnu.h').read_text())
        patch = (ROOT / 'makedefs/patches/0002-platform-arm64.patch').read_text()
        hunk = patch[patch.index('+++ b/pexpert/pexpert/arm64/boot.h'):].split('\ndiff --git ')[0]
        kernel = re.findall(r'(?m)^[+ ]#define BOOT_LINE_LENGTH (\d+)$', hunk)
        self.assertEqual(len(loader), 1, 'boot/loader/src/xnu.h defines BOOT_LINE_LENGTH once')
        self.assertEqual(len(kernel), 1, 'the patch leaves boot.h one BOOT_LINE_LENGTH')
        self.assertEqual(loader, kernel, 'the loader and the kernel disagree on the length of the boot line')

    def test_every_defconfig_reads_and_names_arguments_that_are_read(self):
        # SETUP/configs: each defconfig gives a line of arguments, its includes found, and each argument is one
        # the kernel reads (doc/boot/boot-args.md) or Darwin's side of ours does (its sources say "NAME=")
        defconfig = tool('defconfig')
        documented = set(re.findall(r'(?m)^\| `([^`]+)` \|', (ROOT / 'doc/boot/boot-args.md').read_text()))
        darwin_side = '\n'.join(p.read_text(errors='replace') for d in ('gpu/metal', 'gpu/core', 'gpu/cpu', 'gpu/adreno')
                                for p in (ROOT / d).rglob('*') if p.suffix in ('.c', '.cpp', '.m', '.h') and p.is_file())
        # (and the loader takes some for itself before the kernel starts: its sources look for "NAME=" too)
        loader_side = '\n'.join(p.read_text(errors='replace') for p in (ROOT / 'boot/loader/src').rglob('*.c'))
        configs = sorted((ROOT / 'SETUP/configs').glob('*_defconfig'))
        self.assertGreater(len(configs), 3)
        for path in configs:
            arguments = defconfig.arguments(path.name[:-len('_defconfig')])
            self.assertTrue(arguments, path.name)
            for argument in arguments.values():
                name = argument.split('=', 1)[0]
                # (XNU's own: the console on the screen, how many cores it starts; and Apple's launchd's)
                if name in ('-v', 'cpus', 'launchd_unsecure_cache'):
                    continue
                self.assertTrue(name in documented or f'{name}=' in darwin_side or f'"{name}="' in loader_side,
                                f'{path.name}: {name} is read by nothing here')

    def test_this_repository_passes_them(self):
        for name, arguments in (('check-links', []), ('check-patches', [])):
            done = subprocess.run([str(ROOT / 'tools' / f'{name}.py')] + arguments, capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)


if __name__ == '__main__':
    unittest.main()
