# Kernel

Apple's open-source XNU, built for Qualcomm phones: plain arm64 (no pointer authentication), one kernel
for every board it was built with. The board is identified at boot from `/chosen/darwin-board`.

## How the sources are kept

| Path | What it is |
| --- | --- |
| `UPSTREAM` | The Apple release the kernel is made from (URL, tag, commit). |
| `patches/` | The changes to Apple's own files, one patch per topic. `patches/series` says which file belongs to which patch; [patches/README.md](patches/README.md) says what each patch is for. |
| `assemble.sh` | Makes the tree that is compiled: the release + our files + `patches/`. |
| `export.sh` | Takes work done in a tree back into the repository's directories and `patches/`. |
| `import-patch.sh` | Takes a patch written against the tree into the repository's directories and `patches/`. |
| `verify.sh` | Checks that assembling and exporting give back exactly what is committed. |
| `syntax-check.sh` | Compiles our files for syntax, types and the formats of what they print with the machine's clang: no Darwin toolchain needed. `syntax-check.skip` lists the files only the real build can check. |
| `build.sh`, `env.sh` | The build on Linux. `build.sh` also makes the board table from the device packages that are present (below). |
| `host/`, `iig-impl/` | Build wrappers: clang and stand-ins for Apple's closed `iig`. |
| `lx/` | The Wi-Fi driver's other half: Linux's ath11k, compiled unmodified on FreeBSD's LinuxKPI headers and ours (`lx/include`, `lx/src`, `lx/patches`), into one object the kernel links when it is there. `lx/build.sh` fetches the pinned sources and makes it. |

Our files are at their paths in Apple's tree, from the top of the repository: `bsd/kern/kern_minimac.c` is
`bsd/kern/kern_minimac.c`. `makedefs/lib.sh` lists the directories (`OVERLAY_DIRS`), and the few that are kept apart here and
are another of the tree's (`OVERLAY_PLACES`); `assemble.sh`, `export.sh`, `verify.sh` and `syntax-check.sh` go by it.
`tools/kernel-view.sh DIR` lays them out at their paths in the tree, as links, for the host's tests.

| In the repository | Contents |
| --- | --- |
| `bsd/dev/board/KIND/` (all of them `bsd/dev/board/` in the tree) | Device drivers, a directory for each kind ([bsd/dev/board/README.md](../bsd/dev/board/README.md)): display and GPU, touch, buttons, battery, audio, camera, Wi-Fi, modem, storage, CPU frequency, backlight, thermal, and the headers they share. Which of them runs is the board's to say. |
| `iokit/Kernel/` | Stand-ins for Apple's closed kernel extensions: IOMobileFramebuffer, IOSurface, AppleKeyStore, the GPU service, the battery, the platform expert. |
| `bsd/sys/board/`, `EXTERNAL_HEADERS/` | The drivers' headers user space shares; the headers of Apple's closed parts the open tree lacks (TrustCache, CoreEntitlements). |
| `bsd/miscfs/apfs/`, `bsd/miscfs/ramfs/` | A read/write APFS implementation and the RAM file system `/private/var` lives in. |
| `bsd/kern/` | The MAC policy (`bsd/kern/kern_minimac.c`), the pthread kext's static part. |
| `osfmk/arm64/`, `pexpert/pexpert/arm64/`, `config/` | Platform support: PSCI and CPU bring-up, GICv3, return to the loader, profiling; the machine's header; the build configuration. |
| `libkern/amfi/`, `osfmk/minicrypto/` | Code-signing policy and crypto stand-ins. |
| `gsi/kernel/`, `gsi/drivers/`, `gsi/iokit/`, `gsi/pexpert/`, `gsi/config/` (in the tree `osfmk/gsi/`, `bsd/dev/gsi/`, `iokit/Kernel/`, `pexpert/pexpert/arm64/`, `config/`) | The kernel as a Linux program, for the Android GSI ([gsi/README.md](../gsi/README.md)). In no phone's own kernel. |

## Building

```sh
makedefs/build.sh             # or: makedefs/build.sh -j12
make kernel-check           # every file compiled and the whole kernel linked, with LLVM's tools and no
                            # theos, the warnings of Darwin' files listed
tools/qemu-kernel.sh --screen screen.png ../xnu-12377-darwin/BUILD/obj/mach.development.bcm2837
                            # the kernel booted in QEMU, until it waits for its root
```

The first run makes the tree next to the repository (`../xnu-12377-darwin`), then the build
dependencies, then the kernel: `BUILD/obj/mach.development.bcm2837` in the tree. A build from scratch
takes a few minutes on an ordinary machine. Later runs bring the
tree up to date with the repository and recompile only what changed. Requirements and details:
[doc/building/building.md](../doc/building/building.md).

The board table is not a file of the repository. On every run `build.sh` makes it with `tools/boards.py gen`
from the device packages that are present (`pexpert/boards/` and the directories of `DARWIN_DEVICES`) and puts it
in the tree as `bsd/dev/board/board_table.h`, only when it changed. So the kernel knows the boards it
was built with. The repository describes no phone: bring a phone's package in first, with
`tools/device.py add NAME`. With none, the kernel knows only the emulator's board.

## Working on the kernel

Either edit in the repository:

```sh
$EDITOR bsd/dev/board/power/thermal.c
makedefs/build.sh                                  # updates the tree, then builds
```

or edit in the tree, which is needed for Apple's own files, and take the work back:

```sh
$EDITOR ../xnu-12377-darwin/bsd/kern/kern_exec.c
makedefs/build.sh
makedefs/export.sh ../xnu-12377-darwin             # the repository's files and patches/ now have it
git diff                                         # review, commit
```

- `assemble.sh --update` (which `build.sh` runs) refuses to overwrite work in the tree that has not been
  exported. `--discard` throws that work away.
- A changed file of Apple's that no line of `patches/series` claims stops the export. Add the file to the
  topic it belongs to.
- To take over a `.patch` file written against the tree: `makedefs/import-patch.sh FILE.patch`. It applies the
  patch in a tree and exports.
- New source files also need a line in the tree's `bsd/conf/files` (or `iokit/conf/files`,
  `osfmk/conf/files.arm64`), like their neighbours.
- A header that two parts of the kernel share (a driver in `bsd/dev/board` and its class in `iokit/Kernel`) is in
  `bsd/sys/board/` and in the list of its `Makefile`, which exports it as XNU exports its own: both include
  `<sys/board/NAME.h>`, and neither declares the other's functions again.
- `bsd/dev/board/board_table.h` in the tree is the build's, like `BUILD/`: `export.sh` leaves it out.
  A board is changed in its package, not there.

## Checks

```sh
makedefs/verify.sh            # the release assembles and exports back unchanged
makedefs/syntax-check.sh      # the files Darwin adds compile (syntax, types, formats, nothing unused), with any clang
tests/run.sh                # host tests of drivers, also under qemu-aarch64
```

`verify.sh --from DIR` takes the release from a clone on this machine instead of the network.

`syntax-check.sh --tree ../xnu-12377-darwin` checks against the tree you build in, in a few seconds:
run it after editing a driver, before the build. It says whether the file compiles, not whether the
kernel links or works. With `--driverkit DIR` (the macOS SDK's DriverKit headers, which `build.sh`
fetches) the C++ stand-ins are checked as well.
