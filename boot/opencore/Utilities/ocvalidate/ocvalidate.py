#!/usr/bin/env python3
"""ocvalidate: a config.plist, or a whole EFI folder, checked as HackiOS OpenCore reads it.

  python3 Utilities/ocvalidate/ocvalidate.py EFI/OC/config.plist     the config alone: every key, its type, its value
  python3 Utilities/ocvalidate/ocvalidate.py EFI                     the config and the files it names

Errors stop a boot; warnings do not. The exit code is the number of errors (0: ready).
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from Library import __version__  # noqa: E402
from Library import OcConfigurationLib as C  # noqa: E402


def main(argv: list[str]) -> int:
    if len(argv) != 1 or argv[0] in ('-h', '--help'):
        print(__doc__.strip())
        return 0 if argv else 1
    target = Path(argv[0])
    print(f'ocvalidate (HackiOS OpenCore {__version__})')
    if target.is_dir():
        errors, warnings = C.validate(target)
    else:
        try:
            config = C.read(target)
        except C.ConfigError as error:
            print(f'ERROR   {error}')
            print(f'Completed validating {target}. Found 1 error(s) and 0 warning(s).')
            return 1
        errors, warnings = C.check_config(config)
        efi = target.resolve().parents[1]             # (EFI/OC/config.plist: its files, when it is in a folder)
        whole: list[str] = []
        C.check_schema(config, C.SCHEMA, '', whole, [])
        if not whole and target.resolve() == (efi / C.CONFIG).resolve() and (efi / C.LOADER).parent.is_dir():
            more_errors, more_warnings = C.check_files(efi, C.with_failsafes(config, C.SCHEMA))
            errors, warnings = errors + more_errors, warnings + more_warnings
    for line in errors:
        print(f'ERROR   {line}')
    for line in warnings:
        print(f'warning {line}')
    print(f'Completed validating {target}. Found {len(errors)} error(s) and {len(warnings)} warning(s).')
    return min(len(errors), 125)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
