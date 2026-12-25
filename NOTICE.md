# Licences and third-party notices

## Our work

- `makedefs/patches/` and the kernel's files of ours, which are at their paths in Apple's tree (`bsd/`, `config/`,
  `EXTERNAL_HEADERS/`, `iokit/`, `libkern/`, `osfmk/`, `pexpert/pexpert/`; `makedefs/lib.sh` lists them), modify and extend Apple's xnu, published under the Apple Public Source
  License 2.0, and are distributed under the same licence (`APPLE_LICENSE`).
- `userland/` is HackiOS (hackios-xnu-kernel; the user space has since moved into it) with our changes; it keeps HackiOS's
  licence (`APPLE_LICENSE`). So do `boot/loader/` and `makedefs/deps/`, which were HackiOS's `xnuloader/` and
  `xnu-deps/`.
- `userland/components/`: each file keeps the licence of where it came from. What came from `userland/` and `userland/darwin/`
  (the Metal device and its compiler's tests, the camera's capture device, the audio plug-in, the libraries put
  into Darwin's programs) keeps HackiOS's, as above; `userland/arcturus/` (Arcturus
  Engine: its `LICENSE` and `NOTICE`) and the files with an `SPDX-License-Identifier` say their own.
- `tools/`, `tests/`, `pexpert/boards/`, `SETUP/` of this repository and the documentation written
  for it: MIT (`LICENSE`).

## Files inside the kernel overlay that keep their own licence

- `bsd/miscfs/apfs/libdeflate/`, `apfs_deflate.c`: libdeflate, MIT (Eric Biggers; Google LLC)
- `bsd/miscfs/apfs/libzbitmap/`, `apfs_zbitmap.c`: libzbitmap, GPL-2.0+ OR MIT, taken under MIT (Corellium LLC)

## Linux

Our drivers (`bsd/dev/board/*/*.c`, `BoardGPU.cpp`, ...) name the Linux drivers whose register layouts and bring-up
order they follow (msm/adreno, qcom clocks and PHYs, cs35l41, spi-geni, ...). They are written for xnu, not copied.
The optional Wi-Fi build script (`makedefs/lx/build.sh`) fetches Linux's ath11k
(BSD-3-Clause-Clear, with an ISC header) and FreeBSD's LinuxKPI headers (BSD-2-Clause).
Those fetched sources are not in this repository. The current Renoir configuration does not link
an external Wi-Fi object.

The Bluetooth controller's firmware is sent as Linux's Qualcomm Bluetooth driver (btqca.c) sends it (the files' TLV and ELF
forms, the segments of the vendor command 0xfc00, which answers a download mode leaves out): `bsd/dev/board/bluetooth/bt_qca.h` is written
from what that driver does, not from its code.

## The Android GSI (`gsi/`)

From [hakios-gsi](https://github.com/oosexgang/hakios-gsi), a fork of this repository, at `39b2010b`, written by vcvkk, with
the kernel's parts, their hooks in `makedefs/patches/`, the tests and what it changed in `bsd/miscfs/apfs/`, `userland/` and
`userland/components/`. It is under this repository's licences: what is compiled into the kernel (`gsi/kernel/`,
`gsi/drivers/`) under the APSL-2.0, as the other overlay. In it, of others:

- `gsi/gpud/msm_kgsl.h`: Linux's (GPL-2.0 WITH Linux-syscall-note, The Linux Foundation), an interface's header.
- `gsi/gpud/kbase/mali_kbase_uapi.h`: the numbers and structures of Arm's kbase interface, written out.
- `gsi/gpud/arcturus-engine/chip_table.inc` and the patches `gsi/gpud/*.patch`: data of, and changes to, Mesa
  (MIT). Mesa itself is not here.
- `gsi/host/font8x16.h`: the font of Darwin's console, Ka-Ping Yee's, "may be freely used for any purpose".

`reims-vgpu`, which `darwin-gpud` is built over, is a project of its own and not here.

## Other ports of Darwin to phones

What other ports found about Darwin's own side -- what its daemons ask a driver and what they do with the answer --
is credited where it is used, in the comment beside the code and in the commit: the OnePlus Nord 2 (MediaTek) port of
iOS, `frxncyyy/ios-denniz`, branch `nord2-port-20261116` (its kernel pieces under APSL-2.0, its own credits in its
LICENSES-AND-CREDITS.md), and through it HackiOS's MediaTek port: what bluetoothd opens and asks of a controller
(`bsd/dev/board/bluetooth/bt_hci.h`, `bsd/dev/board/bluetooth/bt_host.c`, `iokit/Kernel/BoardBluetooth.cpp`), Wi-Fi's RSSI bounds, the sandbox's
extensions, the application log's name alone. From its own findings, not its code: what holds locationd here (its FairPlay
signer waiting on fairplayd, `userland/components/location/inject_locationd.c`) and the motor's tap as one short tick at a low
fixed gain (`bsd/dev/board/input/haptic.c`, `haptic_tap_gain=`). Nothing of its GPU stack, which it says derives from sources whose licence it has not checked,
is taken; nor its device data.
Thirteen more are taken as ideas only, written anew here with nothing of its code or text, because what it wrote for them
is not, or not wholly, under the APSL by its own notes (a file of ios-sweet's, a file a patch adds, its own tools): a
floor under the clock (its piece 0530; `iokit/Kernel/build_date.h`, `userland/init/init.c`), `/private/var` named "apfs" to
fileproviderd (0734; `bsd/miscfs/ramfs/ramfs.c`), a container path for application extensions (0730;
`bsd/kern/kern_minimac.c`), the time of day kept by the PMIC's clock and a saved difference (0540;
`bsd/dev/board/power/rtc.c`, `userland/init/init.c`), dasd's 1970 modulation time taken out of a kept data volume (its dasdmod1;
`userland/init/init.c`), fairplayd's restarts spaced out, where it takes the job out (its respawn1; `userland/userland/mkjobs.py`),
Messages' last build written for it (its 0277y; `userland/darwin/userland/root26-darwin.sh`, `userland/userland/build.sh`),
Messages' BlastDoor told it is sandboxed (its 0277v; `bsd/kern/sandbox_blastdoor.h`, `kern_minimac.c`),
the IOSurfaces marked volatile counted, which its 0417 and 0418 purge (`iokit/Kernel/MiniIOSurface.cpp`: only
counted here, nothing purged), the phone's orientation given to Darwin as orientation events of a sensor service, as
an iPhone's always-on processor gives it (its 0761; `userland/userland/src/hid_orientation.h`, `bsd/dev/board/sensors/imu.c`),
the accelerometer's samples given to Darwin's motion stack as accelerometer events of Apple's own sensor service, in g
and at the rate the service is asked for, as far as the kernel reads them, and the gyroscope's rates beside them as
gyroscope events of Apple's own gyroscope service, in radians per second on the same axes (its 0760;
`userland/userland/src/hid_motion.h`, `userland/userland/src/hid_gyro.h`, `bsd/dev/board/sensors/imu.c`), a charger plugged in or pulled out between two of the battery's rounds calling for a round at once (its 0703;
`bsd/dev/board/power/plug_watch_core.h`, `bsd/dev/board/soc/adsp.c`), and how long the charge lasts, or until the battery is
full, said by Darwin's power source in minutes from the charge and an averaged current (its 0701;
`bsd/dev/board/power/battery_core.h`, `bsd/dev/board/power/battery.c`, `iokit/Kernel/BoardBattery.cpp`).

## Excluded from this repository

Firmware and binaries of others are not repository content; `tools/check-publishable.sh` looks for them:
Apple's Darwin files and shaders, Qualcomm/Xiaomi firmware (ADSP, GPU, Wi-Fi, Bluetooth, touch), device trees,
prebuilt UEFI drivers, and the touch firmware header `focaltech_fw.h`
(make it from your own phone with `tools/mk-focaltech-fw.py`).
