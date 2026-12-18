# Differences

What HackiOS OpenCore is beside OpenCore, how it boots, and what it does not do.

## OpenCore and HackiOS OpenCore

| | OpenCore (a Mac) | HackiOS OpenCore (a phone) |
| --- | --- | --- |
| What starts it | the firmware, from the ESP | `fastboot boot`, from RAM: nothing is written to the phone |
| First file | `EFI/BOOT/BOOTx64.efi` | `EFI/BOOT/BOOTAA64.EFI`, HackiOS's loader |
| Config | `EFI/OC/config.plist` | `EFI/OC/config.plist` |
| Hardware description | `OC/ACPI/*.aml` | `OC/DeviceTree/` (board.dts, soc.dtsi) |
| The firmware it runs under | the Mac's UEFI | `OC/UEFI/OpenDuet.bin`: OpenCore's own UEFI, started by the phone's ABL as Linux; nothing per phone |
| Kernel | macOS's, from the disk | `OC/Kernel/kernel`, HackiOS's XNU |
| Kexts | `OC/Kexts/` | built into the kernel; the phone's firmware in `OC/Firmware/` |
| Tools | `OC/Tools/` | `OC/Tools/startup.sh`: commands run at every start |
| boot-args | `NVRAM > Add > 7C436110-... > boot-args` | the same key; OpenDuet serves it as a UEFI variable, kept in RAM |
| SMBIOS | `PlatformInfo > Generic` | `PlatformInfo > Generic` (the Apple device Darwin's files are for) and `Phone` |
| Boot menu | builtin text picker (`Misc > Boot > PickerMode Builtin`), `UIScale` 2 | the same, on the phone's screen after the kernel; `console_scale=2` |
| Validator | `ocvalidate` | `Utilities/ocvalidate`, and `opencore validate` |

## How it works

```
phone, in Android with USB debugging
  dump       read only: getprop, /proc, the device tree, the partitions, the firmware; with root the live tree
             and the stock boot image's device trees
  profile    the phone and its chip, cores, memory, screen and framebuffer, the bootloader's lock
  build      EFI/: loader, kernel, the device package, the RAM disk, the firmware, OpenDuet, OC/config.plist
  validate   every key, file, size, address and boot argument held to the config
  boot       boot.img = gzip(OpenDuet + payload) + the phone's device trees, sent with fastboot boot
phone: ABL > OpenDuet > loader (its frame) > XNU (its log) > OpenCore's launchd: boot menu, OC: log, shell
```

## Commands

| Command | Does |
| --- | --- |
| `opencore` | all of it, asking at each step that matters |
| `opencore doctor` | what this computer has, and how to get what it lacks |
| `opencore devices` | the phones with a known port |
| `opencore dump [--root]` | the phone into `out/NAME/dump/` (read only) |
| `opencore info DUMP` | the chip, memory, screen, bootloader, UEFI, and what is missing |
| `opencore info EFI` | the folder in a few lines: the phone, the boot, the payload's parts, whether it is ready |
| `opencore info boot.img` | what an image holds: header, OpenDuet's config, payload, device trees, AVB footer |
| `opencore build DUMP` | `out/NAME/EFI/` |
| `opencore validate EFI` | the folder held to its config |
| `opencore pack EFI` | `out/NAME/boot.img` |
| `opencore boot EFI [--secs N]` | pack and boot from RAM (asks first); `--secs`: the log kept in `logdump` |
| `opencore log [out/NAME]` | that log, read from Android with root |
| `opencore run EFI [--secs N]` | the kernel through the resident loader on USB, its log brought back |
| `opencore root EFI` | the RAM disk made again, after `OC/Tools/startup.sh` or `Misc > Boot` changed |
| `opencore shell EFI` | the phone's shell from here: commands go to the phone, their output comes back |
| `opencore exec EFI CMD...` | one batch of commands |
| `opencore qemu EFI` | the same kernel and RAM disk in QEMU, its shell live |
| `opencore qemu EFI --duet` | the phone's own boot in QEMU: OpenDuet started as ABL starts it, the loader, the kernel |

## The EFI folder

```
EFI/
  BOOT/BOOTAA64.EFI          HackiOS's loader
  OC/
    config.plist             how the phone boots
    DeviceTree/              the phone's device package: board.dts, soc.dtsi, README.md
    Kernel/kernel            the HackiOS kernel
    RamDisk/                 root.img, the RAM disk with OpenCore's launchd; launchd itself
    Tools/startup.sh         commands run at every start
    Firmware/fw-*/           the phone's own firmware: GPU, Wi-Fi, audio, modem, camera, touch, ...
    UEFI/                    OpenDuet.bin, OpenCore's UEFI; device-tree.dtb, the phone's own trees for ABL
    Darwin/                  root.apfs, identity.bin: Darwin from your own IPSW, when given
    Logs/                    what the phone said
```

A folder made by version 0.1 (`EFI/HAKIOS/`) is not read: `opencore build` makes it again in this layout, keeping
its logs.

## The repository

Laid out as OpenCorePkg is.

| Path | What |
| --- | --- |
| `opencore`, `opencore.bat` | the launchers |
| `Platform/OpenCore/` | the commands: `OpenCore.py` (the list, the guided run), `OpenCoreBuild.py`, `OpenCoreBoot.py`, `OpenCoreShell.py` |
| `Platform/OpenDuet/` | OpenCore's own UEFI for Snapdragon phones: ABL starts it as Linux, it starts the loader |
| `Platform/OpenLaunchd/` | the program the phone runs from the RAM disk: OpenCore's text boot menu, the `OC:` log, startup commands, shell |
| `Library/` | one library per job: `OcAdbLib` (adb, fastboot), `OcDumpLib`, `OcProfileLib`, `OcSocLib` (chips), `OcDeviceTreeLib`, `OcDuetLib` (OpenDuet built and packed), `OcBoardLib` (the device package), `OcRamDiskLib`, `OcBootImageLib`, `OcConfigurationLib` (config.plist), `OcHakiosLib` (the HackiOS checkout) |
| `Include/Devices.json` | the phones with a known port |
| `Utilities/ocvalidate/` | the validator, on its own |
| `Docs/` | install guide, configuration reference, sample config |

## Boot images

`fastboot boot` takes an Android boot image. OpenCore makes the header the phone's own boot image has when it is
0, 1 or 2, else 1 (what ABLs of every generation take from `fastboot boot`); 3 and 4 are made too, for an ABL that
will take nothing older (`Booter > Fastboot > HeaderVersion`). The phone's device trees go where that header keeps
them: appended to the kernel (0, 1), the dtb section (2), or nowhere (3, 4: ABL takes them from `vendor_boot`).
The header carries the phone's own `os_version` and a command line of its own, its page size is the phone's own,
and where the stock image has an AVB footer the image gets one with the same properties (a Pixel's bootloader
reads the OS version there, not in the header). The image also carries the time it was packed: the phone's clock.

The image is small (some 7 MiB) beside the stock one (often 64 or 96 MiB): the stock image is padded to its
partition and carries Android's kernel and ramdisk, while this one carries OpenDuet and the payload only.

## Safety

- **Nothing is written to the phone.** Only reads: `getprop`, `cat`, `ls`, `tar`, `adb pull`. The boot is
  `fastboot boot`, from RAM; a restart brings Android back. `ufs_write`, the one HackiOS argument that writes to
  storage, fails validation, as does `Misc > Security > AllowFlashWrite`.
- **Root is asked for, never assumed**, and only used to read.
- **What identifies the phone is left out of the dump**: serial number, IMEI, MEID, radio addresses, the Wi-Fi,
  Bluetooth and Ethernet addresses, and the name you gave the phone.
- **The dump holds the maker's files** (firmware, the stock device trees). `out/` is git-ignored; keep it to yourself.

## What it cannot do

- Make parts work that HackiOS has no drivers for: the device package starts with none turned on.
- Boot a MediaTek phone. It is dumped, its chip named, its package and EFI drafted, and validation says why it stops:
  the HackiOS kernel has no MediaTek platform yet.
- Anything for Exynos, Tensor or Unisoc: named and turned away. Samsung phones have no fastboot to boot from RAM.
- Provide Darwin: it is made from your own IPSW, with HackiOS's tools.

Tested on a POCO X5 Pro 5G (`redwood`) over USB: dumped (117 partitions, 1269 firmware files), its EFI built,
validated and booted from RAM; its `soc.dtsi` has the same 43 values as HackiOS's own redwood package. The RAM disk and
its boot menu are checked in QEMU.
