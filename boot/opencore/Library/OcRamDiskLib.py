"""The RAM disk HackiOS boots into when the EFI carries no Darwin (EFI/OC/RamDisk/root.img): OpenCore's own
/sbin/launchd (Platform/OpenLaunchd/OpenLaunchd.c, on top of the HackiOS checkout's tools/qemu-init shell) and what it
reads at the start:

  /etc/opencore/picker    "SHOW TIMEOUT AUXILIARY": Misc > Boot > ShowPicker, Timeout, HideAuxiliary turned over
  /etc/opencore/version   OpenCore's version, for the picker's title
  /etc/opencore/screen    "COLUMNS ROWS": the console's size in characters (Misc > Boot > Screen; XNU draws 8 x 16 pixel
                          characters)
  /etc/opencore/startup   the commands run at the start (Misc > Tools, or what opencore shell sends)

The launchd is built once (clang and ld64.lld) into EFI/OC/RamDisk/launchd; the image is made again from it at every
change, with Python alone (the HackiOS checkout's tools/apfs/mkapfs.py).
"""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
from pathlib import Path

from . import __version__
from . import OcConfigurationLib as config_lib
from .OcHakiosLib import find, first, python312

HERE = Path(__file__).resolve().parents[1]
INIT = HERE / 'Platform/OpenLaunchd/OpenLaunchd.c'
CFLAGS = ['-target', 'arm64-apple-darwin', '-O2', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
          '-Wall', '-Wextra']


class RootError(RuntimeError):
    pass



def build_launchd(hakios: Path, out: Path) -> Path:
    """OpenCore's /sbin/launchd, a static arm64 program the kernel runs without dyld."""
    sources = hakios / 'tools/qemu-init'
    clang = first('/opt/homebrew/opt/llvm/bin/clang', '/usr/local/opt/llvm/bin/clang', 'clang')
    lld = first('ld64.lld', '/opt/homebrew/opt/lld/bin/ld64.lld', '/opt/homebrew/opt/llvm/bin/ld64.lld', '/opt/homebrew/bin/ld64.lld')
    python = python312()
    if not (sources / 'main.c').is_file():
        raise RootError(f'{hakios}: no tools/qemu-init (a HackiOS kernel checkout is needed: --hakios DIR)')
    if not clang or not lld or not python:
        raise RootError('building launchd needs clang, ld64.lld and Python 3.12 (brew install llvm lld python@3.12; '
                        'sudo apt install clang lld python3)')
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        objects = []
        env = dict(os.environ, IPHONEOS_DEPLOYMENT_TARGET='16.5')
        for source in sorted(sources.glob('*.c')) + [INIT]:
            if source.name == 'main.c':
                continue                       # (OpenLaunchd.c takes it in whole)
            obj = work / (source.stem + '.o')
            done = subprocess.run([clang, *CFLAGS, f'-I{sources}', '-c', str(source), '-o', str(obj)], env=env,
                                  capture_output=True, text=True)
            if done.returncode:
                raise RootError(f'{source.name} did not compile:\n{done.stderr[-1500:]}')
            objects.append(str(obj))
        linked = work / 'launchd.lld'
        done = subprocess.run([lld, '-arch', 'arm64', '-platform_version', '2', '16.5', '16.5', '-e', '_start',
                               '-no_adhoc_codesign', '-no_fixup_chains', '-o', str(linked), *objects],
                              capture_output=True, text=True)
        if done.returncode:
            raise RootError(f'launchd did not link:\n{done.stderr[-1500:]}')
        out.parent.mkdir(parents=True, exist_ok=True)
        done = subprocess.run([python, str(hakios / 'makedefs/host/llvm/place-kernel.py'), '--program', str(linked),
                               str(out)], capture_output=True, text=True)
        if done.returncode or not out.is_file():
            raise RootError(f'launchd was not placed:\n{(done.stderr or done.stdout)[-1500:]}')
    out.chmod(0o755)
    return out


def build_image(hakios: Path, launchd: Path, out: Path, screen: tuple[int, int] | None, startup: str,
                picker: tuple[bool, int, bool] = (True, 5, False)) -> Path:
    """The RAM disk: launchd, /dev, and what it reads at the start. PICKER: (ShowPicker, Timeout, HideAuxiliary)."""
    python = python312()
    mkapfs = hakios / 'tools/apfs/mkapfs.py'
    if not python or not mkapfs.is_file():
        raise RootError('making the RAM disk needs Python 3.12 and a HackiOS checkout (tools/apfs/mkapfs.py)')
    with tempfile.TemporaryDirectory() as work:
        root = Path(work) / 'root'
        for directory in ('sbin', 'dev', 'etc/opencore', 'mnt', 'tmp'):
            (root / directory).mkdir(parents=True)
        shutil.copy2(launchd, root / 'sbin/launchd')
        (root / 'sbin/launchd').chmod(0o755)
        (root / 'etc/motd').write_text('HackiOS OpenCore: the small root. help lists the commands.\n')
        show, timeout, hide = picker
        (root / 'etc/opencore/picker').write_text(f'{int(bool(show))} {max(0, int(timeout))} {int(not hide)}\n')
        (root / 'etc/opencore/version').write_text(__version__ + '\n')
        if screen:
            (root / 'etc/opencore/screen').write_text(f'{screen[0]} {screen[1]}\n')
        (root / 'etc/opencore/startup').write_text(startup)
        out.parent.mkdir(parents=True, exist_ok=True)
        if out.exists():
            out.unlink()
        done = subprocess.run([python, str(mkapfs), '-o', str(out), f'Root={root}'], capture_output=True, text=True)
        if done.returncode or not out.is_file():
            raise RootError(f'the RAM disk was not made:\n{(done.stderr or done.stdout)[-1500:]}')
    return out


def screen_of(width: int | None, height: int | None, scale: int = 1) -> tuple[int, int] | None:
    """The console in characters: XNU's font is 8 x 16 pixels, SCALE times that with console_scale."""
    if not width or not height:
        return None
    return width // (8 * scale), height // (16 * scale)


STARTUP = """# HackiOS OpenCore: commands the phone runs at every start, one a line, before its shell (Misc > Tools).
# The shell's commands: help lists them (ls, cd, cat, ps, df, mount, dmesg, sysctl, ioreg, ...).
# After a change: opencore root EFI (the RAM disk made again), then opencore boot EFI.
ls /
df
ps
"""


def make(efi: Path, hakios: Path | None, startup: str | None = None, say=print, search: bool = True) -> Path | None:
    """Kernel > RamDisk, made from the launchd (built once) and the config's picker, screen and startup commands
    (STARTUP: other commands, for this once, as opencore shell sends them: then no picker, the commands at once).
    None when it cannot be made here."""
    hakios = find(hakios) if search else hakios
    config = config_lib.load(efi)
    boot = config['Misc']['Boot']
    launchd = efi / config_lib.LAUNCHD
    image = efi / config['Kernel']['RamDisk']
    if hakios is None:
        say('  note: no HackiOS checkout: the RAM disk is not made (--hakios DIR)')
        return None
    try:
        # (HackiOS's shell, which launchd takes in whole, counts too: a newer one there makes launchd again)
        sources = [f for f in INIT.parent.iterdir() if f.is_file()]
        if (hakios / 'tools/qemu-init').is_dir():
            sources += [f for f in (hakios / 'tools/qemu-init').iterdir() if f.is_file()]
        newest = max(f.stat().st_mtime for f in sources)
        if not launchd.is_file() or launchd.stat().st_mtime < newest:
            build_launchd(hakios, launchd)
            say(f'  launchd built: {launchd}')
        screen = boot.get('Screen', {})
        size = (screen['Columns'], screen['Rows']) if screen.get('Columns') and screen.get('Rows') else None
        build_image(hakios, launchd, image, size, startup if startup is not None else startup_of(efi, config),
                    picker_of(config, startup is None))
    except RootError as error:
        say(f'  note: the RAM disk was not made: {error}')
        return None
    config_lib.refresh_files(efi)
    return image


def startup_of(efi: Path, config: dict) -> str:
    """The commands of Misc > Tools' enabled scripts, one after the other."""
    texts = [(efi / path).read_text() for path in config_lib.startup_scripts(config) if (efi / path).is_file()]
    # (each ends its own last line: one script's last command never runs into the next's first)
    return ''.join(t if t.endswith('\n') or not t else t + '\n' for t in texts)


def picker_of(config: dict, show: bool = True) -> tuple[bool, int, bool]:
    """Misc > Boot's ShowPicker, Timeout and HideAuxiliary; SHOW false: no picker whatever the config says."""
    boot = config['Misc']['Boot']
    return bool(boot['ShowPicker']) and show, boot['Timeout'], bool(boot['HideAuxiliary'])
