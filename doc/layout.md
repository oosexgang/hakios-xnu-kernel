# Where everything is

The repository is laid out as Apple's xnu is. A file of the kernel's is at the path it has in Apple's tree, from the top
of the repository. Apple's own files are not here: `makedefs/UPSTREAM` pins the release, and `makedefs/assemble.sh` makes
the tree that is compiled out of it, our files and the patches. `makedefs/export.sh` takes work done in that tree back.

A few directories are kept apart here and are another directory of the tree: the drivers, by kind, and the GSI's. The
third column has those; where it is empty, the path is the same, or the files are not the kernel's.
`makedefs/lib.sh` holds both lists (`OVERLAY_DIRS`, `OVERLAY_PLACES`), and `tools/kernel-view.sh DIR` lays our files out at
their paths in the tree for the host's tests. A `README.md` and a `Kconfig` in these directories stay in the repository.

## The kernel

| Directory | What | In the tree that is compiled |
| --- | --- | --- |
| `bsd/dev/board/`: `core/`, `soc/`, `input/`, `net/`, `gpu/` ... | The drivers, a directory for each kind, and what they share ([bsd/dev/board/README.md](../bsd/dev/board/README.md)). | `bsd/dev/board/`, all in one |
| `bsd/kern/` | What Darwin asks of the kernel's policy: the MAC policy, the sandbox's extensions. | |
| `bsd/miscfs/apfs/`, `bsd/miscfs/ramfs/` | Our APFS, read and written, and the file system in memory. `tools/apfs/` makes and checks APFS images on this machine from the same sources. | |
| `bsd/sys/board/`, `bsd/sys/board/uapi/` | The headers the kernel's parts share, and those programs read too. | |
| `config/` | The machine's build configuration. | |
| `EXTERNAL_HEADERS/` | The headers of Apple's closed parts. | |
| `iokit/Kernel/` | The stand-ins for Apple's closed kernel extensions. | |
| `libkern/amfi/` | The stand-in for AMFI: entitlements and code signing policy. | |
| `libsyscall/libmini/` | The small C library the first programs are linked with. | not the kernel's |
| `osfmk/arm64/` | The other processors through PSCI, the GICv3, idle times, the arm64e instructions an ARMv8.2 core lacks, the way back to the loader, the profiler. | |
| `osfmk/minicrypto/` | The kernel's cryptography provider in place of corecrypto ([crypto.md](security/crypto.md)). | |
| `pexpert/pexpert/arm64/` | The machine's header (`BCM2837.h`). | |
| `pexpert/boards/` | The boards: a `board.dts` and its `soc.dtsi` each, the emulator's and the template here, a phone's brought in from the `devices` branch (`tools/device.py add NAME`). `devices/` at the top, where they were, is still looked in. | not the kernel's: its tables are made of them |
| `makedefs/` | Apple's release as it is pinned (`UPSTREAM`), the topic patches to its files (`patches/`), and the tools that assemble, export, check and build the tree. [makedefs/README.md](../makedefs/README.md). | not the kernel's |
| `SETUP/` | What a build is. `build.config.*`: `common`, `arm64` and `arm64.llvm` (the kernel), `loader`, `qemu` (the emulator), `darwin27` (the images), `gsi` (the Android GSI), `bench` (a run on the phone), `release` (the sources published). `configs/`: `*_defconfig`, the boot arguments of each kind of run (`tools/defconfig.py`), and the Kconfig fragments. `device/`: the products. `envsetup.sh`: `lunch` and `mka`. | not the kernel's |

## Around it

| Directory | What |
| --- | --- |
| `boot/loader/` | The loader: the UEFI application that starts the kernel, and the tools that pack its payload and the phone's boot image; `uefi/`, the changes every UEFI port needs. |
| `boot/opencore/` | The OpenCore kit ([opencore.md](boot/opencore.md)). |
| `userland/init/` | The first programs Darwin runs: `stage0`, `init` (process 1 until Apple's launchd), `var_store`. |
| `userland/darwin/` | Darwin's user space: the tools that unpack an IPSW and build the images from it (`tools/`), and the inserted libraries (`userland/`). [userland/darwin/README.md](../userland/darwin/README.md). |
| `userland/components/` | The parts that make a subsystem of Darwin work, a directory each; `upstream.dts`, everything taken from elsewhere. |
| `userland/userland/`, `userland/tools/` | The small image's own programs and libraries and the script that builds it, with the phone's firmware it takes from `../fw-*`. [userland/README.md](../userland/README.md). |
| `userland/arcturus/` | Arcturus Engine: Metal on the phone's GPU or its processor. `core/`, `compiler/`, `adreno/`, `cpu/`, the plug-in in `metal/`, the parts in Rust in `rust/`. [userland/arcturus/README.md](../userland/arcturus/README.md). |
| `gsi/` | iOS as an Android GSI ([gsi.md](gsi/gsi.md)). The kernel's part: `kernel/` is `osfmk/gsi/` in the tree, `drivers/` is `bsd/dev/gsi/`, `iokit/`, `pexpert/` and `config/` go beside the others of theirs. Android's side: `host/`, `stub/`, `gpud/`, `daemons/`. The image's build: `build.sh`, `layers/`, `files.list`, `image/`. |
| `firmware/` | A phone's own files, never committed. [firmware/README.md](../firmware/README.md) says which. |
| `tools/` | What the builds and the checks run, and what a person does: boards, devices, images, logs, QEMU, setting a machine up, a release. `bench` is the phone on the bench; `arm64/` has `pacstrip` (arm64e made to run without pointer authentication); `samples/`, starting points to copy. [tools/README.md](../tools/README.md). |
| `tests/` | The tests that need no phone: the drivers on the host and under `qemu-aarch64` against models of their hardware, the loader in QEMU, the tools. [tests/README.md](../tests/README.md). |
| `doc/` | Everything else to read, by subject ([README.md](README.md) lists it); `MAINTAINERS` (each part's files, tests and documents; `tools/tests-for.py` reads it), `CHANGELOG.md`. |

At the top, beside them: `Makefile` (`make` lists what it does), `APPLE_LICENSE` and `LICENSE` ([NOTICE.md](../NOTICE.md) says
which file has which), `.clang-format` and `.editorconfig` (the style, for an editor), `.github/` (how to contribute, the
check every push runs, the issue forms).

Made here and never committed (`.gitignore`): `build/` (the boards' tables, images, releases, the repositories phones
were brought in from), `logs/` (tools/bench's), `firmware/NAME/` (a phone's UEFI build and its own files), a phone's package
in `pexpert/boards/NAME/` once brought in, and `boot/loader/identity.h` (made from your IPSW).

Where a file was before: [migrating.md](building/migrating.md).
