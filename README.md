# What is this kernel?

HackiOS XNU is Apple's XNU, the kernel of Darwin, made to boot on Qualcomm phones and in QEMU. XNU joins the Mach kernel
of Carnegie Mellon University with parts of FreeBSD and a C++ framework for drivers, IOKit. Apple publishes its source,
but not an iPhone's drivers nor the closed parts iOS needs: those are what this repository adds, with the loader that
starts the kernel on a phone and the tools that build Darwin's images.

It is made from `xnu-12377.121.6` and runs Darwin 26 and 27.

There are no Apple files here: no firmware, no IPSW, no system image, no screenshot. You make them on your own machine
from files you have.

| What | State |
| --- | --- |
| Darwin 27.2 (24B119) | Home screen on a Snapdragon 780G phone, booted from RAM, drawn in software (`gpu=0`). Lock screen in QEMU. |
| Darwin 26.6.2 (23G90) | Home screen on the same phone, first on 31 October 2026. |
| Written, not yet seen on a phone | Bluetooth (`bt=2`), the kernel's own UFS driver (`phone_perf`), one image for a phone, iOS as an Android GSI (`gsi/`). Covered by the host tests and, where possible, by QEMU. |
| Not working | What Darwin draws with the GPU (app icons, Liquid Glass) while the GPU is off. |

"Seen on a phone", "runs in QEMU" and "passes the host tests" are three different things here.

Documentation: [doc/README.md](doc/README.md), in Simplified Chinese: [中文](doc/README.md#中文).

## The XNU Source Tree

The tree is laid out as Apple's is. A file of ours is at the path it has in Apple's tree, and Apple's own files are not
copied here: `makedefs/assemble.sh` fetches the pinned release, puts our files into it and applies the patches of
`makedefs/patches`.

  * `config` - The machine's build configuration
  * `SETUP` - What a build is: `build.config.*`, the Kconfig fragments, the boot arguments of each kind of run, the products
  * `EXTERNAL_HEADERS` - Headers of Apple's closed parts that the open release lacks
  * `libkern` - The code signing policy in the place of Apple's (`amfi`)
  * `libsyscall` - `libmini`, the small C library of the first programs Darwin runs
  * `makedefs` - The pinned release, the patches to Apple's files, and the scripts that assemble, check and build the kernel
  * `osfmk` - Mach's part: the other processors, interrupts, the profiler (`arm64`), and the cryptography (`minicrypto`)
  * `pexpert` - The machine's header, and the boards: a phone is described here as data (`boards`)
  * `iokit` - Stand-ins for Apple's closed kernel extensions: the display, IOSurface, the GPU service, the keystore, the battery
  * `bsd` - The drivers, a directory for each kind (`dev/board`), APFS and the file system in memory (`miscfs`), the headers shared with programs (`sys/board`)
  * `tools` - Tools for boards, images, logs, QEMU and the phone on the bench (`bench`)
  * `tests` - The tests, none of which needs a phone
  * `doc` - The documentation, by subject

What Apple's tree has no place for:

  * `boot` - The loader that starts the kernel from UEFI (`loader`) and the OpenCore kit (`opencore`)
  * `userland` - Darwin's user space: the image builders, the libraries put into its programs, its first programs
  * `graphics` - Arcturus Engine, the Metal driver
  * `gsi` - iOS as an Android GSI: the kernel as a Linux program, Android's side of it, the image's build
  * `firmware` - Where your phone's own files go. None are in the repository

Each directory, and what it is in the tree that is compiled: [doc/layout.md](doc/layout.md).

## How to Build XNU

### Prerequisites

On Linux: clang and lld, or theos' toolchain, an iPhoneOS SDK, Python 3.12 or newer and git. On a Mac: Xcode and LLVM from
Homebrew. Both can be looked over by a script, which changes nothing with `--check`:

    tools/setup-ubuntu.sh --check
    tools/setup-macos.sh --check

[doc/building/building.md](doc/building/building.md) has what each build needs.

### Building a `DEVELOPMENT` Kernel

    makedefs/build.sh

The first run makes the tree beside the repository (`../xnu-12377-darwin`), then what the build depends on, then the kernel:
`BUILD/obj/mach.development.bcm2837` in that tree. Later runs bring the tree up to date and compile what changed.

One kernel serves every board it was built with. A phone's package is brought in first, or the kernel knows only QEMU's
machine:

    tools/device.py add NAME

### Building with LLVM's Tools

Every file compiled and the kernel linked with no theos, and the warnings of our own files listed:

    make kernel-check

### Build Options

  * `BUILD_CONFIG` - The file of `SETUP` the build reads. Default `build.config.arm64`
  * `KERNEL_CONFIG` - `DEVELOPMENT`, or `RELEASE` without the assertions and the debugger's hooks
  * `KCONFIG_FRAGMENTS` - Which drivers the kernel starts: `darwin` (all), `phone`, `qemu`, `bringup`, or files of your own
  * `XNU_SRC` - Where the assembled tree is
  * `XNU_WARNINGS=1` - List the compiler's warnings in our own files
  * `JOBS` - How many files at a time

### Other Makefile Options

`make` alone lists them all.

  * `make check` - Every check that needs no phone
  * `make loader` - The loader
  * `make image DEVICE=NAME` - One image of the loader, the kernel and the boot arguments
  * `make qemu` - Boot the kernel in QEMU and run its own tests
  * `make gsi-check` - What each layer of the GSI still needs
  * `make arcturus` - Build and test the graphics engine

## Working on the Kernel

A file of ours is edited here, and the next build brings it into the tree:

    $EDITOR bsd/dev/board/power/thermal.c
    makedefs/build.sh

One of Apple's is edited in the tree, and the work taken back as a change of the patch it belongs to
(`makedefs/patches/series`):

    $EDITOR ../xnu-12377-darwin/bsd/kern/kern_exec.c
    makedefs/export.sh ../xnu-12377-darwin

[makedefs/README.md](makedefs/README.md) has the rest.

## Building Boot Images

A phone boots one file made of the loader, the kernel and its boot arguments:

    tools/image.py build --board NAME

Darwin's own images are made from your IPSW:

    userland/darwin/userland/inj26.sh
    userland/darwin/userland/root26-darwin.sh

Or, for a phone's whole kit in `out/target/product/NAME`:

    source SETUP/envsetup.sh
    lunch darwin_redwood-userdebug
    mka bootimage
    mka package

More: [doc/building/images.md](doc/building/images.md).

## Booting on a Target Machine

### In QEMU

    make qemu

[doc/boot/qemu.md](doc/boot/qemu.md)

### On a Phone

The kernel is started from RAM. Nothing here writes the phone's storage, and a restart brings Android back.

    tools/bench enter
    tools/bench ramdisk IMAGE
    BENCH_DEFCONFIG=NAME tools/bench run

On a phone's first day NAME goes `phone_first`, `phone_look`, `phone_metal`, `phone_ufs_check`, `phone_perf`;
`tools/defconfig.py --list` names them all. What each run must say: [doc/boot/phone-test.ru.md](doc/boot/phone-test.ru.md).

### On a New Phone

A phone is data, not code: a `board.dts` and a `soc.dtsi`. [doc/porting/porting.md](doc/porting/porting.md) goes through it,
and [doc/porting/porting-checklist.md](doc/porting/porting-checklist.md) is the same on one page. The POCO X5 Pro's files
(redwood) are in repositories of their own, `poco-x5-pro-device` and `poco-x5-pro-uefi`.

## Creating tags

In the assembled tree, as in Apple's:

    cd ../xnu-12377-darwin
    make tags       # for vi
    make TAGS       # for emacs
    make cscope     # the cscope database

## Adding Files and Headers

  * A driver goes into its kind's directory of `bsd/dev/board`. `tools/new-driver.py NAME --in KIND` starts one, with its
    test ([doc/drivers/writing-a-driver.md](doc/drivers/writing-a-driver.md)).
  * A header the kernel's parts share goes into `bsd/sys/board`, and what programs read too into `bsd/sys/board/uapi`.
  * A new source is named in Apple's lists (`bsd/conf/files`, `osfmk/conf/files.arm64`), which are changed in the
    tree and exported.
  * Every file belongs to a part of [doc/MAINTAINERS](doc/MAINTAINERS). `make check` says which does not.

## Conditional Compilation

Whether a driver is started is asked of `kconfig.h`, which is made of the fragments in `SETUP/configs/kconfig`:

    if (CONFIG_QCOM_THERMAL)
        darwin_thermal_init();

What a board has is not a matter of compilation: `darwin_board_has()` asks its board file when the kernel starts. See
[doc/building/kconfig.md](doc/building/kconfig.md) and [doc/features.md](doc/features.md).

## Debugging XNU

  * `tools/logcheck.py LOG` - What a run's log says, part by part: what came up, what stopped, and the line that says why
  * `tools/qemu-kernel.sh KERNEL --interactive` - The kernel in QEMU with this terminal as its console
  * `makedefs/syntax-check.sh --analyze` - clang's static analyzer over our files
  * [doc/boot/boot-args.md](doc/boot/boot-args.md) - Every boot argument the kernel reads
  * [doc/debugging/troubleshooting.md](doc/debugging/troubleshooting.md) - What a message or a symptom means

## Testing the Kernel

    make check

For a change to the kernel also `makedefs/verify.sh` (the release and the patches assemble, and export back the same) and
`makedefs/syntax-check.sh`. [tests/README.md](tests/README.md) says how a driver runs without a kernel.

## Contributing

  * One topic a commit. The subject starts with what it touches (`bsd/dev/board/thermal:`), the body says why.
  * Nothing of Apple's, of a phone maker's or of a vendor's is committed: `tools/check-publishable.sh` looks.

More: [CONTRIBUTING.md](.github/CONTRIBUTING.md).

## Developers

  * @oodze
  * @netusd
  * @chainarb
  * @wryzzew
  * @hxfuxyyXD
  * 🇨🇳 @hualuo520, Rhaenja Hun｜杭润嘉, Developer / Sponsor

## License

What extends Apple's kernel and what came from Darwin is under the Apple Public Source License 2.0
([APPLE_LICENSE](APPLE_LICENSE)). The rest of our work is MIT ([LICENSE](LICENSE)). [NOTICE.md](NOTICE.md) says which file has
which.
