"""The phone's device package for the HackiOS kernel (EFI/OC/DeviceTree: board.dts, soc.dtsi, README.md), the place
OpenCore gives ACPI tables on a Mac. Made by HackiOS's own board tool from the phone's tree when it can read the chip
(Qualcomm), else drafted here from the tree; then the nodes that say how this phone is started are added."""
from __future__ import annotations

import re
import shutil
import subprocess
from pathlib import Path

from . import __version__
from .OcHakiosLib import python312

IO_WINDOW = (0x00400000, 0x3FC00000)    # the peripherals' window every Snapdragon port of HackiOS uses (porting.md)
DCS_CLOCKS = ('gcc-disp-ahb-cbcr', 'dispcc-mdss-gdscr', 'dispcc-mdss-ahb-cbcr')


def start_nodes(p: dict, args: list[str]) -> str:
    """loader { } and boot { } of board.dts, which say how this phone is started."""
    out = ['\tloader {']
    if 'framebuffer' in p['display']:
        out.append(f'\t\tfb-base = <0x{p["display"]["framebuffer"]:08X}>;       // {p["display"]["framebuffer_from"]}')
    out.append('\t};')
    cpus = p['known'].get('cpus') or (p['cpus'].get('cores', 1) if p['known'] else 1)
    quoted = ', '.join(f'"{a}"' for a in args if not a.startswith(('-', 'cpus=', 'console_screen=')))
    out += ['', '\tboot {', f'\t\tfastboot-product = "{p["codename"]}";', f'\t\tcpus = <{cpus}>;',
            f'\t\tbootargs = {quoted or chr(34) + "launchd_unsecure_cache=1" + chr(34)};', '\t};']
    return '\n'.join(out) + '\n'


def insert_nodes(board: str, nodes: str) -> str:
    """NODES before the root node's closing line; loader/uefi/boot already in BOARD are replaced."""
    for name in ('loader', 'uefi', 'boot'):
        board = re.sub(rf'\n\t{name} \{{.*?\n\t\}};\n', '\n', board, flags=re.S)
    end = board.rstrip().rfind('};')
    return board[:end].rstrip() + '\n\n' + nodes + board[end:]


def board_minimal(p: dict) -> str:
    title = f'{p["maker"]} {p["marketname"] or p["model"]}'.strip()
    return (f'/dts-v1/;\n\n// {title}. Made by HackiOS OpenCore {__version__} from the phone itself: check every value '
            'before\n// relying on it (HackiOS: Documentation/porting.md). Drivers are listed in features once seen '
            f'working.\n/ {{\n\tname = "{p["codename"]}";\n\tdescription = "{title}";\n\tsoc = "{p["soc"] or "unknown"}";'
            '\n\n\tfeatures = <>;\n\n\tbacklight {\n\t\ttype = "soft";\n\t};\n\n};\n')


def io_window(p: dict) -> tuple[int, int, str]:
    """The peripherals' window: Qualcomm's ports' own, or else what the tree's blocks span below the RAM."""
    if p.get('vendor') in (None, 'qualcomm') or not p.get('io_span'):
        return IO_WINDOW[0], IO_WINDOW[1], 'the window of the Snapdragon ports; check it'
    lo, hi = p['io_span']
    return lo, hi - lo, 'what the device tree\'s blocks span; check it'


def soc_minimal(p: dict) -> str:
    """soc.dtsi's platform { }: what the loader needs of the chip, all of it read from the phone's tree."""
    base, size, said = io_window(p)
    lines = [f'\t\tio-base = <0x{base:08X}>;      // HackiOS OpenCore: {said}', f'\t\tio-size = <0x{size:08X}>;']
    gic = p['blocks'].get('gic', [])
    if len(gic) >= 2:
        lines += [f'\t\tgic-dist = <0x{gic[0]:08X}>;', f'\t\tgic-redist = <0x{gic[1]:08X}>;']
    if p['blocks'].get('ufs'):
        lines.append(f'\t\tufs = <0x{p["blocks"]["ufs"][0]:08X}>;')
    c = p['cpus']
    if c.get('cores'):
        lines += [f'\t\tcores = <{c["cores"]}>;', f'\t\tcore-shift = <{c.get("core_shift", 0)}>;']
    if c.get('small_cores'):
        lines.append(f'\t\tsmall-cores = <{c["small_cores"]:#x}>;')
    if c.get('psci'):
        lines.append(f'\t\tpsci = "{c["psci"]}";')
    return (f'/dts-v1/;\n\n// {p["soc_name"] or p["soc"] or "The chip"}. Made by HackiOS OpenCore from the phone\'s device '
            f'tree.\n/ {{\n\tname = "{p["soc"] or "unknown"}";\n\tdescription = "{(p.get("vendor") or "").capitalize()} '
            f'{p["soc_name"] or p["soc"] or ""}";\n\n\tplatform {{\n' + '\n'.join(lines) + '\n\t};\n};\n')


def fill_io_window(soc: str) -> str:
    """HackiOS's board tool leaves io-base and io-size for the porter: the Snapdragon ports' window, said to be so."""
    if re.search(r'^\s*io-base\s*=', soc, re.M):
        return soc
    soc = re.sub(r'^(\s*)// io-base = <0x[0-9a-fA-F]+>;.*$',
                 rf'\1io-base = <0x{IO_WINDOW[0]:08X}>;      // HackiOS OpenCore: the window of the Snapdragon ports; '
                 'check it', soc, count=1, flags=re.M)
    return re.sub(r'^(\s*)// io-size = <0x[0-9a-fA-F]+>;.*$', rf'\1io-size = <0x{IO_WINDOW[1]:08X}>;', soc, count=1,
                  flags=re.M)


def soft_backlight(board: str, soc: str) -> str:
    """A "dcs" backlight needs the display clocks' register offsets in soc.dtsi, which no device tree has
    (HackiOS: Documentation/porting.md): until they are there, "soft", with what the panel said kept beside it."""
    if 'type = "dcs"' not in board or all(re.search(rf'^\s*{c}\s*=', soc, re.M) for c in DCS_CLOCKS):
        return board
    match = re.search(r'\n(\tbacklight \{\n)(.*?)(\n\t\};)', board, re.S)
    if not match:
        return board
    kept = '\n'.join('\t\t// ' + line.strip() for line in match.group(2).splitlines() if line.strip())
    body = ('\t\ttype = "soft";                 // HackiOS OpenCore: "dcs" once soc.dtsi has ' + ', '.join(DCS_CLOCKS) +
            '\n\t\t// what the panel\'s node says, for then:\n' + kept)
    return board[:match.start(2)] + body + board[match.end(2):]


def from_hakios(p: dict, hakios: Path, dts: Path, out: Path) -> bool:
    """HackiOS's own board tool writes board.dts and soc.dtsi from the phone's tree (all it can read of the phone's
    parts); nothing is left in the checkout. False when it cannot run here."""
    python = python312()
    tool = hakios / 'tools/device.py'
    if not python or not tool.is_file() or not p['soc']:
        return False
    work = out.parent / '.board-work'
    shutil.rmtree(work, ignore_errors=True)
    description = f'{p["maker"]} {p["marketname"] or p["model"]}'.strip()
    made = hakios / 'arch/arm64/boot/dts' / p['codename']
    done = None
    if p['display'].get('panel') and not made.exists():
        # boards.py new reads the panel's brightness from its node; init cannot be told which panel. It writes into the
        # checkout, and the package is moved out at once.
        done = subprocess.run([python, str(hakios / 'tools/boards.py'), 'new', p['codename'], '--soc', p['soc'], '--dts',
                               str(dts), '--panel', p['display']['panel'], '--description', description],
                              capture_output=True, text=True)
        if done.returncode == 0 and (made / 'board.dts').is_file():
            shutil.move(str(made), str(work))
        else:
            if made.exists() and done.returncode == 0:
                shutil.rmtree(made, ignore_errors=True)
            done = None
    if done is None:
        done = subprocess.run([python, str(tool), 'init', str(work), '--name', p['codename'], '--soc', p['soc'],
                               '--no-git', '--dts', str(dts), '--description', description],
                              capture_output=True, text=True)
    if done.returncode != 0 or not (work / 'board.dts').is_file():
        shutil.rmtree(work, ignore_errors=True)
        return False
    out.mkdir(parents=True, exist_ok=True)
    for name in ('board.dts', 'soc.dtsi', 'README.md'):
        if (work / name).is_file():
            shutil.move(str(work / name), str(out / name))
    shutil.rmtree(work, ignore_errors=True)
    return True


def make(p: dict, hakios: Path | None, dts: Path | None, out: Path, args: list[str]):
    """The package in OUT: HackiOS's board tool's (Qualcomm), existing DTS package, or a draft, with the start nodes."""
    pkg = (hakios / 'arch/arm64/boot/dts' / p['codename']) if hakios and p.get('codename') else None
    if hakios and p['qualcomm'] and dts is not None and dts.is_file() and from_hakios(p, hakios, dts, out):
        if (out / 'soc.dtsi').is_file():
            (out / 'soc.dtsi').write_text(fill_io_window((out / 'soc.dtsi').read_text()))
    elif pkg is not None and (pkg / 'board.dts').is_file():
        out.mkdir(parents=True, exist_ok=True)
        for name in ('board.dts', 'soc.dtsi', 'README.md'):
            if (pkg / name).is_file():
                shutil.copy2(pkg / name, out / name)
        if (out / 'soc.dtsi').is_file():
            (out / 'soc.dtsi').write_text(fill_io_window((out / 'soc.dtsi').read_text()))
    else:
        out.mkdir(parents=True, exist_ok=True)
        (out / 'board.dts').write_text(board_minimal(p))
        (out / 'soc.dtsi').write_text(soc_minimal(p))
    text = insert_nodes((out / 'board.dts').read_text(), start_nodes(p, args))
    soc = (out / 'soc.dtsi').read_text() if (out / 'soc.dtsi').is_file() else ''
    (out / 'board.dts').write_text(soft_backlight(text, soc))
