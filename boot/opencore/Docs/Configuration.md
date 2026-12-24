# HackiOS OpenCore Reference Manual (0.7.1)

The configuration of HackiOS OpenCore, laid out as OpenCore's own reference manual is: what each section of
`config.plist` is for, then each key with its type, its failsafe and what it does. [Sample.plist](Sample.plist) has
every key; [Install.md](Install.md) is the way from a phone to its shell.

## Contents

1. [Introduction](#1-introduction)
2. [Configuration](#2-configuration)
3. [Setup](#3-setup)
4. [Booter](#4-booter)
5. [DeviceTree](#5-devicetree)
6. [Kernel](#6-kernel)
7. [Misc](#7-misc)
8. [NVRAM](#8-nvram)
9. [PlatformInfo](#9-platforminfo)
10. [UEFI](#10-uefi)
11. [Troubleshooting](#11-troubleshooting)
12. [Tips and Tricks](#12-tips-and-tricks)

---

## 1. Introduction

HackiOS OpenCore makes the folder a phone boots HackiOS from, the way OpenCore makes the one a Mac boots macOS from.
It reads the phone over ADB (read only), works out what it is, writes the folder and its `config.plist`, checks them,
and boots them with `fastboot boot`: from RAM, with nothing written to the phone.

It is its own project. It takes OpenCore's layout, its config's sections and its rules (failsafes, comments,
validation), not its code: a phone has no ACPI, no SMBIOS, no NVRAM, and boots through its own bootloader.

### 1.1 Generic Terms

- **plist**: Apple's property list, the format of `config.plist` (XML). Its types: `plist string`, `plist integer`,
  `plist boolean`, `plist array`, `plist dict`.
- **EFI folder**: `EFI/`, all a phone boots from: the loader, the kernel, the device tree package, the RAM disk, the
  UEFI and `config.plist`.
- **Dump**: what `opencore dump` reads off the phone: properties, device tree, partitions, firmware; with root the live
  tree and the stock boot image's device trees. Kept in `out/NAME/dump`, never published.
- **Loader**: HackiOS's `loader.efi`, `EFI/BOOT/BOOTAA64.EFI`. Started by the UEFI, it starts the kernel.
- **ABL**: the Android bootloader of a Snapdragon phone: what `fastboot boot` talks to. It starts a boot image's
  kernel as Linux: the image in RAM, the phone's device tree in x0.
- **OpenDuet**: OpenCore's own UEFI (`OC/UEFI/OpenDuet.bin`, built from `Platform/OpenDuet`). ABL starts it as it
  starts Linux; it takes the memory from the device tree ABL gives every kernel, so nothing in it is per phone, and
  gives the loader the UEFI it needs. It takes the place a per-phone Mu-Silicium had before 0.5.
- **Boot image**: what `fastboot boot` takes: an Android boot image whose kernel is OpenDuet with the payload behind
  it, and the phone's own device trees.
- **Payload**: the XNUP block the loader reads: loader, kernel, RAM disk, identity, boot arguments.
- **RAM disk**: `OC/RamDisk/root.img`, the small root the kernel boots into when there is no Darwin. Its
  `/sbin/launchd` is OpenCore's: the boot menu, the `OC:` log, the startup commands, the shell.
- **Failsafe**: the value a key takes when it is missing.

## 2. Configuration

### 2.1 Configuration Terms

- `config.plist`: `EFI/OC/config.plist`, the one configuration file.
- **Section**: a key of the top dictionary: `Booter`, `DeviceTree`, `Kernel`, `Misc`, `NVRAM`, `PlatformInfo`, `UEFI`.
- **Property**: a key in a section, written `Section > Key > Key` in this manual and in what validation says.
- **Path**: a `plist string` naming a file from the `EFI` folder, with `/`: `OC/Kernel/kernel`, `BOOT/BOOTAA64.EFI`.

### 2.2 Configuration Processing

- `config.plist` is read whole when a command needs it: `pack`, `boot`, `run`, `root`, `shell`, `exec`, `qemu`.
- A key starting with `#` is a comment and is never read: `#WARNING - 1`, `#Generated`.
- A missing key takes its failsafe. Validation says so as a warning.
- A key of the wrong type is an error: nothing is booted until it is fixed.
- A key OpenCore does not know is a warning, and left as it is.
- `opencore validate EFI` and `Utilities/ocvalidate/ocvalidate.py` check the config and the files it names. The exit
  code of ocvalidate is the number of errors.

What validation checks:

| Error: nothing is booted | Warning |
| --- | --- |
| a key of the wrong type | a key missing (its failsafe is taken), or unknown |
| `Booter > Fastboot > Product` empty | `Booter > Loader > FramebufferBase` 0 |
| `OsVersion` 0 with header 3 or 4, and no AVB `os_version` | the same below 3; `Cmdline` empty |
| `Avb > PartitionSize` not a multiple of 4096; `PageSize` not 2048, 4096 or 16384 | |
| `HeaderVersion` not 0 to 4 | no `Misc > Tools` entry enabled, or its script missing |
| `UEFI > PayloadBase` in a reserved region of the phone | `Misc > Boot > Timeout` 0 with the menu shown |
| `ufs_write` in `boot-args` without `AllowFlashWrite`; `AllowFlashWrite` without `var_apfs=1` and `root_apfs=` | the loader or kernel does not name the board |
| `PlatformInfo > Phone > Vendor` not one HackiOS boots | a file changed since `opencore build` |
| `PickerMode` not `Builtin`; `Timeout` below 0 | no RAM disk: the kernel will wait for a root |
| a file the config names is missing, or not what it should be (the loader a PE, the kernel a Mach-O, the RAM disk APFS) | |
| `UEFI > Driver` not OpenDuet; `Output > Stride` below `Width` | `UEFI > DeviceTree` the live tree; no `Output` size |
| `device-tree.dtb` not a device tree; the root over 60 MiB | |

### 2.3 Configuration Structure

```
config.plist
  Booter          Fastboot, Loader
  DeviceTree      Board, SoC
  Kernel          Path, RamDisk, RootImage, Identity, Firmware
  Misc            Boot, Debug, Security, Tools
  NVRAM           Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82 > boot-args
  PlatformInfo    Generic, Phone
  UEFI            Driver, DeviceTree, DeviceTreeFrom, PayloadBase, Output
  #Generated      written by opencore build, never read for a boot: the version and date (Version, Made), each
                  file's SHA-256 (Files: validate warns of a file changed since), the config it made (Config) and
                  the device package's files as it made them (MadeFiles), from which the next build tells your
                  changes apart and keeps them
```

## 3. Setup

### 3.1 Directory Structure

```
EFI/
  BOOT/
    BOOTAA64.EFI          HackiOS's loader (OpenCore: BOOTx64.efi)
  OC/
    config.plist          this manual's subject
    DeviceTree/           board.dts, soc.dtsi, README.md (OpenCore: ACPI/)
    Kernel/kernel         the HackiOS kernel
    RamDisk/              root.img and the launchd it is made with
    Tools/startup.sh      commands run at every start (OpenCore: Tools/)
    Firmware/fw-*/        the phone's own firmware, by part
    UEFI/                 OpenDuet.bin (OpenCore's UEFI), device-tree.dtb (the phone's own, for ABL)
    Darwin/               root.apfs, identity.bin: Darwin from your own IPSW
    Logs/                 what the phone said
```

### 3.2 Installation and Upgrade

`opencore build DUMP` writes the folder. Building again keeps `OC/Tools/startup.sh` and writes everything else anew.
A folder made by 0.1 (`EFI/HAKIOS/`) is made again in this layout, its UEFI files and logs kept. A config made by 0.2
still loads: its new keys take their failsafes, and `Banner` and `BannerColors` are left unread (warnings).
A config made before 0.4 has no `console_scale=2`: add it to `boot-args` for the larger font.

### 3.3 Contribution

The repository is laid out as OpenCorePkg: `Platform/OpenCore` (the commands), `Platform/OpenLaunchd` (the program
the phone runs), `Library/Oc*Lib` (one library per job), `Include/Devices.json` (known ports),
`Utilities/ocvalidate`, `Docs/`. A new key goes into `Library/OcConfigurationLib.py`'s `SCHEMA` with its failsafe,
into `Docs/Sample.plist`, and into this manual.

### 3.4 Debugging

| To see | Do |
| --- | --- |
| what the kernel said, from a phone | `opencore boot EFI --secs 60`, then in Android `opencore log out/NAME` (root) |
| the same over USB | `opencore run EFI` (a UEFI that gives the loader USB) |
| the screen, without a phone | `opencore qemu EFI`, or `--until TEXT --screenshot FILE` |
| what is wrong with the config | `opencore validate EFI` |

## 4. Booter

### 4.1 Introduction

How the phone gets to the loader: which phone, which boot image, which loader.

### 4.2 Properties

1. **`Fastboot`**\
   **Type**: `plist dict`\
   **Description**: the phone's bootloader, as `fastboot` sees it. See 4.3.

2. **`Loader`**\
   **Type**: `plist dict`\
   **Description**: HackiOS's loader. See 4.4.

### 4.3 Fastboot Properties

1. **`Product`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string (an error: nothing is booted)\
   **Description**: what the phone's fastboot answers to `getvar product`, `ro.product.device` in Android
   (`redwood`). `opencore boot` starts nothing on a phone that answers another name. A bootloader that calls the
   phone by another name (its platform's, say) is added after a comma: `redwood,taro`.

2. **`HeaderVersion`**\
   **Type**: `plist integer`\
   **Failsafe**: `1`\
   **Description**: the Android boot image header `fastboot boot` is given: `0` to `4`. The phone's own when it is 0,
   1 or 2; else 1, which ABLs of every generation take from `fastboot boot` (the device trees appended to the kernel).
   3 and 4 are made too, for an ABL that takes nothing older; their trees come from the phone's `vendor_boot`.

3. **`OsVersion`**\
   **Type**: `plist integer`\
   **Failsafe**: `0` (an error with header 3 or 4, a warning below)\
   **Description**: the boot image header's `os_version`, as `mkbootimg` packs it: the Android version and its
   security patch level. `opencore build` takes the phone's own boot image's, else its Android's
   (`ro.build.version.release`, `ro.build.version.security_patch`). A Pixel's bootloader refuses an image without it:
   "boot.img missing cmdline or OS version".

4. **`Cmdline`**\
   **Type**: `plist string`\
   **Failsafe**: `opencore`\
   **Description**: the boot image header's own command line. OpenDuet does not read it; it is there because some
   bootloaders refuse an image whose command line is empty.

5. **`PageSize`**\
   **Type**: `plist integer`\
   **Failsafe**: `2048`\
   **Description**: the boot image's page size for header 0, 1 and 2: `2048`, `4096` or `16384` (3 and 4 are always
   4096). `opencore build` takes the phone's own boot image's.

6. **`Avb`**\
   **Type**: `plist dict`\
   **Description**: an Android Verified Boot footer on the image, as `avbtool add_hash_footer` writes it. A bootloader
   that no longer reads the header's `os_version` takes it from here (a Pixel's: its own boot image has the header's
   fields empty, and an image without the footer gets "boot.img missing cmdline or OS version"). The footer is not
   signed: an unlocked bootloader boots it, as it boots a Magisk-patched image. `opencore build` fills it from the
   phone's own boot image (`opencore dump --root`, or the stock image put at `DUMP/boot/boot.img` by hand).

   - **`Footer`** (`plist boolean`, failsafe `false`): add the footer.
   - **`PartitionSize`** (`plist integer`, failsafe `0`): the image is padded to this size and the footer is in its
     last 64 bytes, as on the phone's boot partition. `0`: as small as it can be.
   - **`Properties`** (`plist dict` of strings, failsafe empty): AVB properties, the stock image's, for example
     `com.android.build.boot.os_version` `13` and `com.android.build.boot.security_patch` `2023-08-05`.
   - **`KernelCmdline`** (`plist array` of strings, failsafe empty): kernel command line descriptors, the stock
     image's.

### 4.4 Loader Properties

1. **`Path`**\
   **Type**: `plist string`\
   **Failsafe**: `BOOT/BOOTAA64.EFI`\
   **Description**: HackiOS's `loader.efi`.

2. **`FramebufferBase`**\
   **Type**: `plist integer`\
   **Failsafe**: `0` (a warning)\
   **Description**: the framebuffer's address, from the splash region in the phone's device tree (`0xE1000000` on
   redwood). The loader knows the board by it.

## 5. DeviceTree

### 5.1 Introduction

The phone's hardware, as the HackiOS kernel reads it: where OpenCore has ACPI. `OC/DeviceTree` is a HackiOS device
package: HackiOS's `tools/device.py add EFI/OC/DeviceTree` takes it as it is, and the kernel and loader built after
know the phone. For a Qualcomm phone it is written by HackiOS's own board tool from the phone's tree; for another chip
it is a draft.

### 5.2 Properties

1. **`Board`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/DeviceTree/board.dts`\
   **Description**: the phone: its name, screen and panel, its parts and which are turned on (`features`, none at
   first), and the nodes OpenCore adds: `loader` (`fb-base`), `uefi` (`fd-base`, `fd-size`, `header-version`),
   `boot` (`fastboot-product`, `cpus`, `bootargs`).

2. **`SoC`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/DeviceTree/soc.dtsi`\
   **Description**: the chip: the register window (`io-base`, `io-size`), GIC, UFS, cores and which are small, PSCI.

## 6. Kernel

### 6.1 Introduction

What the loader starts, and what with.

### 6.2 Properties

1. **`Path`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/Kernel/kernel`\
   **Description**: the HackiOS kernel, built by HackiOS's `makedefs/build.sh` with the phone's package in it.

2. **`RamDisk`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/RamDisk/root.img`\
   **Description**: the small root booted when there is no Darwin; `rd=md0` is added to the boot arguments. Made by
   `opencore root EFI` from the config (`Misc > Boot`, `Misc > Tools`).

3. **`RootImage`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/Darwin/root.apfs`\
   **Description**: Darwin made from your own IPSW. When the file is there, it is booted instead of `RamDisk`.

4. **`Identity`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/Darwin/identity.bin`\
   **Description**: sent with `RootImage`.

5. **`Resident`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string (none)\
   **Description**: an image the loader copies to its resident place, where a resident loader keeps one sent over
   USB: it is the root (md0), and the RAM disk (`RootImage` or `RamDisk`) is md1. For a Darwin boot whose system
   is on the phone's own `darwin` partition: the RAM part, `flashboot.apfs`, here, and `root26-darwin.apfs` as
   `RootImage`. OpenDuet gives the loader no USB, so this is how such a boot goes through OpenCore. A HackiOS loader
   from the `resident` payload entry on is needed (an older one ignores it). `opencore build --resident FILE`.

6. **`BootLogo`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string (none: the loader and the kernel write their logs on the screen)\
   **Description**: a picture for the screen while the phone starts: a PNG (8 bits a channel, RGB or RGBA, not
   interlaced), HackiOS's own mark for instance. `opencore pack` makes it 288 pixels wide over black and puts it into the
   payload entry `bootlogo`; the loader then shows it centred on black instead of its log, and the kernel's progress
   bar goes under it (the window server's shaders, compiled on the first start, then read from their cache). A HackiOS
   loader from the `bootlogo` payload entry on is needed (an older one ignores it).

7. **`Firmware`**\
   **Type**: `plist array`\
   **Failsafe**: Empty\
   **Description**: the phone's firmware, a folder an entry. See 6.3.

### 6.3 Firmware Properties

1. **`Comment`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: what the firmware is for: GPU, Wi-Fi, Audio DSP, Compute DSP, Modem, Vibration motor, Bluetooth,
   Camera, Touch screen.

2. **`Path`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: its folder: `OC/Firmware/fw-gpu` and so on, as HackiOS names them.

3. **`Files`**\
   **Type**: `plist integer`\
   **Failsafe**: `0`\
   **Description**: how many files it had at build time.

## 7. Misc

### 7.1 Introduction

The boot menu, logs, security and the commands run at the start.

### 7.2 Properties

1. **`Boot`**\
   **Type**: `plist dict`\
   **Description**: the boot menu. See 7.3.

2. **`Debug`**\
   **Type**: `plist dict`\
   **Description**: logs. See 7.4.

3. **`Security`**\
   **Type**: `plist dict`\
   **Description**: See 7.5.

4. **`Tools`**\
   **Type**: `plist array`\
   **Failsafe**: Empty\
   **Description**: scripts whose commands run at every start. See 7.6.

### 7.3 Boot Properties

1. **`PickerMode`**\
   **Type**: `plist string`\
   **Failsafe**: `Builtin`\
   **Description**: `Builtin`, the one there is: OpenCore's builtin picker, drawn by OpenCore's launchd on the phone's
   console. See 7.7.

2. **`ShowPicker`**\
   **Type**: `plist boolean`\
   **Failsafe**: `true`\
   **Description**: the boot menu at the start. `false`: entry 1 at once.

3. **`Timeout`**\
   **Type**: `plist integer`\
   **Failsafe**: `5`\
   **Description**: seconds before entry 1 is taken. `0` waits for a choice, which a phone without a keyboard never
   makes (a warning).

4. **`HideAuxiliary`**\
   **Type**: `plist boolean`\
   **Failsafe**: `false`\
   **Description**: hides entries 3 and 4, Restart and Shutdown.

5. **`Screen`**\
   **Type**: `plist dict`, optional\
   **Description**: `Columns` and `Rows` (`plist integer`): the console in characters, the display's pixels divided
   by the font's size: 8 × 16, or 16 × 32 with `console_scale=2` (67 × 75 on a 1080 × 2400 screen). The bar at the
   bottom is placed by it. Left out: 80 × 25.

### 7.4 Debug Properties

1. **`Logs`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/Logs`\
   **Description**: where the logs brought back from the phone are kept: `run-*.log`, `shell-*.log`, `qemu.log`.

2. **`ReturnAfter`**\
   **Type**: `plist integer`\
   **Failsafe**: `0`\
   **Description**: seconds after which the kernel returns to the loader, which keeps its log and the kernel's in the
   phone's `logdump` partition and restarts the phone. `0`: never. `opencore boot --secs N` sets it for one boot.

### 7.5 Security Properties

1. **`AllowFlashWrite`**\
   **Type**: `plist boolean`\
   **Failsafe**: `false`\
   **Description**: `false`: nothing is written to the phone's storage. `true` lets `ufs_write=1` through in
   `boot-args`, and only for a Darwin data volume on the flash (`var_apfs=1` with `root_apfs=`): the kernel confines its
   writes to that volume's window of its own partition, past the system image, as on an iPhone where `/private/var` is
   kept. Without `var_apfs=1` and `root_apfs=` it is an error.

### 7.6 Tools Properties

1. **`Comment`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: what the script is for.

2. **`Enabled`**\
   **Type**: `plist boolean`\
   **Failsafe**: `false`\
   **Description**: its commands run at the start of entry 1, in the order of the array.

3. **`Path`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: the script, `OC/Tools/startup.sh`: a command a line, `#` for a comment. After a change:
   `opencore root EFI`.

### 7.7 Boot Menu

As OpenCore's builtin picker:

```
OpenCore Boot Menu (HackiOS OpenCore 0.4.0)

* 1. HackiOS (RAM disk)
  2. HackiOS Shell (no startup commands)
  3. Restart
  4. Shut Down

Choose the OS (default 1, timeout 5):
```

A number and Enter picks an entry (where there is a keyboard: QEMU's console); Enter alone, or the timeout, entry 1.
The menu is drawn whole every second, so that the kernel's lines do not stay in it.

Its size is the console's. XNU's console font is 8 × 16 pixels, small on a phone; `console_scale=2` in `boot-args`
(there by default) has the HackiOS kernel draw it at 16 × 32, as OpenCore's `UIScale` 2 does on a Mac: the menu, the
log and the shell alike. A kernel from before that change ignores the argument and draws at 8 × 16.

After the choice the screen is emptied, and the log goes on as OpenCore's debug log: `SS:mmm SS:mmm OC: ...`, the
time since the start and since the line before. Then the kernel's description, the startup commands with a thin bar
at the bottom, and the shell's `#`. `opencore shell` batches skip the menu.

## 8. NVRAM

### 8.1 Introduction

A phone has no NVRAM for HackiOS. The section keeps OpenCore's form so that `boot-args` is where it is on a Mac.
They go to the kernel in the payload, and OpenDuet also serves them as the UEFI variable `boot-args` under Apple's
GUID, kept in RAM for that boot, as OpenCore's `NVRAM > Add` puts it on a Mac; a UEFI program may set variables of
its own there, and a restart forgets them.

### 8.2 Properties

1. **`Add`**\
   **Type**: `plist dict`\
   **Description**: `7C436110-AB2A-4BBB-A880-FE41995C9F82` (Apple's GUID) > `boot-args`. See 8.3.

### 8.3 boot-args

1. **`boot-args`**\
   **Type**: `plist string`\
   **Failsafe**: `-v cpus=1 console_screen=1 console_scale=2 launchd_unsecure_cache=1 thermal=0`\
   **Description**: the kernel's boot arguments, put in the payload. `ufs_write`, which writes to the phone's
   storage, is an error.

| Argument | Why it is there |
| --- | --- |
| `-v` | the kernel's log on the screen |
| `cpus=1` | one core, until the phone's others are seen starting |
| `console_screen=1` | the console on the display |
| `console_scale=2` | the console's font at 16 × 32: the menu, the log and the shell twice as large (7.7) |
| `launchd_unsecure_cache=1` | launchd from the RAM disk without a signed cache |
| `thermal=0` | HackiOS's thermal limiter writes a line a second, which scrolls the screen away |

## 9. PlatformInfo

### 9.1 Introduction

Who the phone is, and whose Apple files Darwin is made from.

### 9.2 Properties

1. **`Generic`**\
   **Type**: `plist dict`\
   **Description**: the Apple device. See 9.3.

2. **`Phone`**\
   **Type**: `plist dict`\
   **Description**: the phone. See 9.4.

### 9.3 Generic Properties

1. **`SystemProductName`**\
   **Type**: `plist string`\
   **Failsafe**: `iPhone12,1`\
   **Description**: the Apple device whose IPSW Darwin is made from.

2. **`SystemName`**\
   **Type**: `plist string`\
   **Failsafe**: `iPhone 11`\
   **Description**: its name.

3. **`System`**\
   **Type**: `plist string`\
   **Failsafe**: `iOS`\
   **Description**: `iOS` or `iPadOS`.

4. **`Build`**\
   **Type**: `plist string`\
   **Failsafe**: `24B119`\
   **Description**: the IPSW's build (27.2).

### 9.4 Phone Properties

1. **`Codename`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: `ro.product.device`: the board's name in the kernel and the loader.

2. **`Maker`**, **`Model`**, **`MarketName`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: for people: `Xiaomi`, `M2006J10C`, `POCO X5 Pro 5G`.

3. **`Vendor`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string (an error)\
   **Description**: whose chip: `qualcomm` boots. `mediatek` is dumped and drafted, not booted (an error), as are the
   rest.

4. **`SoC`**, **`SoCName`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: `sm7325`, `Snapdragon 778G`.

5. **`Android`**, **`Fingerprint`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: the Android the dump was read from.

## 10. UEFI

### 10.1 Introduction

What the loader runs under: OpenDuet, OpenCore's own UEFI, made from source (`Platform/OpenDuet`) at every build. No
Mu-Silicium and no port per phone:

1. `fastboot boot` sends the boot image; ABL decompresses its kernel -- OpenDuet with the payload behind it -- and
   starts it as Linux, with the phone's device tree, which ABL picks from the boot image's and fills in (the memory,
   the reserved regions).
2. OpenDuet reads the memory and the reserved regions from that tree, maps what is free (1:1, cached; the reserved
   regions not at all, the screen uncached), copies the payload to `PayloadBase`, and gives the loader its UEFI: the
   memory map, pages and pool, the screen (GOP), a timer, text, reset through PSCI.
3. It loads `loader.efi` from the payload and starts it. The loader starts the kernel.

On the phone's screen, before the loader's own: a white stripe (OpenDuet started), blue (MMU on), green (payload in
place), yellow (loader started). A red screen: it stopped there. `opencore qemu EFI --duet` runs the same boot in
QEMU, its log on the serial port.

### 10.2 Properties

1. **`Driver`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/UEFI/OpenDuet.bin`\
   **Description**: OpenDuet, as `opencore build` makes it (LLVM: `clang`, `ld.lld`, `llvm-objcopy`).

2. **`DeviceTree`**\
   **Type**: `plist string`\
   **Failsafe**: `OC/UEFI/device-tree.dtb`\
   **Description**: the device trees in the boot image, which ABL picks the phone's from and lays `dtbo`'s overlays
   on: the stock boot image's, as they are.

3. **`DeviceTreeFrom`**\
   **Type**: `plist string`\
   **Failsafe**: Empty string\
   **Description**: where they came from: `the stock boot image` (`opencore dump --root`), `the HackiOS port`,
   `given` (`--dtb`), or `live`: the running tree, overlays already on it, which ABL may refuse (a warning).

4. **`PayloadBase`**\
   **Type**: `plist integer`\
   **Failsafe**: `0xF0000000`\
   **Description**: where OpenDuet puts the payload, and where HackiOS's loader looks for it (its `PAYLOAD_BASE`). 64
   MiB from there must be free RAM on the phone; a reserved region there is an error.

5. **`Output`**\
   **Type**: `plist dict`\
   **Description**: the screen the phone's bootloader left lit, at `Booter > Loader > FramebufferBase`: `Width`,
   `Height` (`plist integer`, pixels, as Android reports them) and `Stride` (pixels a line; `0`: `Width`). OpenDuet
   gives it to the loader as GOP, 32 bits a pixel. No size: no screen (a warning).

## 11. Troubleshooting

| Seen | Do |
| --- | --- |
| `No phone` | another cable or port; "Allow" on the phone; on Linux, the udev rules |
| the phone does not show in fastboot | it can take over a minute on a Mac; `fastboot devices` |
| `The bootloader is locked` | unlock it with the maker's tool (it erases the phone) |
| only the kernel's text, no boot menu | `opencore boot EFI --secs 60`, then `opencore log out/NAME`: the whole log |
| `does not name the board` | `tools/device.py add EFI/OC/DeviceTree` in HackiOS, build the kernel and loader again |
| `made by OpenCore 0.1` | `opencore build out/NAME/dump` |
| a red screen after `fastboot boot` | OpenDuet stopped: the reason is written under the stripes; `opencore qemu EFI --duet` |
| ABL refuses the image | `opencore dump --root`, then build again: the stock boot image's device trees |
| back to Android | hold power 15 s |

## 12. Tips and Tricks

- Straight to the shell, no menu: `Misc > Boot > ShowPicker` `false`, then `opencore root EFI`.
- A command at every start: a line in `OC/Tools/startup.sh`, then `opencore root EFI`.
- Commands once, from the computer: `opencore exec EFI "ls /" "df"`.
- The menu, the log and the shell without a phone: `opencore qemu EFI`; type a number and Enter to choose.
- `opencore build` again (a new dump, a new kernel) keeps what you changed in config.plist since the last build,
  and says which keys; what you did not change is made new from the dump. So does `OC/DeviceTree/board.dts` and
  `soc.dtsi` changed by hand: they stay, and the ones made now go beside them as `board.dts.made` to compare.
- What a config lacks, before a boot: `python3 Utilities/ocvalidate/ocvalidate.py EFI/OC/config.plist`.
