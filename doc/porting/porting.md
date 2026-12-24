# Porting to another Qualcomm phone

What a port takes, in the order to do it. Read [architecture.md](../architecture.md) first: it says
which parts are data, which are drivers and which are the same for every device. The steps up to the first boot, each
with its command and what "done" looks like, are also on one page: [porting-checklist.md](porting-checklist.md).

A realistic target is a Qualcomm phone with an unlockable bootloader and a UEFI port in
[Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium). A phone on a SoC that is already
described (a package with its `soc.dtsi`: SM7325 and SM7350 on the `devices` branch, SM4350 in
`pexpert/boards/redmi-note-10-je` here) needs the least; a new SoC is one more file in the package.
`tools/device.py available` lists the packages of the `devices` branch with their SoCs.

Nothing in this procedure writes to the phone's storage. The UEFI is started with `fastboot boot`,
everything runs from RAM, and a reboot brings Android back.

Steps 1, 3, 8 and the data side of 4 and 5 are run on every push by `tests/porting_test.sh`: a made-up
phone on a made-up SoC, with none of the addresses the two real phones have, is taken through them in
a copy of the repository. What that cannot show is the hardware answering; for that the guide gives
the log line to look for at each step.

## What you need from the phone

| What | How to get it | Used for |
| --- | --- | --- |
| The device tree, as source | From a rooted Android: `adb shell su -c 'cat /sys/firmware/fdt' > fdt.dtb`, then `dtc -I dtb -O dts fdt.dtb > phone.dts`. This is the live tree, with the overlays (the panel) already applied. | The board and SoC files. |
| The panel's name | `adb shell cat /proc/cmdline`, the value of `msm_drm.dsi_display0=`. | Choosing the right panel node when the tree has several. |
| The vendor's kernel source for the SoC | The maker's open-source release. | Clock controller register offsets (`dispcc-*.c`, `gcc-*.c`). |
| Firmware files | `adb pull` from `/vendor/firmware*` on the same phone. | Only later, for the GPU, DSPs and touch. Never committed. |

## 1. Describe the board

```sh
tools/boards.py new mido --soc sm7325 --dts phone.dts --description "Maker Model"
```

This writes the board file (`pexpert/boards/NAME/board.dts`, here with `mido` for NAME) and the SoC file beside
it (`pexpert/boards/NAME/soc.dtsi`): a copy of another package's when one that is present has that SoC, else a
new one from the tree. The directory `pexpert/boards/NAME/` is your phone's device package. Git ignores it in a
checkout of the main branch, because packages are kept on the `devices` branch (step 8). From the tree it
reads:

- the DSI controller, the TSENS controllers, the CPU frequency block, the clock controllers' addresses;
- the interrupt controller, the cores with their MPIDR numbering, which cores are the small ones, the
  PSCI method;
- the panel: brightness range, byte order, command or video mode. Pass `--panel NODE` if it reports
  several panels;
- the PMIC arbiter (and, of a version 7 arbiter's two buses, which one the node is: `bus` in `spmi { }`), and which
  PMIC peripherals the power and volume keys and the flashlight are on;
- the touch controller's reset and interrupt pins (and its serial engine, where the tree has the
  controller under its bus), as a `touch { }` section for you to complete;
- the SoC's own pins, its SMMU, the way to its other processors, the UFS host controller, the audio
  DSP's reserved memory;
- RPMh's command database and the application processor's sequencer;
- the blocks on the microphones' path (the TX and VA macros, the SoundWire master and its hardware
  control register, the audio subsystem's own pins), in an `lpass { }` left commented out: the
  SoundWire pins are not in words the tool reads, and only `mic-wcd938x` needs the section.

It prints what it could not find. Two things are never in a device tree and are yours to fill in:

- **Clock register offsets** in the SoC file's `clocks { }`: `gcc-disp-ahb-cbcr` (Linux `gcc-SOC.c`,
  `gcc_disp_ahb_clk`), `dispcc-mdss-gdscr` (the MDSS GDSC) and `dispcc-mdss-ahb-cbcr`
  (`disp_cc_mdss_ahb_clk`), both in `dispcc-SOC.c`. They are asked for by what touches the display's
  registers: `backlight type = "dcs"`, `display-scan` and the GPU. `new` writes `type = "dcs"` when the
  panel's node says its brightness is sent as DCS commands, so `check` refuses the new board until the three
  are in. Until you have them, set `type = "soft"`, which works anywhere; `gcc` alone is enough for
  everything else.
- **The I/O window** in `platform { }`: `io-base` and `io-size`, one range that covers the SoC's
  peripherals and does not start at 0. It is asked for once the board has a `loader { }` section (step 3). The 7-series SoCs here use `0x00400000` and `0x3FC00000`.

Then:

```sh
tools/boards.py check        # says which file and why, until everything is consistent
tools/boards.py doctor mido  # the package step by step: what is there, what is left before the first boot
make check
```

`doctor` follows this guide's steps: the values `new` left to fill in, by their line in the file, the template's
words still in a comment (`CODENAME`, or an example node such as `clock-controller@100000` beside another
address: `new` writes the tree's own compatible and address in their place), what steps 2 and 3
still need (the UEFI's section and its build, the loader's section, the I/O window), and the features that can be
listed next. It exits non-zero while `check` refuses the package. `make check` runs every check that needs no phone
(the scripts' syntax, the boards, the kernel's configuration, the documents and the host tests): it needs a C compiler, Python 3.12 or newer and
git ([building.md](../building/building.md)).

A file that was written by hand, or taken from someone else's port, can be held against the phone's own
tree at any time:

```sh
tools/boards.py compare mido --dts phone.dts     # each value: as in the tree, different, or not in any tree
```

There are no tables to regenerate by hand: every build makes them itself from the packages that are
present (`make boards` validates and writes them into `build/boards/` if you want to look at them).

Leave `features = <>;` (none) for now. Every key is explained in `pexpert/boards/_template/board.dts` and
`pexpert/boards/_template/soc.dtsi`. To see how an existing phone is described, bring its package in:
`tools/device.py available` lists them, `tools/device.py add renoir` copies one into `pexpert/boards/`.

## 2. The UEFI

The loader runs under a UEFI. Port Mu-Silicium for the phone: the platform package with the phone's
memory map, the UEFI drivers extracted from the phone's own firmware -- the first phone's device repository has a
whole port in its uefi directory, with its README -- and what every port needs, which is kept with U-Boot's port in
the organization's `hakios-uefi` repository, beside this one (its apply script puts both into a clone): the two
changes every Mu-Silicium port carries:

- the boot shim copies the payload that follows the UEFI image to a reserved address;
- the boot manager starts the loader from it instead of showing a menu.

The reserved address is a convention between the shim and the loader: 0xF0000000, 64 MB, on the
first phones. It has to be RAM in your phone's memory map that the firmware does not use for
anything else. If it cannot be there, change it in the shim and build the loader to match
(`LOADER_CFLAGS="-DPAYLOAD_BASE=... -DPAYLOAD_MAX_SIZE=..." boot/loader/build.sh`;
`boot/loader/src/conventions.h` has both). The loader keeps the kernel's memory clear of that range.

The build's three files go into `firmware/NAME/uefi/` of this checkout (`SILICIUM_UEFI.fd`, `BootShim.bin`,
`device-tree.dtb`: [firmware/README.md](../../firmware/README.md) says where Mu-Silicium leaves each; git ignores the
directory, they are never published), and the board file says where that UEFI runs:

```dts
	uefi {
		fd-base = <0x9FD00000>;      // FD_BASE of the port's memory map
		fd-size = <0x200000>;        // the size of SILICIUM_UEFI.fd
	};
```

With the two, `boot/loader/mkboot.py`, `tools/bench` and `tools/image.py` can pack what `fastboot boot` takes, and
they know which phone is meant when it is the only package here with a `uefi { }` section.

## 3. The loader

Build it and start it once without a kernel (the phone connected, in Android or in its bootloader):

```sh
boot/loader/build.sh
BENCH_BOARD=mido tools/bench log      # the loader alone, started with fastboot boot; its log, also in logs/loader.log
```

`tools/bench` needs step 2 done: it takes only a board with a `uefi { }` section, and packs the UEFI from
`firmware/mido/uefi/`. Yours has to pass `tools/boards.py check`; another package here that does not is left out
with a note (`bench: note: NAME is left out ...`), as `tools/image.py`, `mkboot.py` and `tools/phone-ready.py` do.
The builds are stricter: the loader's and the kernel's tables take every package here, and stop at one that fails
(`tools/device.py remove NAME` takes it away).

At start it prints `display W x H at ADDRESS`. Put that address in the board file:

```dts
	loader {
		fb-base = <0xE1000000>;
	};
```

and run `boot/loader/build.sh` again (it makes its table of boards itself). From now on the loader
recognises the phone, prints `platform mido`, and passes `darwin-board = "mido"` to the kernel.

## 4. First boot: nothing but the display

Build the kernel ([building.md](../building/building.md)) and boot with no hardware feature on. The kernel's log
comes back through the loader. Look for, in this order:

| Line in the log | Meaning |
| --- | --- |
| `board: mido (Maker Model, sm7325): no features listed` | The kernel found its row. If it says `not one of the N this kernel knows`, the loader passed another name or the kernel was built without the phone's package present. |
| `MiniIOMobileFramebuffer: display … on a panel of …` | The UEFI's framebuffer is the display. |
| launchd, then SpringBoard | Darwin is up, drawn in software. |

Start with one core (`cpus=1`), then all of them. A hang at the second core is PSCI: check `psci` and
`core-shift` in the SoC file. `BENCH_DEFCONFIG=phone_first tools/bench run` is this run: one core, every part of
the phone off whatever the board file turns on, the console on the screen and what fails described.

## 5. Turn hardware on, one piece at a time

`tools/boards.py status NAME` lists every feature for your board: on, ready to be listed, or the
section it still needs. Each row below is independent. Add the feature to `features`, rebuild, and
pass the boot argument. Most drivers have a "look only" level that reads and logs without writing: use it
first. Every argument is in [boot-args.md](../boot/boot-args.md); every driver in [drivers.md](../drivers/drivers.md);
what each feature needs written down before it can be listed, key by key, in [features.md](../features.md); which
generations of each block the drivers common to every Snapdragon know, and a kernel of those alone for a new chip,
in [chipsets.md](chipsets.md).

| Step | In the board or SoC file | Boot argument | It worked when |
| --- | --- | --- | --- |
| Frames without tearing (command-mode panels) | `display-scan`, `display { }` intf1 | `fb_scan=1` (the default) | `panel scan:` lines with a period near 16.7 ms. Without it frames are written on a timer, which works. |
| Brightness | `backlight { }`, `clocks { }`, `display { }` | `backlight=1` (reads only), then `backlight=2` | `backlight: dcs: DSI controller at …: version 2.x … (on, …)`, then the panel follows the slider. `NOT SENT` means the wrong controller or mode. [backlight.md](../drivers/backlight.md) |
| Temperature | `thermal { }` in both files | `thermal=1` | `thermal: hottest sensor NN.N C` with plausible numbers. Compare with Android's. [thermal.md](../drivers/thermal.md) |
| CPU frequency | `cpufreq-epss`, `cpufreq { }` | `cpufreq=1` | `cpufreq: group N …: row A -> B …, NNNN MHz` for each group. Then `thermal=2`. |
| Memory bandwidth | `ddr-rpmh`, `rpmh { }` | `ddr=1` (looks), `ddr=2` with `cpufreq=1` | The `ddr:` lines show the RPMh resources found, then the vote. |
| GPU (Adreno 642, 642L, 643) | `gpu-a660`, `gpu { }`, `adreno { }` in the SoC file | `gpu=1` | `adreno: NAME: Adreno … (chip …)`, then the numbered steps up to the GPU's clock being measured at the speed asked for. Not needed for a picture: Darwin draws in software without it. [metal-glass.md](../graphics/metal-glass.md) |
| Buttons | `buttons-pmic`, `spmi { }`, `buttons { }` | `buttons=1` | `buttons: PMIC arbiter version 0x5…` (or `0x7…`, `0x8…`: [chipsets.md](chipsets.md)), each key's peripheral found and of the kind expected, then each press and release logged. The driver only reads. |
| Battery | `battery-uefi`, `uefi-charger` in `loader { }` | `battery=1` | `battery: Qualcomm UEFI cache at …`, then a state of charge that matches Android's. Without `uefi-charger` the loader never asks the firmware. |
| Audio DSP | `adsp`, `adsp { }` | `adsp=1` | The DSP's services come up. |

`BENCH_DEFCONFIG=phone_look tools/bench run` asks every part above that has a level that only reads for it, on every core,
with the GPU, Wi-Fi, the sound and the clocks left off: its log, compared with Android's, is the first look at all of
them at once. `phone_metal` then turns the GPU, Metal and Wi-Fi on, and `phone_perf` the clocks and the kernel's own
UFS driver: before it, `phone_ufs_check` reads the partitions through that driver once and compares every byte with
what the loader reads (`ufs: native check:` lines; a `DIFFERENT` or `STOP` and phone_perf is not for this phone yet),
and `phone_ufs_bench` says what the flash gives with 1 to 31 reads in flight; both go back to the loader when done.
`phone_bt` is `phone_metal` with the Bluetooth controller handed to bluetoothd (`bt=2`): Settings' switch is the test.

`hw.board.features` in a running system shows what the kernel has for the board.

## 6. Parts that need a driver

Some parts are not a matter of addresses: a touch controller speaks its own protocol on its own bus,
an amplifier has its own registers. These are drivers, in `bsd/dev/board/`, and each has a
feature named after the part and the wiring it expects (`touch-goodix`, `haptic-aw86927`, ...).

- If your phone has **the same part wired the same way**, list the feature and try it.
- If it has **one of the SPI touch controllers** (`touch-goodix`, `touch-ft3658u`, `touch-spi`) on another serial
  engine or other pins: fill in `touch { }` of the board file. `tools/boards.py new --dts` writes there what the
  phone's tree says (the engine, the bus's pins, interrupt, reset, supplies, coordinates), commented out, names the
  feature to begin with and the `qupclocks.py` command for the rest. `pexpert/boards/_template/board.dts` says
  where each value is in the device tree and in the SoC's clock driver;
  `tools/qupclocks.py gcc-SOC.c WRAPPER ENGINE` reads the engine's clocks and their votes out of
  that driver for you.
- If you do not know **which of them it has**, or the phone is sold with more than one: list any of the three. A
  driver that finds nobody switches its supplies off again and the next one wired by the same `touch { }` is tried,
  each once; the log says which answered (`touch: no controller so far; trying ...`). A driver is passed over when
  `touch { }` lacks what only it needs (`vendor-pins` for `touch-goodix`, `analog-supply` for `touch-ft3658u`).
  `touch-spi` covers Synaptics and Novatek and has been run against models only, not on a phone.
- If its touch controller is **a FocalTech chip on I2C** (a `focaltech,...` node under an `i2c@` bus
  of the device tree: FT5x06, FT5x46, FT6x36 and their relatives, common on Snapdragon phones): list
  `touch-ft5x06` and fill in `touch-i2c { }` -- the bus's two pins, the address, interrupt and reset, how many
  fingers and the largest coordinates, and its supplies if they are RPMh regulators nobody else keeps on. Start
  with `touchscreen=-1`, which reads the chip's identity and changes nothing; `touchscreen=1` powers and resets
  it and reads its touches, and `ft5x06_steps=N` stops the bring-up after its Nth step. The driver uploads no
  firmware: a chip with its own flash runs after a reset, one without (the display-and-touch chips, FT8719 and
  the like) does not. It has been run against a model only, not on a phone.
- If it has **the same part on other pins or another bus** and the driver has them in its code, the driver needs those made data. Move
  the constants into the board file and `board/board.h`, as the buttons' driver has its peripherals
  in `buttons { }`, the flashlight's in `torch { }`, the vibration motor's pins in `haptic { }` and the
  speaker amplifiers' bus and addresses in `speaker { }`:
  [pexpert/boards/README.md](../../pexpert/boards/README.md#adding-a-kind-of-data) goes through the steps. Those
  drivers are the example of how that is kept safe: the test of each runs it on a second phone
  with the part elsewhere (`tests/torch_driver_test.c`, `haptic_driver_test.c`,
  `speaker_driver_test.c`), so a value of the first phone left in the code shows as a part that
  does not answer.
- If it has **another part**, write a driver next to the existing one and add a feature for it in
  `board/board.h`. [writing-a-driver.md](../drivers/writing-a-driver.md) is the guide, with an example driver
  and its test to start from, and the headers a driver has at hand: the SoC's pins, I2C by hand on
  two of them, the PMICs, RPMh. On a chip nobody has run, [chipsets.md](chipsets.md#the-shared-helpers-on-a-new-chip)
  says what each of those headers takes for granted of it (one block of pins, the PMIC arbiter's version, ...). `bsd/dev/board/input/fts.c`, `bsd/dev/board/input/touch_spi.c` and `bsd/dev/board/input/ft5x06.c` beside `bsd/dev/board/input/goodix.c` show
  parts of a kind: four touch drivers, one interface to Darwin (`/dev/darwin-touch`, `bsd/sys/board/uapi/input.h`).

[drivers.md](../drivers/drivers.md) lists every driver with the part it is for and how tied to one phone it is.
Touch first: without it the phone is a picture.

A driver asked for on a board that does not list its feature prints which line is missing and does
nothing. That is deliberate: these drivers write to pins and PMIC registers.

## 7. Darwin user space

The user-space side is the same for every phone: the libraries in `userland/darwin/userland/` and the images
built by `userland/darwin/tools/`. What depends on the device is small:

- which iPhone Darwin is told it is (`identity.h`, which `boot/loader/build.sh` makes from the IPSW's device tree), and through that the screen layout;
- the status bar's clock offset for a hole-punch camera at the top left: `statusbar-leading-shift`
  of `screen { }` in the board file, in points (`userland/components/statusbar/inject_statusbar.c` applies it);
- the boot defaults, in the board file's `boot { }` section: `fastboot-product` (what `fastboot getvar product`
  answers on this phone: `tools/bench` and `userland/darwin/tools/boot26.py` start nothing on a phone that answers another
  name), `cpus` and `bootargs` (a plain run's). The section is optional; when it is there, all three are.

How the images are built and what Darwin needed on the way to the home screen: [darwin26-boot.md](../boot/darwin26-boot.md).

## 8. Send it back

```sh
make check
```

A port goes to two places:

| What | Where it goes |
| --- | --- |
| The device package: the `pexpert/boards/NAME/` directory with `board.dts` and `soc.dtsi`, and a README and notes if you have them | The `devices` branch, as the directory `NAME/` at its top. |
| Any new driver with its feature, a new key of the board or SoC file | The main branch. |

No generated table is sent: none is in the repository. For the package:

```sh
git worktree add ../darwin-devices devices          # a checkout of the devices branch, beside this one
tools/device.py export NAME ../darwin-devices       # validates the package, then copies it there
```

Write its `README.md` there (what works, what was verified on the phone and when, where the values come
from; the packages that are there show the form), commit and send it. Others then get it with
`tools/device.py add NAME`, which copies it into their checkout and validates it against the code they
have. When a package needs a key or a feature the main branch does not have yet, the two changes belong
together: say so in both. [CONTRIBUTING.md](../../.github/CONTRIBUTING.md) has the rest.

### Or keep it in a repository of your own

A phone does not have to wait for the `devices` branch: its package can live in a repository of its own, which
anyone builds from. `tools/device.py init ../mido --name mido --soc sm7325 [--dts phone.dts]` makes one: the package
as `tools/boards.py new` starts it, and what `tools/samples/device-repo/` has. This is all of it, with what comes later
(`_template/` is `pexpert/boards/_template/`):

```
my-phone/                        a repository on any git host, called anything            written by           in git
  board.dts                      what the phone has and where; name = "mido" names the    device.py init       yes
                                 package (_template/board.dts explains every key)         (boards.py new)
  soc.dtsi                       where its chip's blocks are (_template/soc.dtsi); a      device.py init       yes
                                 copy of a package's here when one has the SoC
  README.md                      what works, what was verified on the phone and when      device.py init, as   yes
                                                                                          the form; then you
  BUILDING.md                    how to build and boot from this repository               device.py init       yes
  .gitignore                     what is never committed (the last rows)                  device.py init       yes
  .github/workflows/check.yml    every push held to the kernel's checks of a package      device.py init       yes
  notes/, ...                    anything else of the phone: yours, brought in with it    you                  yes
  images/                        images for others to boot (images.md)                    make publish         yes
    README.md                    the index of the versions, newest first                  each publish, anew   yes
    VERSION/                     DATE-COMMIT unless VERSION=v1 (--version v1)
      mido.payload               the loader, the kernel and the boot arguments            make publish         yes
      manifest.json              what went in, and each file's SHA-256                    make publish         yes
      README.md                  how to boot it                                           make publish         yes
      boot.img                   the phone's UEFI with the payload: only from             image.py publish     yes
                                 tools/image.py publish --with-uefi                       --with-uefi
  .git/                          git init, unless --no-git                                device.py init       --
  firmware/, build/, *.payload   the vendor's firmware; what the kernel's tools make      you, the tools       never
                                 when run in here (a payload outside images/)
  phone.dts, *.dtb, *.dtbo,      the Android device tree the package was started from     you                  never
  dts-android/
  *.ipsw, *.im4p, *.apfs, *.dmg, Apple's files, and an identity made from one             you                  never
  DeviceTree*.bin, identity.bin
```

Only `board.dts` and `soc.dtsi` are needed, at the top: a build reads those two and nothing else. The package is
`board.dts`, `soc.dtsi`, `README.md` and your notes; that is what `tools/device.py add` brings into a checkout and
what `export` sends to the `devices` branch, where a package is the same files in a directory `NAME/`. The rows
marked "never" are left where they are even when they lie in the directory the package is brought in from. (A
repository with several phones has a directory each, `NAME/board.dts`, as the `devices` branch has.)

Nothing is written into the phone's repository but by `init`, by you and by `make publish`. What a build makes is
in the checkout of this repository, and git ignores all of it there:

```
pexpert/boards/mido/        the package, brought in (tools/device.py add, make device, make phone), with
                                 .from: where it came from. Changed in its repository, not here: update takes it again
build/device-sources/            the clone of a repository given by its URL
build/boards/                    the tables the kernel and the loader are built with, for the packages that are here
build/images/mido/               mido.payload, manifest.json, README.md, and boot.img when firmware/mido/uefi/ is
                                 there (make phone, make image); one directory a run with make images
firmware/mido/uefi/              the phone's UEFI build, yours (step 2)
```

Then, in a checkout of this repository:

```sh
make phone FROM=https://git.example/you/my-phone.git DEVICE=mido   # the package brought in, the kernel built for it
tools/device.py add --from https://git.example/you/my-phone.git#v1   # or only bring it in, at a tag or commit
tools/device.py add --from ../mido                                   # or from the directory you work in
```

(`DEVICE=mido` may be left out once the board has a `uefi { }` section and is the only one here that has: that is
how the image's tool knows which phone is meant.)

The repository is cloned into `build/device-sources/` and its package copied into `pexpert/boards/` and
validated against the code here; `tools/device.py list` says where each package came from, and the same command
again, or `tools/device.py update mido`, takes what the repository has now. `make phone` ends with one image of the
loader, the kernel and the boot arguments (`build/images/NAME/`), which `make publish DEVICE=NAME REPO=DIR` puts into
that repository's `images/` for others to boot ([images.md](../building/images.md)). Every driver and feature of the kernel is there for your phone as for
any other: what a board turns on is its `features`, and what each feature needs is in
[features.md](../features.md) (`tools/boards.py status NAME` says what yours can turn on next).

## What is still tied to the first two phones

Stated plainly, so nobody finds out the hard way:

- **GPU.** `bsd/dev/board/gpu/adreno.c` starts an Adreno of the A660 family. What differed between the two phones
  is data (`gpu { }` in the board file, feature `gpu-a660`), and so is where the GPU's blocks are
  (`adreno { }` in the SoC file), so a third 642 or 642L is two sections to fill in. The sequence itself
  (the GMU's registers, the clock controller's layout, the zap shader's hand-over) has only been run on
  these two chips: another generation of Adreno needs work in the driver. The memory the zap shader is
  written into before TrustZone takes it (`ZAP_MEMORY` in `bsd/dev/board/gpu/adreno_firmware.c`, 0x8b71a000) is these phones'
  `qcom,gpu-zap` reserved region; a phone whose memory map reserves it elsewhere needs it changed before
  `gpu=1` reaches step 19, or the shader goes into RAM the kernel uses.
- **The memory bandwidth vote** (`ddr-rpmh`) has its addresses in the SoC file (`rpmh { }`), but expects
  what both phones have: the sequencer's first slot set is an active one, and the memory's bus clock
  managers are named MC0, SH0 and ACV. `ddr=1` only looks and prints what your SoC has.
- **Sound, microphones, camera and Wi-Fi** are drivers of particular parts: a WCD938x codec on
  SoundWire, a WCN6750 radio on the SoC's Wi-Fi DSP, four camera sensor chips (`chips[]` in
  `bsd/dev/board/media/camera.c`) on an SM7325's camera blocks. They are the largest share of the work on a new
  phone. Everything that differs between phones with those parts is data:
  - in the SoC file: where the blocks are (`pins { }`, `clocks { }`, `rpmh { }`, `ipc { }`, `lpass { }`,
    `camera { }`), the LPASS pins of the microphones' SoundWire (`lpass { }` `swr-tx-pins`), and the
    SMMU streams the parts' DMA comes in on (`smmu { }` `audio-stream`, `wifi-stream`, `camera-stream`,
    and for the sensor hub and mobile data `sensors-stream`, `ipa-stream`, `ipa-uc-stream`);
  - in the board file: the speakers' bus, addresses and sound pins and the TDM interface
    (`speaker { }`), the codec's reset (`mic { }`), the radio's pins, supplies and firmware files
    (`wifi { }`), and the cameras (`camera { }`: the PMIC that feeds them, and a `sensor@N` node for each
    sensor with its chip, its pins, its MCLK, its CSI receiver, its supplies and its lens motor's).

  What stays in the code is how each part is spoken to, and for the cameras the kind of PLL the clock
  controller has (a Lucid PLL0 and a Zonda PLL2, as on an SM7325) and the rates its clocks run at; where
  each clock is, how the PLLs are configured and which source each output is, is the SoC file's
  `camera { }`, and the driver works the dividers out of it. For the touch controllers, the keys, the flashlight, the vibration motor and the speaker
  amplifiers that is all: a phone with one of those parts wired differently needs its section of the
  board file filled in and no change to the driver. [features.md](../features.md) lists what each
  feature needs.
- **The modem** (`modem-sm7325`, `bsd/dev/board/modem/mpss.c`) takes its addresses from the two files: the SoC file's `ipc { }`,
  `rpmh { }`, `smmu { }` and `ipa { }` say where the blocks are, the board file's `modem { }` which memory the phone
  reserves for the modem's image, for the IPA's and for the modem's file systems. `tools/boards.py new` finds them in the
  phone's device tree. What stays in the code is the order in which an SM7325's modem and its IPA (4.11) are brought up:
  no other chip's has been tried.
- **Darwin's camera** (`userland/components/camera/src/camera_device.c`, of the Darwin 16.5 generation) presents two
  cameras the way an iPhone X has them (optics and formats, which Darwin's capture stack matches its
  presets to). Which of the phone's sensors is the back and which the front camera, and whether a
  sensor's pictures are upside down, is the board's (`camera { }` `darwin-sensor`, `darwin-front`, a sensor's
  `upside-down`); a sensor's colour tuning is found by its chip (`fw/camera-CHIP.isp`, made by
  `userland/components/camera/tools/camtuning.py` from the phone's tuning file).
- **Writing to the phone's storage** needs a partition of the port's own, named `darwin`, and its
  GPT entry in the board file's `storage { }`: both GUIDs, the first and last block, and the block from
  which writing is allowed. The loader serves a write only into a partition that is that entry in
  every field (`boot/loader/src/own_partition.c`), the kernel asks for one only there
  (`bsd/dev/board/storage/ufs.c`), and the firmware bounds it to the partition. A board without
  `storage { }` is never written; reading works, the data volume lives in RAM.
- **Renoir's own boot path** uses a loader and tools that are not in this repository yet
  (see "What is not in this repository" in [architecture.md](../architecture.md)).
