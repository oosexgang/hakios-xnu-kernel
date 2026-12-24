#!/usr/bin/env python3
"""Every header the build makes, from the data and the configuration it is made of -- one place, as Linux's and
Android's gen_headers are:

  tools/gen_headers.py [--out DIR] [--devices DIR] [FRAGMENT...]
      into DIR (build/boards): the board tables of the device packages that are there (tools/boards.py gen:
      board_table.h for the kernel, platforms.h for the loader, user_boards.h for user space) and the kernel's
      configuration (tools/kconfig.py: kconfig.h, of FRAGMENT..., else of KCONFIG_FRAGMENTS, else every default).
      makedefs/build.sh, the loader's build and the tests run this.

A header is written only when it differs from what is there: a build with the same boards and configuration
recompiles nothing for it.
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))

import kconfig  # noqa: E402


def write(path, text):
    """TEXT into PATH, only when it differs: whether it was written"""
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_file() and path.read_text() == text:
        return False
    path.write_text(text)
    return True


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--out')
    parser.add_argument('--devices', help='the device packages\' directory, as tools/boards.py --devices')
    parser.add_argument('fragments', nargs='*')
    options = parser.parse_args(argv)
    out = Path(options.out or ROOT / 'build/boards')
    arguments = (['--devices', options.devices] if options.devices else []) + ['gen', '--out', str(out)]
    code = subprocess.run([sys.executable, str(ROOT / 'tools/boards.py'), *arguments]).returncode
    if code:
        return code
    try:
        configuration = kconfig.Kconfig()
        values, warnings, paths = kconfig.configuration(configuration, options.fragments)
    except kconfig.KconfigError as error:
        print(f'gen_headers: {error}', file=sys.stderr)
        return 2
    for warning in warnings:
        print(f'gen_headers: kconfig: {warning}', file=sys.stderr)
    written = write(out / 'kconfig.h', kconfig.header(configuration, values, paths))
    print(f'gen_headers: {out}/kconfig.h: {sum(values.values())} of {len(values)} symbols on '
          f'({", ".join(p.stem for p in paths) or "every default"}){"" if written else ", as it was"}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
