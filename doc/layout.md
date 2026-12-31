# Where everything is

The repository is laid out as Apple's xnu is. A file of the kernel's is at the path it has in Apple's tree, from the top
of the repository. Apple's own files are not here: `makedefs/UPSTREAM` pins the release, and `makedefs/assemble.sh` makes
the tree that is compiled out of it, our files and the patches. `makedefs/export.sh` takes work done in that tree back.

A few directories are kept apart here and are another directory of the tree: the drivers, by kind. The third column has
those; where it is empty, the path is the same, or the files are not the kernel's.
`makedefs/lib.sh` holds both lists (`OVERLAY_DIRS`, `OVERLAY_PLACES`), and `tools/kernel-view.sh DIR` lays our files out at
their paths in the tree for the host's tests. A `README.md` and a `Kconfig` in these directories stay in the repository.

## The kernel

| Directory | What | In the tree that is compiled |
| --- | --- | --- |
| `bsd/dev/board/`: `core/`, `soc/`, `input/`, `net/`, `gpu/` ... | The drivers, a directory for each kind, and what they share ([bsd/dev/board/README.md](../bsd/dev/board/README.md)). | `bsd/dev/board/`, all in one |
| `bsd/dev/gsi/` | The GSI machine's drivers, which speak to Linux and Android: disk, input, sound, sensors, camera, GNSS, Wi-Fi, the GPU. | |
| `bsd/kern/` | What Darwin asks of the kernel's policy: the MAC policy, the sandbox's extensions. | |
| `bsd/miscfs/apfs/`, `bsd/miscfs/ramfs/` | Our APFS, read and written, and the file system in memory. `tools/apfs/` makes and checks APFS images on this machine from the same sources. | |
| `bsd/sys/board/`, `bsd/sys/board/uapi/` | The headers the kernel's parts share, and those programs read too. | |
| `config/` | The machine's build configuration. | |
| `EXTERNAL_HEADERS/` | The headers of Apple's closed parts. | |
| `iokit/Kernel/` | The stand-ins for Apple's closed kernel extensions. | |
| `libkern/amfi/` | The stand-in for AMFI: entitlements and code signing policy. | |
| `osfmk/arm64/` | The other processors through PSCI, the GICv3, idle times, the arm64e instructions an ARMv8.2 core lacks, the way back to the loader, the profiler. | |
| `osfmk/gsi/` | The GSI machine: the kernel as a process of Linux, which a launcher loads (`makedefs/link-gsi.sh`). | |
| `osfmk/minicrypto/` | The kernel's cryptography provider in place of corecrypto ([crypto.md](security/crypto.md)). | |
| `pexpert/pexpert/arm64/` | The machines' headers (`BCM2837.h`, `GSI.h`). | |
| `pexpert/boards/` | The boards: a `board.dts` and its `soc.dtsi` each, the emulator's and the template here, a phone's brought in from the `devices` branch (`tools/device.py add NAME`). `devices/` at the top, where they were, is still looked in. | not the kernel's: its tables are made of them |
| `makedefs/` | Apple's release as it is pinned (`UPSTREAM`), the topic patches to its files (`patches/`), and the tools that assemble, export, check and build the tree. [makedefs/README.md](../makedefs/README.md). | not the kernel's |
| `SETUP/` | What a build is. `build.config.*`: `common`, `arm64` and `arm64.llvm` (the kernel), `loader`, `qemu` (the emulator), `bench` (a run on the phone), `release`. `configs/`: `*_defconfig`, the boot arguments of each kind of run (`tools/defconfig.py`), and the Kconfig fragments. | not the kernel's |

## Around it

| Directory | What |
| --- | --- |
| `userland/` | The user space Darwin needs on a phone: image scripts, injected libraries, first programs, their tests. A submodule, [xnu-hackios-userland](https://github.com/oosexgang/xnu-hackios-userland). |
| `modem-engine/` | Cellular modem, GSI transport, and offline Rust runtime. A submodule, [hxnu-modem-engine](https://github.com/oosexgang/hxnu-modem-engine). |
| `gpu/` | The GPU driver: Metal on the phone's GPU or its processor. `core/`, `compiler/`, `adreno/`, `cpu/`, the plug-in in `metal/`, the parts in Rust in `rust/`. A submodule, [hxnu-metal-engine](https://github.com/oosexgang/hxnu-metal-engine). |
| `boot/loader/` | The loader: the UEFI application that starts the kernel, and the tools that pack its payload and the phone's boot image; `uefi/`, the changes every UEFI port needs. |
| `tools/` | What the builds and the checks run, and what a person does: boards, devices, images, logs, QEMU, setting a machine up. `bench` is the phone on the bench; `samples/`, starting points to copy. [tools/README.md](../tools/README.md). |
| `tests/` | The tests that need no phone: the drivers on the host and under `qemu-aarch64` against models of their hardware, the loader in QEMU, the tools. [tests/README.md](../tests/README.md). |
| `doc/` | Everything else to read, by subject ([README.md](README.md) lists it); `MAINTAINERS` (each part's files, tests and documents; `tools/tests-for.py` reads it). |

At the top, beside them: `Makefile` (`make` lists what it does), `APPLE_LICENSE` and `LICENSE` ([NOTICE.md](../NOTICE.md) says
which file has which), `.clang-format` and `.editorconfig` (the style, for an editor), `.github/` (how to contribute, the
check every push runs, the issue forms).

Made here and never committed (`.gitignore`): `build/` (the boards' tables, images, the GSI's kernel, the repositories
phones were brought in from), `logs/` (tools/bench's), `firmware/NAME/` (a phone's UEFI build and its own files), a phone's
package in `pexpert/boards/NAME/` once brought in, and `boot/loader/identity.h`.
