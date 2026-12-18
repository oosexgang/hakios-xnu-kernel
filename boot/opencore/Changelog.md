# Changelog

## 0.7.5

- OpenDuet: timer events (SetTimer, WaitForEvent); the payload's command line as LoadOptions; a damaged loader.efi
  or device tree stops it with the reason, never a write or read outside them; built with `-Wextra`, and CI with
  `-Werror`.
- launchd: `OC: Date` in the start's log.
- `opencore dump`: the firmware streamed as a tar over adb, a hundred files at a time.
- validate: the loader a PE, the kernel a Mach-O, the RAM disk APFS; the payload's parts within 64 MiB together.
- `REPORT.md` lists the firmware put in no group, by folder.
- `opencore qemu`, `shell` and `exec` take `--hakios`; `opencore qemu` and `doctor` check for bash 4 or newer.
- `opencore shell`, `exec`: the kernel's memory, clock and network lines left out of the output.
- Logs kept in the same second no longer overwrite each other; the HackiOS checkout found is the most recently built.

## 0.7.4

- OpenDuet: what stopped it written on the screen under the red stripes (a phone has no serial port); GetTime from
  the time the image was packed (HackiOS starts with the date); UEFI variables in RAM, boot-args under Apple's GUID;
  FreePages and FreePool give memory back; ExitBootServices checks the map key.
- `Booter > Fastboot > PageSize`, the phone's own taken by `opencore build`.
- `opencore build` again keeps `board.dts` and `soc.dtsi` changed by hand (the new ones go beside them as `.made`).
- `opencore info EFI`, and `opencore info` on a stock boot image (its AVB properties); `opencore info DUMP` says what
  the stock boot image carries; `opencore pack` says what it made.
- `opencore validate --json`; the framebuffer, the screen's size and AVB's properties checked.
- `./opencore` keeps the folder it is run from (paths given are taken from there, else from OpenCore's folder).
- `./opencore` offers a dump of the phone already there again; in fastboot it finds an EFI by any name in `Product`.
- The dump leaves out Wi-Fi, Bluetooth and Ethernet addresses and the phone's own name; it says which partition it
  reads and when less came back.
- launchd: the prompt shown at once (the console kept it back); startup scripts without a last newline.
- `opencore shell`: exit sends what was typed, then leaves; images held to the download size.
- `opencore qemu --duet --until`: `--secs`, and the log's end when the text is not seen.

## 0.7.3

- `opencore build` again keeps what was changed by hand in config.plist, and says which keys.
- `opencore info boot.img`: an image's header, OpenDuet's config, payload, device trees and AVB footer.
- `opencore boot`: other names for the phone in `Product` (`redwood,taro`); a bootloader that does not say whether
  it is unlocked is tried; an image larger than the bootloader's download size is stopped before it is sent.
- More than one phone plugged in is said, with `-s SERIAL` to choose.
- `opencore dump` takes out what an earlier dump made and this one did not.
- validate: a near key name for a misspelt one; paths outside the EFI folder; `PayloadBase` alignment; startup
  commands longer than launchd reads.
- A config.plist, props.json or device tree that cannot be read is said in one line, never a traceback.
- `opencore doctor`: Python 3.12, QEMU, and whether HackiOS's loader and kernel are built.
- OpenDuet: a pool allocator (small allocations no longer take a page and a map entry each), merged map entries,
  GOP Blt, GetMemoryMap's statuses as the spec has them, map_take guarded.
- launchd: the prompt said once per command (no keyboard flooded the screen with it); 16 KiB of startup commands;
  the picker ignores a line that is not a number.

## 0.7.2

- An AVB footer on the boot image (`Booter > Fastboot > Avb`), with the phone's own boot image's properties: a Pixel's
  bootloader takes the OS version from there, not from the header, and its stock image has the header's fields empty.
  `opencore dump --root` keeps the stock footer (`DUMP/boot/avb.json`); a stock image put at `DUMP/boot/boot.img` by
  hand does as well.

## 0.7.1

- Boot image headers carry an `os_version` and a command line (`Booter > Fastboot > OsVersion`, `Cmdline`): a
  Pixel's bootloader refused header 3 without them ("boot.img missing cmdline or OS version", a Pixel 4a 5G).
  `opencore build` takes the os_version from the phone's own boot image, else from its Android and security patch.

## 0.7.0

- `--add-board` (and the question in `./opencore`): a phone HackiOS has never seen gets its package into the HackiOS
  checkout (`tools/device.py add`) and the kernel and loader built again with it, so that they know it.
- Pictures in the README: the boot menu on a phone's screen, and the boot chain.
- Published as `oosexgang/xnu-opencore`.

## 0.6.0

- Boot images with header 0 to 4: v2's device trees in its dtb section, v3 and v4 with none (ABL takes them from
  `vendor_boot`). The default stays the phone's own header up to 2, else 1, which ABLs of every generation take.
- More Snapdragons named: 8+ Gen 1, 8s Gen 3, 7 Gen 1 and 3, 750G, 690, 695, 680, 670, 710, 636, 835, 820.
- OpenDuet: room for 256 memory and reserved regions; a clear stop when ABL puts it or the device tree where the
  payload goes.
- README short, as OpenCorePkg's; the rest in `Docs/Differences.md`.

## 0.5.0

- **OpenDuet**: OpenCore's own UEFI, written from scratch (`Platform/OpenDuet`), in place of Mu-Silicium. ABL starts
  it as Linux; it reads the memory and reserved regions from the device tree ABL gives every kernel, maps them,
  puts the payload in place, gives the loader the UEFI it needs (memory map, pages, pool, GOP, timer, text, reset)
  and starts HackiOS's loader.efi unchanged. Nothing per phone: one image for every Snapdragon.
- Mu-Silicium is gone: `opencore uefi`, the stock UEFI's dump, `--uefi DIR`, BootShim and the FD's numbers.
  `config.plist`'s `UEFI` is now `Driver`, `DeviceTree`, `DeviceTreeFrom`, `PayloadBase`, `Output`.
- `opencore dump --root` reads the stock boot image's device trees (boot, or vendor_boot for v3 and v4), which ABL
  picks the phone's from; the boot image carries them as they are.
- `opencore qemu EFI --duet`: the phone's own boot in QEMU (`-kernel`, as ABL starts it), on the serial port.
- `opencore doctor` checks LLVM.

## 0.4.0

- The boot menu is OpenCore's builtin text menu again, at twice the console font's size: `console_scale=2` in the
  default `boot-args` has the HackiOS kernel draw its 8 x 16 font at 16 x 32 (the kernel's console-scale change), so
  the menu, the `OC:` log and the shell are all larger. The block letters are gone.
- `Misc > Boot > Screen` is reckoned at the font's scaled size (67 x 75 on a 1080 x 2400 screen).

## 0.3.0

- The phone's screen as OpenCore's builtin picker: the entries, "OpenCore" and the timeout in large letters (a 5 x 7
  letter, each pixel two console cells: XNU's 8 x 16 font alone is small on a phone), the default in khaki, a
  line under each entry saying what it does; OpenCore's plain text menu where the screen is too small. Then the log as
  OpenCore's (`SS:mmm SS:mmm OC: ...`) and a thin white bar at the bottom, in place of the large banner and green bar.
- `Misc > Boot`: `PickerMode`, `ShowPicker`, `Timeout`, `HideAuxiliary` in place of `Banner` and `BannerColors`.
- Failsafes, as in OpenCore: a missing key takes its failsafe (a warning), a key of the wrong type is an error. A 0.2
  config loads, with warnings.
- `Docs/Configuration.md` as OpenCore's reference manual: numbered sections, each key with Type, Failsafe and
  Description.
- `opencore shell` batches skip the menu. `opencore qemu --until TEXT`, `--no-picker`.

## 0.2.0

- The repository laid out as OpenCorePkg: `Platform/OpenCore` (the commands), `Platform/OpenLaunchd` (the program the
  phone runs), `Library/Oc*Lib`, `Include/Devices.json`, `Utilities/ocvalidate`, `Docs/`.
- The EFI folder as OpenCore's: `EFI/BOOT/BOOTAA64.EFI` and `EFI/OC/` with `config.plist`, `DeviceTree/`, `Kernel/`,
  `RamDisk/`, `Tools/`, `Firmware/`, `UEFI/`, `Darwin/`, `Logs/`. A 0.1 folder is made again by `opencore build`,
  keeping its UEFI files and logs.
- `config.plist` in OpenCore's sections: `Booter`, `DeviceTree`, `Kernel`, `Misc`, `NVRAM` (boot-args under Apple's
  GUID), `PlatformInfo`, `UEFI`. Keys starting with `#` are comments.
- `Misc > Tools`: startup scripts, each enabled or not. `Misc > Debug > ReturnAfter` is used for every boot.
- Validation as ocvalidate: every key and its type, unknown keys warned of; `Utilities/ocvalidate` checks a lone
  `config.plist` or a whole folder. `Docs/Sample.plist` is checked by CI.
- `Docs/Configuration.md` and `Docs/Install.md` written again.
- The test suite is gone from the repository; CI compiles everything, runs the commands that need no phone and
  validates the sample.

## 0.1.0

- Dump over ADB (read only), the profile and checklist, the stock UEFI turned into a Mu-Silicium port's files, the EFI
  folder, validation, `fastboot boot` from RAM, the resident loader and `logdump` logs, OpenCore's launchd with banner
  and progress bar, the phone's shell from the computer, QEMU, MediaTek recognised and drafted.
