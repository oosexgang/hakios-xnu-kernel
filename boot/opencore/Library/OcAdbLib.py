"""The phone on USB: adb and fastboot, found wherever they are, every call bounded in time. Read-only on the phone."""
from __future__ import annotations

import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]


class DeviceError(RuntimeError):
    """Something the person has to do: said in one message."""


def tool_places() -> list[Path]:
    places = [HERE / 'platform-tools', HERE.parent / 'platform-tools']
    if os.environ.get('ANDROID_HOME'):
        places.append(Path(os.environ['ANDROID_HOME']) / 'platform-tools')
    if sys.platform == 'win32' and os.environ.get('LOCALAPPDATA'):
        places.append(Path(os.environ['LOCALAPPDATA']) / 'Android/Sdk/platform-tools')
    elif sys.platform == 'darwin':
        places += [Path.home() / 'Library/Android/sdk/platform-tools', Path('/opt/homebrew/bin'), Path('/usr/local/bin')]
    else:
        places.append(Path.home() / 'Android/Sdk/platform-tools')
    return places


def find_tool(name: str) -> str | None:
    found = shutil.which(name)
    for place in tool_places():
        found = found or shutil.which(name, path=str(place))
    return found


class Device:
    """adb/fastboot. A subclass in the tests plays the phone (run, raw)."""

    def __init__(self, serial: str | None = None):
        self.serial = serial
        self._tools: dict[str, str] = {}

    # --- the tools ---------------------------------------------------------------------------
    def tool(self, name: str) -> str:
        if name not in self._tools:
            found = find_tool(name)
            if not found:
                raise DeviceError(f'{name} is not installed. Get Google\'s platform-tools '
                                  '(https://developer.android.com/tools/releases/platform-tools), or run "opencore doctor"')
            self._tools[name] = found
        return self._tools[name]

    def has(self, name: str) -> bool:
        try:
            self.tool(name)
        except DeviceError:
            return False
        return True

    def _args(self, tool: str, args: list[str]) -> list[str]:
        serial = ['-s', self.serial] if self.serial else []
        return [self.tool(tool), *serial, *args]

    def run(self, tool: str, args: list[str], timeout: int = 20) -> tuple[int, str]:
        try:
            done = subprocess.run(self._args(tool, args), capture_output=True, text=True, errors='replace',
                                  timeout=timeout)
        except subprocess.TimeoutExpired:
            return 124, ''
        except OSError as error:                 # (the tool gone, or not a program this system runs)
            return 127, f'{tool}: {error.strerror or error}'
        return done.returncode, done.stdout + done.stderr

    def raw(self, args: list[str], timeout: int = 600) -> bytes:
        """adb's output as bytes (exec-out: no line ending conversion)."""
        try:
            done = subprocess.run(self._args('adb', args), capture_output=True, timeout=timeout)
        except (subprocess.TimeoutExpired, OSError):
            return b''
        return done.stdout if done.returncode == 0 else b''

    # --- Android -----------------------------------------------------------------------------
    def shell(self, command: str, timeout: int = 30) -> str:
        return self.run('adb', ['shell', command], timeout)[1]

    def props(self) -> dict[str, str]:
        out = {}
        for line in self.shell('getprop', 60).splitlines():
            match = re.match(r'^\[([^\]]+)\]: \[(.*)\]$', line.strip())
            if match:
                out[match.group(1)] = match.group(2)
        return out

    def has_root(self) -> bool:
        return 'uid=0' in self.su('id', 40)

    def su(self, command: str, timeout: int = 30) -> str:
        """COMMAND run as root, quoted whole for the phone's shell (a quote or a space in it stays inside su -c)."""
        return self.shell(f'su -c {shlex.quote(command)}', timeout)

    def su_bytes(self, command: str, timeout: int = 900) -> bytes:
        return self.raw(['exec-out', f'su -c {shlex.quote(command)}'], timeout)

    def pull(self, remote: str, local: Path, timeout: int = 1800) -> bool:
        local.parent.mkdir(parents=True, exist_ok=True)
        return self.run('adb', ['pull', remote, str(local)], timeout)[0] == 0

    # --- where it is -------------------------------------------------------------------------
    def getvar(self, name: str, timeout: int = 10) -> str:
        for line in self.run('fastboot', ['getvar', name], timeout)[1].splitlines():
            if line.startswith(name + ':'):
                return line.split(':', 1)[1].strip()
        return ''

    def state(self) -> str:
        """android, recovery, unauthorized, fastboot, fastbootd, loader (HackiOS's own), noperm, many (more than one
        phone and no serial given) or absent."""
        listed = self.run('adb', ['devices'])[1] if self.has('adb') else ''
        if 'no permissions' in listed:
            return 'noperm'
        rows = [line.split('\t') for line in listed.splitlines()[1:]]
        rows = [r for r in rows if len(r) == 2 and (not self.serial or r[0].strip() == self.serial)]
        fastboot = self.run('fastboot', ['devices'])[1] if self.has('fastboot') else ''
        if 'no permissions' in fastboot:
            return 'noperm'
        in_fastboot = [line.split()[0] for line in fastboot.splitlines()
                       if line.split()[1:2] == ['fastboot'] and (not self.serial or line.split()[0] == self.serial)]
        if len(rows) + len(in_fastboot) > 1:
            return 'many'
        for parts in rows:
            return {'device': 'android', 'recovery': 'recovery', 'sideload': 'recovery',
                    'unauthorized': 'unauthorized'}.get(parts[1].strip(), 'absent')
        if in_fastboot:
            if self.getvar('product') == 'xnuloader':
                return 'loader'
            return 'fastbootd' if self.getvar('is-userspace') == 'yes' else 'fastboot'
        return 'absent'


HELP = {
    'absent': 'No phone. In Android: Settings > Developer options > USB debugging on, a data cable, tap "Allow". '
              'For fastboot: power off, then power + volume down.',
    'unauthorized': 'Android does not trust this computer yet: tap "Allow" on the phone, then run again.',
    'noperm': 'This user may not reach the phone (Linux): install the udev rules '
              '("sudo apt install android-sdk-platform-tools-common" on Debian and Ubuntu) and plug it in again.',
    'fastbootd': 'The phone is in Android\'s fastbootd, which cannot boot an image: "fastboot reboot bootloader".',
    'recovery': 'The phone is in recovery: reboot it to Android.',
    'loader': 'The phone is in HackiOS\'s resident loader: "fastboot reboot" brings Android back.',
    'many': 'More than one phone is plugged in: say which with -s SERIAL ("adb devices" and "fastboot devices" list '
            'them).',
}
