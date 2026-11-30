# Any Snapdragon phone, with OpenCore

[HakiOS OpenCore](https://github.com/oosexgang/xnu-opencore) boots this kernel on a Snapdragon phone no one has
ported yet. It reads the phone over ADB (read only), writes its EFI folder and its device package, and boots it from
RAM with OpenDuet, OpenCore's own UEFI: the phone's ABL starts OpenDuet as it starts Linux, OpenDuet takes the memory
from the device tree ABL gives every kernel and starts this repository's loader. No Mu-Silicium and no UEFI port are
made for the phone; nothing is written to it.

```
fastboot boot > ABL > OpenDuet > arch/arm64/boot/loader.efi > the kernel > OpenCore's boot menu, then the shell
```

## Once

- The phone's bootloader unlocked; USB debugging on; root (Magisk, APatch, KernelSU) to read its boot image's
  device trees.
- This checkout's kernel and loader built (`kernel/build.sh`, `arch/arm64/boot/build.sh`).
- LLVM (`clang`, `ld.lld`, `llvm-objcopy`), Python 3.12, platform-tools. `tools/opencore.sh doctor` checks them.

## A new phone, for example a Xiaomi 13

A Xiaomi 13 is `fuxi`, a Snapdragon 8 Gen 2 (`sm8550`). With the phone in Android and plugged in:

```bash
tools/opencore.sh
```

It asks at each step: the dump (`../xnu-opencore/out/fuxi/dump`), the EFI folder, and -- the phone being new -- its
package brought into this checkout (`tools/device.py add`) with the kernel and loader built again with it, so that
they know the board. Then it checks the folder and boots it. Step by step, the same:

```bash
tools/opencore.sh dump --root
tools/opencore.sh build out/fuxi/dump --add-board
tools/opencore.sh boot out/fuxi/EFI
```

(Paths are in the OpenCore checkout, `../xnu-opencore`.)

On the screen: OpenDuet's stripes at the top (white, blue, green, yellow), the loader's frame, the kernel's log,
OpenCore's boot menu, then the shell. A red screen: OpenDuet stopped where the stripes end.
`tools/opencore.sh qemu out/fuxi/EFI --duet` runs the same boot in QEMU.

The package starts with no driver turned on, as a new board does (porting.md): the first boot is the console and the
shell. `tools/boards.py status fuxi` says what can be turned on next; a package that works goes to the devices branch
with `tools/device.py export fuxi`.

## The larger console

OpenCore passes `console_scale=2`: the video console draws its 8 x 16 font at 16 x 32, which a phone's screen needs
to be read (osfmk/console/video_console.c, [boot-args.md](boot-args.md)).
