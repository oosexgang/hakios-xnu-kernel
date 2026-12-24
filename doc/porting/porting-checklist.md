# Porting checklist

The way from a phone's device tree to its first boot, on one page. Each step names its command and what "done" looks
like; [porting.md](porting.md) explains every step, and its numbers are the ones in brackets here. MIDO stands for
your phone's package name, SOC for its SoC.

Nothing here writes the phone's storage: `tools/bench` boots everything from RAM, and a reboot brings Android back.

## 1. The tree (porting.md, "What you need from the phone")

```sh
adb shell su -c 'cat /sys/firmware/fdt' > fdt.dtb
dtc -I dtb -O dts fdt.dtb > phone.dts
```

Done: `phone.dts` is the live tree as source, and you have the panel's name (`msm_drm.dsi_display0=` in
`adb shell cat /proc/cmdline`) and the vendor's kernel source for the SoC.

## 2. The package (1)

```sh
tools/boards.py new MIDO --soc SOC --dts phone.dts --description "Maker Model"
```

Done: `pexpert/boards/MIDO/` holds `board.dts`, `soc.dtsi` and `README.md`. `new` prints what it could not
find in the tree: note it for the next step.

## 3. The values the tree does not have (1)

Fill in the clock register offsets in `soc.dtsi` (or set `type = "soft"` in the board's `backlight { }` until you have
them) and whatever `new` printed. Then:

```sh
tools/boards.py check
tools/boards.py doctor MIDO
```

Done: `check` says `N boards, N SoCs: ok`, and `doctor`'s step 1 has no value left to fill in and no template word
left in a comment.

## 4. The UEFI (2)

Port Mu-Silicium to the phone, put its three files into `firmware/MIDO/uefi/` (`SILICIUM_UEFI.fd`, `BootShim.bin`,
`device-tree.dtb`: [firmware/README.md](../../firmware/README.md)) and its address into the board file
(`uefi { fd-base; fd-size; }`). Then:

```sh
boot/loader/mkboot.py --board MIDO -o boot.img
```

Done: it prints `boot.img: N bytes for MIDO`, and `tools/boards.py doctor MIDO` has nothing left to do in step 2.

## 5. The loader (3)

The phone connected, in Android or in its bootloader:

```sh
boot/loader/build.sh
BENCH_BOARD=MIDO tools/bench log
```

The log says `display W x H at ADDRESS`. Put that address into the board file (`loader { fb-base = <ADDRESS>; };`),
the I/O window into `soc.dtsi` (`platform { io-base; io-size; }`), and build and run both again.

Done: the loader's log says `platform MIDO`, and `doctor` ends with `MIDO: nothing left to do before the first boot`.

## 6. The kernel, without the phone ([building.md](../building/building.md), [qemu.md](../boot/qemu.md))

```sh
makedefs/build.sh             # or make kernel-check, with LLVM's tools
make qemu
```

The kernel is built with your package in its table of boards. `make qemu` boots it in QEMU's `virt` machine through
the same loader, to the shell of a root made of this repository's programs, and tries it from there.

Done: the build leaves `BUILD/obj/mach.development.bcm2837`, and `make qemu` ends with no `FAIL` line. To use the shell
yourself: `tools/qemu-kernel.sh --interactive --ramdisk root.img --boot-args rd=md0 KERNEL` (`root.img` from
`tools/qemu-root.sh root.img`).

## 7. The first boot (4)

The system image built by `userland/darwin/tools/` ([darwin26-boot.md](../boot/darwin26-boot.md)), sent once:

```sh
tools/bench ramdisk
BENCH_DEFCONFIG=phone_first tools/bench run
```

`phone_first` is one core, every part of the phone off, the console on the screen.

Done, in the run's log (`logs/last.log`), in this order:

- `board: MIDO (Maker Model, SOC): no features listed`: the kernel found its row;
- `MiniIOMobileFramebuffer: display ... on a panel of ...`: the UEFI's framebuffer is the display;
- launchd, then SpringBoard: Darwin is up, drawn in software.

Then the same with every core: `tools/bench run`, which takes `cpus` from the board's `boot { }`. A hang at the second
core is PSCI: `psci` and `core-shift` in `soc.dtsi`.

## After that

[porting.md](porting.md), step 5: `tools/boards.py status MIDO` lists every feature and what each still needs; turn
them on one at a time. When something goes wrong, look for its message in [troubleshooting.md](../debugging/troubleshooting.md).
