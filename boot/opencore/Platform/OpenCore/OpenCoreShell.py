"""opencore shell, exec, qemu: the phone's shell from this computer.

A batch of commands typed here becomes the RAM disk's startup commands; the phone is booted from RAM, runs them on its
screen between "--- opencore: begin ---" and "--- opencore: end ---", and comes back. The output is read from the log:
from Android's logdump partition with root (--via logdump), or over USB from the resident loader (--via usb).
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import time
from pathlib import Path

from Library import OcConfigurationLib as C, OcDuetLib, OcRamDiskLib
from Library.OcAdbLib import Device
from Library.OcHakiosLib import find, newer_bash

from .OpenCoreBoot import (fastboot, fetch_logdump, fits, keep_log, logs_of, pack, payload_of, run_resident,
                           to_bootloader)
from .OpenCoreUi import Stop, say, yes

ESCAPES = re.compile(r'\x1b\[[0-9;?]*[A-Za-z]|\x1b[78]|\r')
BEGIN, END = '--- opencore: begin ---', '--- opencore: end ---'
KERNEL_LINES = re.compile(r'^(GenericARMPE:|thermal:|tl: |backlight:|AppleKeyStore|IOKit|vm: |apfs: |'
                          r'memory: free \d|rtc: |ifnet_attach: |dlil_init: |zone_init: )')


def commands_output(log: str) -> str:
    """What the commands said: between launchd's own frame lines, without the screen's colours and moves."""
    clean = ESCAPES.sub('', log)
    begin = clean.rfind(BEGIN)
    if begin < 0:
        return ''
    end = clean.find(END, begin)
    body = clean[begin + len(BEGIN):end if end >= 0 else len(clean)]
    # (the kernel's own lines between them are not the commands')
    return '\n'.join(line for line in body.strip('\n').splitlines() if not KERNEL_LINES.match(line)) + \
        ('' if end >= 0 else '\n(the run ended before the last command finished)')


def wait_for_android(device: Device, seconds: int = 420):
    deadline = time.time() + seconds
    while time.time() < deadline:
        if device.state() == 'android' and device.shell('getprop sys.boot_completed').strip() == '1':
            return
        time.sleep(5)
    raise Stop('The phone did not come back to Android: hold power 15 s')


def remote(device: Device, efi: Path, commands: list[str], via: str, secs: int, hakios: Path | None = None) -> str:
    """COMMANDS run on the phone, their output back: the RAM disk made with them as its startup commands, booted, and
    the log brought back."""
    config = C.load(efi)
    logs = logs_of(efi)
    if OcRamDiskLib.make(efi, hakios, '\n'.join(commands) + '\n', say=say) is None:
        raise Stop('The RAM disk could not be made with the commands (a HackiOS checkout is needed)')
    try:
        if via == 'usb':
            log = logs / time.strftime('shell-%Y%m%d-%H%M%S.log')
            run_resident(device, efi, secs, log)
            return log.read_text(errors='replace') if log.is_file() else ''
        image = pack(efi, logs / 'shell.img', [f'loader_return_after={secs}', f'epoch={int(time.time())}'])
        to_bootloader(device, config['Booter']['Fastboot']['Product'])
        fits(device, image)
        fastboot(device, ['boot', str(image)], 120, 'fastboot boot')
        say(f'  the phone runs them on its screen; it comes back to Android in about {secs + 60} s')
        time.sleep(secs)
        wait_for_android(device)
        text = fetch_logdump(device)
        keep_log(text, logs, 'shell')
        return text
    finally:
        OcRamDiskLib.make(efi, hakios, say=lambda text: None)      # (the RAM disk with its own startup again)


def shell(device: Device, efi: Path, ask, via: str, secs: int, given: list[str] | None = None,
          hakios: Path | None = None) -> int:
    name = C.load(efi)['PlatformInfo']['Phone']['Codename']
    if not yes(ask, f'Each batch of commands restarts the {name} into HackiOS from RAM and brings it back to Android'
                    + (' (the log read with root)' if via == 'logdump' else '') + '. Go on?'):
        say('Nothing was started.')
        return 0
    batches = [given] if given else None
    leaving = False
    if batches is None:
        say(f'\nThe {name}\'s shell, from here. Type its commands (help lists them); an empty line sends them, '
            '"exit" leaves.')
    while True:
        if leaving or (batches is not None and not batches):
            return 0
        if batches is not None:
            commands = batches.pop(0)
        else:
            commands = []
            while True:
                try:
                    line = ask(f'{name}> ' if not commands else '...> ').strip()
                except EOFError:
                    line = 'exit'
                if line in ('exit', 'quit'):
                    leaving = True              # (what was typed before it is still sent, then the shell ends)
                    break
                if not line:
                    break
                commands.append(line)
            if not commands:
                if leaving:
                    return 0
                continue
        say(f'  sending {len(commands)} command(s) to the {name}')
        output = commands_output(remote(device, efi, commands, via, secs, hakios))
        say('')
        for line in (output or '(nothing came back: the run ended before the commands)').splitlines():
            say(line)
        say('')


def qemu(efi: Path, screenshot: Path | None = None, typed: str | None = None, until: str | None = None,
         picker: bool = True, hakios: Path | None = None) -> int:
    """The EFI's kernel and RAM disk in QEMU's virt machine with HackiOS's tools/qemu-kernel.sh: the shell on this
    terminal (or, with --type, the commands typed and the screen kept as a picture; with --until, the screen once
    that text is seen). PICKER false: straight past the picker."""
    hakios = find(hakios)
    if hakios is None or not (hakios / 'tools/qemu-kernel.sh').is_file():
        raise Stop('No HackiOS checkout found with tools/qemu-kernel.sh (--hakios DIR)')
    config = C.load(efi)
    logs = logs_of(efi)
    logs.mkdir(parents=True, exist_ok=True)
    launchd = efi / C.LAUNCHD
    image = logs / 'qemu-root.img'
    try:
        if not launchd.is_file():
            OcRamDiskLib.make(efi, hakios, say=say)
        # QEMU's screen (HackiOS's ramfb): 1125 x 2048 pixels, 140 x 128 characters (70 x 64 at console_scale=2)
        scale = C.console_scale(C.boot_args(config))
        OcRamDiskLib.build_image(hakios, launchd, image, (140 // scale, 128 // scale),
                                 OcRamDiskLib.startup_of(efi, config) or OcRamDiskLib.STARTUP,
                                 OcRamDiskLib.picker_of(config, picker))
    except OcRamDiskLib.RootError as error:
        raise Stop(str(error))
    shims = logs / '.tools'
    shutil.rmtree(shims, ignore_errors=True)
    shims.mkdir()
    for name, candidates in (('timeout', ('gtimeout', 'timeout')), ('realpath', ('grealpath', 'realpath')),
                             ('python3', ('python3.14', 'python3.13', 'python3.12'))):
        found = next((shutil.which(c) for c in candidates if shutil.which(c)), None)
        if found:
            (shims / name).symlink_to(found)
    # (bash 4 or newer: macOS's own is 3.2, with which the script's empty arrays fail)
    bash = newer_bash()
    if bash is None:
        raise Stop('opencore qemu runs HackiOS\'s QEMU script, which needs bash 4 or newer (brew install bash)')
    args = [bash, str(hakios / 'tools/qemu-kernel.sh'), '--ramdisk', str(image),
            '--boot-args', 'rd=md0 console_screen=1 thermal=0' + (' console_scale=2' if scale == 2 else ''),
            '--log', str(logs / 'qemu.log')]
    if typed is not None or until:
        args += ['--until', until or 'opencore: end', '--seconds', '300']
        args += ['--type', typed + '\n'] if typed is not None else []
        if screenshot:
            args += ['--screen', str(screenshot)]
    else:
        args += ['--interactive']
    args.append(str(efi / config['Kernel']['Path']))
    extra = [d for d in ('/opt/homebrew/bin', '/usr/local/bin') if Path(d).is_dir()]
    env = dict(os.environ, PATH=os.pathsep.join([str(shims), *extra, os.environ.get('PATH', '')]))
    return subprocess.run(args, cwd=hakios, env=env).returncode


def qemu_duet(efi: Path, until: str | None = None, seconds: int = 300) -> int:
    """The phone's own boot, in QEMU: OpenDuet started as ABL starts it (QEMU's -kernel: an arm64 Linux image, the
    device tree in x0), with the EFI's payload behind it -- the loader, the kernel and the RAM disk the phone gets.
    Only the screen differs: QEMU's machine has none, so its log is the serial port, here."""
    config = C.load(efi)
    logs = logs_of(efi)
    logs.mkdir(parents=True, exist_ok=True)
    duet = efi / config['UEFI']['Driver']
    if not duet.is_file():
        raise Stop(f'{duet}: no OpenDuet (opencore build makes it)')
    qemu_bin = shutil.which('qemu-system-aarch64')
    if not qemu_bin:
        raise Stop('qemu-system-aarch64 is needed (brew install qemu / sudo apt install qemu-system-arm)')
    payload = payload_of(efi)
    image = logs / 'duet-qemu.img'
    image.write_bytes(OcDuetLib.configure(duet.read_bytes(), None, len(payload),
                                          payload_base=config['UEFI']['PayloadBase']) + payload)
    log = logs / 'duet-qemu.log'
    args = [qemu_bin, '-M', 'virt,gic-version=3', '-cpu', 'cortex-a76', '-m', '6G', '-accel', 'tcg,tb-size=384',
            '-kernel', str(image), '-display', 'none', '-no-reboot', '-monitor', 'none']
    if until is None:
        return subprocess.run(args + ['-serial', 'mon:stdio']).returncode
    log.write_bytes(b'')
    process = subprocess.Popen(args + ['-serial', f'file:{log}'])
    try:
        deadline = time.time() + seconds
        while time.time() < deadline and process.poll() is None:
            if until.encode() in log.read_bytes():
                say(f'  "{until}" seen after {seconds - int(deadline - time.time())} s; the log: {log}')
                return 0
            time.sleep(1)
        say(f'  "{until}" not seen' + ('' if process.poll() is None else ' (QEMU stopped)') + f'; the log: {log}; its end:')
        for line in ESCAPES.sub('', log.read_text(errors='replace')).splitlines()[-12:]:
            say('    ' + (line if len(line) <= 150 else line[:147] + '...'))
        return 1
    finally:
        process.kill()
