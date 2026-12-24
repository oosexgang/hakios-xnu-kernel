# HackiOS-XNU kernel

Apple's XNU kernel (`xnu-12377.121.6`, Darwin 26 and 27) made to boot on Qualcomm phones and in QEMU.
On top of Apple's release there is a loader, drivers, and replacements for Apple's closed parts.

No Apple files are in this repository: no firmware, no IPSW, no system images, no screenshots. You make them on
your own machine from files you have.

Documentation in Simplified Chinese: [中文](Documentation/README.md#中文).

## Status

| What | State |
| --- | --- |
| Darwin 27.2 (24B119) | Home screen on a Snapdragon 780G phone, booted from RAM, drawn in software (`gpu=0`). Lock screen in QEMU. |
| Darwin 26.6.2 (23G90) | Home screen on the same phone, first on 31 October 2026. |
| Written, not yet seen on a phone | Bluetooth (`bt=2`), the kernel's own UFS driver (`phone_perf`), one image for a phone. Covered by the host tests and, where possible, by QEMU. |
| Not working | What Darwin draws with the GPU (app icons, Liquid Glass) while the GPU is off. |

"Seen on a phone", "runs in QEMU" and "passes the host tests" are three different things here.

More: [booting Darwin](Documentation/darwin26-boot.md), [drivers](Documentation/drivers.md),
[images](Documentation/images.md), [Metal and glass](Documentation/metal-glass.md).

## Build

Unified product workflow (`envsetup.sh` / `out/target/product/<codename>/`):

    source ./envsetup.sh
    lunch darwin_redwood-userdebug
    mka bootimage        # OpenCore EFI + OpenDuet boot.img
    mka package          # out/target/product/redwood/ bundle (manifest, SHA256SUMS, zip)

Or directly step by step:

1. Kernel: `kernel/build.sh` (or `make kernel-check`, with LLVM's tools).
2. Loader & OpenCore/OpenDuet: `arch/arm64/boot/build.sh`, then `tools/opencore.sh` (or `make package DEVICE=redwood`).
3. Darwin's images: `darwin/userland/inj26.sh`, then `darwin/userland/root26-darwin.sh`.

What each step needs: [Documentation/building.md](Documentation/building.md).

## Run

In QEMU:

    make qemu

On a phone:

    ./bench enter
    ./bench ramdisk IMAGE
    BENCH_DEFCONFIG=NAME ./bench run

On a phone's first day NAME goes `phone_first`, `phone_look`, `phone_metal`, `phone_ufs_check`, `phone_perf`.
`tools/defconfig.py --list` names all the defconfigs. The runs in order and what each must say:
[Documentation/phone-test.ru.md](Documentation/phone-test.ru.md).

A new phone: [Documentation/porting.md](Documentation/porting.md), and on one page
[Documentation/porting-checklist.md](Documentation/porting-checklist.md). The Redwood (POCO X5 Pro) files are kept in the
separate `poco-x5-pro-device` and `poco-x5-pro-uefi` repositories; this kernel is not tied to one phone.

## Layout

| Directory | What |
| --- | --- |
| `boot/opencore/` | **Darwin OpenCore** & **OpenDuet** UEFI boot kit (portable Snapdragon ADB dumper, `EFI/` builder, `boot.img` packager) |
| `device/` | Declarative device and SoC product manifests (`device/common/`, `device/qcom/`, `device/xiaomi/redwood/`) |
| `arch/arm64/` | The loader, the UEFI port, the boards (`boot/dts/`), the defconfigs (`configs/`) |
| `gsi/` | iOS as an Android GSI: the kernel as a Linux program, Android's side of it, the image's build ([gsi/README.md](gsi/README.md)) |
| `drivers/` | The drivers (`board/`) and the IOKit replacements (`iokit/`) |
| `fs/` | APFS, read and written, and the file system in memory |
| `crypto/`, `security/` | The kernel's cryptography provider and the AMFI replacement |
| `init/`, `lib/` | The first programs Darwin runs and their small C library |
| `graphics/arcturus/` | **Arcturus Engine** GPU driver, PM4/GMEM scheduler, AIR→NIR→IR3 compiler, runtime plug-in & Rust helper |
| `components/` | Parts of Darwin: Apple ID, the keystore, camera, sound, brightness, wallpaper, status bar, tweaks |
| `kernel/` | Apple's release, the patches to it, and the tools that build the kernel |
| `darwin/` | Darwin 26/27 user space: the image and library builders |
| `tools/`, `workbench/`, `scripts/` | The tools, the tests that need no phone, and what you run by hand |
| `samples/` | Starting points to copy: a phone's own repository, a defconfig |

The whole map: [Documentation/layout.md](Documentation/layout.md). Who keeps what: `MAINTAINERS`.

## Contributing

* Change the file where it is kept (`drivers/power/thermal.c`), not a copy in an assembled tree.
* `make check` must pass; for a kernel change also `kernel/verify.sh` and `kernel/syntax-check.sh`.
* One topic a commit. The subject starts with what it touches (`drivers/board/thermal:`), the body says why.
* Nothing of Apple's, of a phone maker's or of a vendor's is committed: `tools/check-publishable.sh` looks.

More: [CONTRIBUTING.md](CONTRIBUTING.md).

## Developers

* @oodze
* @netusd
* @chainarb
* @wryzzew
* @hxfuxyyXD
* 🇨🇳 @hualuo520, Rhaenja Hun｜杭润嘉, Developer / Sponsor

## Licence

Our work is MIT (`LICENSES/preferred/MIT`). What extends Apple's kernel and what came from Darwin is APSL 2.0
(`LICENSES/other/APSL-2.0`). The list: [NOTICE.md](NOTICE.md).
