# Install

From a phone in fastboot to its shell. Everything runs from the phone's RAM: nothing is written to its storage, and
holding power for 15 s brings Android back.

## 1. The computer, once

| | macOS | Linux (Debian, Ubuntu) | Windows |
| --- | --- | --- | --- |
| adb, fastboot | `brew install --cask android-platform-tools` | `sudo apt install adb fastboot` | `winget install Google.PlatformTools` |
| Python 3.9+ | comes with Xcode's tools | `sudo apt install python3` | `winget install Python.Python.3.12` |
| LLVM (OpenDuet, the RAM disk) | `brew install llvm lld python@3.12` | `sudo apt install clang lld llvm python3` | `winget install LLVM.LLVM` |
| for QEMU | `brew install qemu bash coreutils` | `sudo apt install qemu-system-arm` | |

A HackiOS kernel checkout, with its kernel and loader built (`kernel/build.sh`, `arch/arm64/boot/build.sh`), gives
the EFI its kernel, loader and RAM disk (a kernel with the console-scale change draws the screen twice as large); it is found in the home folder, or given with `--hakios DIR`.

```bash
./opencore doctor
```

says what is there and what is missing.

## 2. The phone, once

1. Unlock the bootloader with the maker's tool. It erases the phone.
2. In Android: Settings > About phone > tap the build number 7 times. Developer options > USB debugging on.
3. Plug it in and tap "Allow" on the phone. `adb devices` lists it.
4. Root (Magisk, APatch, KernelSU) is wanted. With it OpenCore reads the stock boot image's device trees (which ABL
   needs) and the live device tree, and
   brings logs back with `opencore log` and `opencore shell`.

## 3. Build the EFI

```bash
./opencore
```

does it all, asking at each step: dump, build, validate, boot. Or step by step:

```bash
./opencore dump --root                  # out/NAME/dump; leave --root out without root
./opencore build out/NAME/dump          # out/NAME/EFI
./opencore validate out/NAME/EFI        # errors stop a boot, warnings do not
```

Read `out/NAME/REPORT.md` for what is still missing. Any Snapdragon phone is booted the same way: OpenDuet, built
by `opencore build`, is OpenCore's own UEFI, and needs nothing made for the phone. Before the phone, the same boot in
QEMU:

```bash
./opencore qemu out/NAME/EFI --duet     # OpenDuet started as ABL starts it, the loader, the kernel, on this terminal
```

## A phone HackiOS has never seen (for example a Xiaomi 13)

HackiOS's kernel and loader know a phone by its device package, built into them. For a phone no one has ported yet,
OpenCore writes that package from the phone (`EFI/OC/DeviceTree`), and `--add-board` brings it into the HackiOS
checkout and builds the kernel and loader with it:

```bash
./opencore dump --root                                          # out/fuxi/dump (a Xiaomi 13 is "fuxi", Snapdragon 8 Gen 2)
./opencore build out/fuxi/dump --hakios ../hakios-xnu-kernel --add-board
./opencore boot out/fuxi/EFI
```

`./opencore` alone asks for it when the phone is new. What is drafted from the phone's tree -- the chip's window,
the cores, the screen -- is checked by HackiOS's own tools (`tools/boards.py status NAME`); the package starts with no
driver turned on, so the first boot shows the boot menu and the shell, and the parts come one by one
(HackiOS: Documentation/porting.md). A package that works is worth sending back: `tools/device.py export NAME`.

## 4. Boot it

```bash
./opencore boot out/NAME/EFI
```

It packs `out/NAME/boot.img`, asks, restarts the phone into fastboot and sends it. `./opencore info out/NAME/boot.img`
says what an image holds: its header, OpenDuet's config, the payload, the device trees and the AVB footer. Already in fastboot (power off,
then power + volume down), it boots straight away. By hand:

```bash
./opencore pack out/NAME/EFI
fastboot boot out/NAME/boot.img
```

The image carries the time it was packed, and the phone's clock starts from it: pack it again before a boot days
later.

On the screen: OpenDuet's stripes at the top (white, blue, green, yellow), the loader's frame, the kernel's log, then
OpenCore's boot menu, counting down 5 s to entry 1, the `OC:` log (the board, the date), the startup commands with a
thin bar at the bottom, and the shell's `#`.

## 5. Change it

| To change | Edit | Then |
| --- | --- | --- |
| boot arguments | `NVRAM > Add > 7C436110-... > boot-args` | `./opencore boot EFI` |
| the boot menu: shown, its timeout | `Misc > Boot > ShowPicker`, `Timeout`, `HideAuxiliary` | `./opencore root EFI` |
| commands at every start | `EFI/OC/Tools/startup.sh` | `./opencore root EFI` |
| the board | `EFI/OC/DeviceTree/board.dts` | rebuild the kernel and loader in HackiOS with this package |

[Configuration.md](Configuration.md) has every key. `opencore build` again keeps your edits. Check after each edit:

```bash
./opencore validate out/NAME/EFI
```

## 6. The phone's shell, from here

```bash
./opencore shell out/NAME/EFI
redwood> cd /etc
redwood> ls
redwood>                                # an empty line sends them
```

Each batch boots the phone from RAM, runs the commands on its screen, and brings their output back, about two minutes.
The output comes back through `logdump` with root (the default), or over USB with `--via usb` where the phone's UEFI
gives the loader USB. One batch at once:

```bash
./opencore exec out/NAME/EFI "ls /" "df"
```

On the phone: `help` lists the commands: `ls`, `cd`, `pwd`, `cat`, `ps`, `df`, `mount`, `dmesg`, `sysctl`, `ioreg`,
and more. The output is also kept in `EFI/OC/Logs/`.

## 7. Without a phone

```bash
./opencore qemu out/NAME/EFI
```

The same kernel and RAM disk in QEMU: the boot menu (type a number and Enter), the log, and a live shell on
this terminal.

## When something is wrong

| Seen | Do |
| --- | --- |
| `No phone` | another cable or port; "Allow" on the phone; on Linux, the udev rules |
| the phone does not show in fastboot | it can take over a minute on a Mac; `fastboot devices` |
| `The bootloader is locked` | unlock it with the maker's tool |
| only the kernel's text, no boot menu | `./opencore boot EFI --secs 60`, wait for Android, `./opencore log out/NAME`: the whole log |
| `made by OpenCore 0.1` | `./opencore build out/NAME/dump`: the folder is made again in the new layout |
| a red screen | OpenDuet stopped: the reason is written under the stripes. `./opencore qemu out/NAME/EFI --duet` |
| ABL refuses the image | `./opencore dump --root`, then build again: the stock boot image's device trees |
| `boot.img missing cmdline or OS version` (a Pixel) | `./opencore dump --root`, or the stock `boot.img` copied to `out/NAME/dump/boot/boot.img`; then build again: its AVB footer is carried over. `./opencore info boot.img` shows what the stock image and yours carry |
| back to Android | hold power 15 s |
