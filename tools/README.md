# Tools

What is run from a checkout, besides the builds. Each says what it does with `--help` or in its
first lines; `make` lists the common ones.

| Tool | What it does |
| --- | --- |
| `boards.py` | The boards as data. Validates board and SoC files (`check`), says what a board has on and what it can turn on next (`status`), takes a package being started through the steps of `doc/porting/porting.md` and says what is left before its first boot, the template's words left in a comment among it (`doctor`), starts a board from a phone's Android device tree (`new`), writes the tables the code is built with (`gen`, which takes every package or none). The tools that work on one phone (`image.py`, `mkboot.py`, `phone-ready.py`, `tools/bench`) take its packages through `boards.usable()`: another package that fails the check is left out with a note. |
| `boards.py compare BOARD --dts FILE` | A board and its SoC file against an Android device tree: each value as in the tree, different, or not in any tree. For checking a file written by hand, or one that is years old, against the phone's own tree. |
| `devicetree.py` | What `boards.py new --dts` reads from a device tree: the blocks' addresses, the panel's brightness control, the cores, the keys. A module, not a command. |
| `device.py` | Device packages: brings a phone's package into the checkout from the `devices` branch, a directory or a repository of its own (`add`, `--from URL`), lists what there is (`available`, `list`), takes one out (`remove`), takes each again from where it came (`update`), sends one made here to where packages are kept (`export`), makes a phone's own repository (`init`). |
| `logcheck.py` | What a run's log says, part by part: which came up, which stopped and the line that says why, which were not asked for; the kernel started, panicked, came back. `tools/bench run` ends with it; `--all` gives every line of each part, `--against OLD` what changed since another run. |
| `image.py` | One image for a phone (doc/building/images.md): builds it (`build`), puts it into a phone's repository without Apple's data (`publish`), gives a published one the identity of your own IPSW (`personalize`), says what one holds (`show`), takes one apart (`extract`). |
| `qemu-kernel.sh KERNEL` | Boots a kernel of this repository in QEMU's `virt` machine through the loader, as a phone boots it, and keeps what it says on the serial port and, with `--screen FILE`, a picture of its screen. Types on its console (`--type`), gives it a disk, sound, a forwarded port and QMP for touches; `--interactive` makes this terminal its console, `--window` shows its screen. Its head lists every option ([doc/boot/qemu.md](../doc/boot/qemu.md)). |
| `qemu-bench.sh [--rounds N] KERNEL [KERNEL2]` | The kernel's costs (qemu-init's `bench`: a system call, the clock, a pipe, a switch between processes, a Mach message, a page fault, a fork) for one kernel or two side by side, each booted some rounds in QEMU, the median kept, and how the second compares in per cent. On a Mac with Apple's processors QEMU runs the kernel on the processor itself (HVF): the numbers are then a real core's. |
| `qemu-root.sh OUT.img` | A root for the kernel in QEMU made of nothing of Apple's: an APFS image with `/dev`, `/mnt`, `/tmp` and `/sbin/launchd`, which is `qemu-init/` built as a static program. The kernel runs it as its first process; it says what the kernel says of itself, then is a shell whose commands try the rest of the kernel. |
| `analyze-userland.sh [--why]` | clang's static analyzer on the Darwin side's libraries and programs (`userland/userland/src`, `userland/darwin/userland`) against the SDK; what it finds is listed for a person to judge. The kernel's side is `makedefs/syntax-check.sh --analyze [--why]`. |
| `bootargs.py` | Finds every boot argument the kernel reads, with the comment that describes it, and writes `doc/boot/boot-args.md` (`--write`; `--check` says whether it is current). |
| `gpuhang.py` | Takes apart the command buffers the kernel writes into its log when the GPU does not answer (boot-arg `gpu_hang_dump=1`): packet by packet, with the names of `graphics/arcturus`'s headers. |
| `components.py` | Checks that `components` pins what the fetching scripts pin. |
| `check-links.py` | Checks that every link and every repository path in the documentation points at something. |
| `check-patches.py` | Checks that every hunk of `makedefs/patches` has the lines its header counts, and that `series` names the patches there are: a merge can break the first without a conflict. |
| `translations.py [--check]` | The documents' translations (`*.zh.md`): each one's original, the commit it was translated from, and how many commits have changed the original since; `--check` refuses one whose header names no original or no commit of the repository. |
| `files.py [-z] [--others] [PATTERN...]` | The repository's files, as the checks go over them: `git ls-files` in a checkout; in a release's tree, which has no git, the list the release put there (`.tracked-files`), else what is on disk without build output. |
| `check-publishable.sh` | Looks for what must never be published: binaries, firmware, Apple's shader code, home directories, keys. |
| `heredoc-python.py` | Takes the Python out of the shell scripts' quoted here-documents (`python3 - <<'PY'`), parses it, and writes it out for pyflakes' checks. |
| `lint.sh` | All of the checks of form in one: syntax of every script, shellcheck, pyflakes' checks (ruff or pyflakes) of every Python script and here-document, the checks above. `make lint`. |
| `mk-focaltech-fw.py` | Makes the header one touch driver includes from a firmware file of your own phone. The firmware is not in the repository. |
| `mk-wlfw.sh [ATH11K_DIR]` | Makes `bsd/dev/board/net/wlfw_ath11k.h`, the Wi-Fi firmware's message descriptions, out of ath11k's sources (`makedefs/lx/build.sh fetch` brings them). Not in the repository. |
| `boardfile.py` | Reads and writes board and SoC files: the syntax of a device tree source, the one a porter reads in the phone's Android tree. A module of `boards.py`, not a command. |
| `boarddata.py` | Serializes `struct darwin_board` into `darwin-board 1` payload data (`boards.py data`) and emits `board_fields.h` offsets for `bsd/dev/board/core/opencore_import.c` (`boards.py gen`). |
| `defconfig.py NAME` | The boot arguments of a defconfig of `SETUP/configs` (or of a file), on one line; `--list` names every defconfig with its first line. `tools/bench`, `tools/qemu-kernel.sh` and `tools/image.py` read them through it. |
| `kconfig.py check`, `list`, `config`, `header`, `savedefconfig` | The kernel's configuration (Kconfig): which drivers the kernel starts, of the fragments in `SETUP/configs/kconfig/` (or `KCONFIG_FRAGMENTS`). `check` reads every Kconfig file and fragment and the `CONFIG_` the drivers ask for. [doc/building/kconfig.md](../doc/building/kconfig.md). |
| `gen_headers.py [FRAGMENT...]` | Every header the build makes, in one place: the board tables and `kconfig.h` into `build/boards` (the kernel's build, the loader's and the tests run it). |
| `identity.py` | A phone's identity: the seed the loader makes its serial numbers, ECID and addresses from (`identity=` among the boot arguments), kept per phone. |
| `kernel-view.sh DIR` | The kernel's files of ours laid out at their paths in its tree, as links to the repository's: what the host tests include (`bsd/dev/board/*` as `bsd/dev/board`, and so on). |
| `package.py [--device NAME]` | Puts one phone's whole kit into `out/target/product/NAME/`: the boot image, the EFI folder, kernel, loader and small images, with their hashes. Only what there is: a part that was not built is left out. |
| `opencore.sh [COMMAND]` | Starts the boot loader's own tools (a checkout of xnu-uefi at `boot/opencore`, or `OPENCORE=DIR`) with this checkout's kernel and loader: reads a phone over ADB, builds its UEFI and boot image, starts them from RAM. |
| `mk-libdeflate.sh` | Puts the decompressing half of libdeflate into the kernel tree, for the APFS driver's compressed files. |
| `qupclocks.py` | The clocks of a serial engine, for `touch { }` of a board file, out of Linux's clock driver for the SoC. |
| `recording.py` | A video of a screen recording the kernel's display driver left (`rec_secs=N`, `tools/bench recording`). |
| `bench COMMAND` | The phone on the bench: starts the resident loader, gives it images, runs a kernel, fetches its log. All in the phone's RAM. Its head has every command and variable. |
| `arm64/` | `pacstrip.c` (arm64e programs made to run without pointer authentication) and `a64census.c` (which instructions a binary has). |
| `samples/` | Starting points to copy: a phone's own repository (`device-repo/`, which `device.py init` uses), a defconfig of your own. |
| `apfs/` | APFS on this machine, from the kernel's own sources: `mkapfs.py` makes images, `apfs-tool` reads and checks them, `mksparse.py` makes the sparse images `/dev/rsp0` stands for; their tests (`run-tests.sh`). |
| `qemu/` | Helpers for a kernel in QEMU: `screendump.sh` (a picture of its screen), `touch.py` (a touch through QMP). |
| `qemu-init/` | The program that is `/sbin/launchd` of `qemu-root.sh`'s root: says what the kernel says of itself, then a shell whose commands try the rest of the kernel. |
| `sapd/` | The App Store's SAP (Mescal) signer for the phone: the service's source and `build-ios.sh`, which cross-builds it on Linux with ipatool's engine and Unicorn and gathers the Apple files it reads. [sapd/README.md](sapd/README.md) |

## By hand

What a person working on the project runs: setting a machine up, starting something new, making a release.

| Script | What it does |
| --- | --- |
| `setup-ubuntu.sh [--check] [WHAT...]` | Installs, or only looks for, what the repository needs of an Ubuntu machine, by what it is for: `check`, `kernel`, `loader`, `qemu`, `phone`. |
| `setup-macos.sh [--check|--install]` | Checks the Xcode SDK and Homebrew tools for a native macOS kernel build; `--install` adds missing Homebrew packages. |
| `tests-for.py FILE...`, `tests-for.py --changed [REF]` | What to run after changing a file: its parts of `doc/MAINTAINERS`, their tests (each with the command that runs it alone) and documents; `--run` runs them and says which passed. |
| `new-driver.py NAME --in KIND [--part TEXT]` | A new driver, started from the guide's example: `bsd/dev/board/KIND/NAME.c`, its host test `tests/NAME_driver_test.c` (which passes as it is), the test in `make check`, its part in `doc/MAINTAINERS`; then the steps of `doc/drivers/writing-a-driver.md` that are a person's. |
| `ios.sh [--save] [--secs N] [--60]` | iOS by one command from the system image already in the phone's partition `darwin`: the loader started, the RAM part of the flash boot sent, then the kernel with the small image, running until the phone is restarted. `--save` keeps iOS's data on the phone. |
| `phone-ready.py [--board NAME] [RUN...]` | Before a day with the phone: whether everything the runs need of this machine is here -- adb and fastboot, the phone's UEFI build, the kernel and the loader built and not older than their sources, the loader knowing the phone, the identity, the small image, the Bluetooth firmware of a run at `bt=2`. One line each: ok, OLD, NOTE or MISSING. |
| `compat.sh` | Sourced, not run: what the scripts use of Linux's command line and macOS does not have (`timeout`, `flock`, `sha256sum`, `nproc`), each defined only where it is missing. |
| `phone-day.sh [--keep-going] [--no-check] [RUN...]` | A day with the phone: `phone-ready.py` first, then the runs of `doc/boot/phone-test.ru.md` in order through `tools/bench`, each log looked at by `tools/logcheck.py`, a stop at the first that did not go (`tools/bench` failing counts); before every run but the first the loader started anew (`tools/bench fresh`: one kernel a session); the logs, the live log of a run that stopped answering and a summary in `logs/day-TIME/`, the folder to send back. |
| `package.sh [--device NAME] [--defconfig NAME] [--build-all]` | Builds what is asked for (kernel, loader, Arcturus) and puts the phone's kit into `out/target/product/NAME/` with `tools/package.py`. |
| `release.sh VERSION [--no-check] [--tag]` | The sources of a release: checks that nothing unpublishable is there and that `make check` passes, then `build/release/darwin-kernel-VERSION.tar.gz` of the commit (with `.tracked-files`, the list of its files, so that `make check` runs in the unpacked tree, which has no git), its SHA-256 and release notes from `doc/CHANGELOG.md`. The same commit gives the same tarball. Uploads nothing. |

The tools need Python 3.12 or newer and git, nothing else. They are tested in `tests/`
(`boards_test.py`, `device_test.py`, `bootargs_test.py`, `tools_test.py`), in small repositories of
their own.

The kernel's own tools (assembling the tree, taking work back, verifying, the syntax check, the
build) are in `makedefs/`; the loader's build is `boot/loader/build.sh`; what builds Darwin images and starts a
phone is in `userland/darwin/tools/`.
