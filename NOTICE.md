# Licences and third-party notices

## Our work

- `userland/` is HackiOS (hackios-xnu-kernel; the user space has since moved into it) with our changes; it keeps HackiOS's
  licence (`APPLE_LICENSE`). So does `makedefs/deps/`, which was HackiOS's `xnu-deps/`, and so does `gsi/loader/`, from
  HackiOS's `xnuloader/`.
- `userland/components/`: each file keeps the licence of where it came from. What came from `userland/` and `userland/darwin/`
  (the Metal device and its compiler's tests, the camera's capture device, the audio plug-in, the libraries put
  into Darwin's programs) keeps HackiOS's, as above; `userland/arcturus/` (Arcturus
  Engine: its `LICENSE` and `NOTICE`) and the files with an `SPDX-License-Identifier` say their own.
- `tools/`, `tests/`, `userland/boards/`, `SETUP/` of this repository and the documentation written
  for it: MIT (`LICENSE`).
- `tools/apfs/lib/`: the APFS reading and writing code of the kernel's driver, APSL-2.0 (`APPLE_LICENSE`) unless a file
  says otherwise.
- `tools/apfs/lib/libdeflate/`: libdeflate, MIT (Eric Biggers; Google LLC)
- `tools/apfs/lib/libzbitmap/`: libzbitmap, GPL-2.0+ OR MIT, taken under MIT (Corellium LLC)

## The Android GSI (`gsi/`)

From [hakios-gsi](https://github.com/oosexgang/hakios-gsi), a fork of this repository, at `39b2010b`, written by vcvkk, with
the kernel's parts, the tests and what it changed in `userland/`. It is under this repository's licences: what is compiled into the kernel (`gsi/kernel/`,
`gsi/drivers/`) under the APSL-2.0, as the kernel they are compiled into. In it, of others:

- `gsi/gpud/msm_kgsl.h`: Linux's (GPL-2.0 WITH Linux-syscall-note, The Linux Foundation), an interface's header.
- `gsi/gpud/kbase/mali_kbase_uapi.h`: the numbers and structures of Arm's kbase interface, written out.
- `gsi/gpud/arcturus-engine/chip_table.inc` and the patches `gsi/gpud/*.patch`: data of, and changes to, Mesa
  (MIT). Mesa itself is not here.
- `gsi/setup/screen/font.h`, `banner.h`: letters drawn from Lato Regular, Copyright (c) 2010-2013 tyPoland Lukasz Dziedzic,
  SIL Open Font License 1.1 (`gsi/setup/screen/OFL-1.1`).
- `gsi/host/font8x16.h`: the font of Darwin's console, Ka-Ping Yee's, "may be freely used for any purpose".

`reims-vgpu`, which `darwin-gpud` is built over, is a project of its own and not here.

## Other ports of Darwin to phones

What other ports found about Darwin's own side is credited where it is used, in the comment beside the code: the OnePlus
Nord 2 (MediaTek) port of iOS, `frxncyyy/ios-denniz`, and through it HackiOS's MediaTek port. Ideas only are taken where
its code is not under the APSL: nothing of its code or text.

## Excluded from this repository

Firmware and binaries of others are not repository content; `tools/check-publishable.sh` looks for them:
Apple's Darwin files and shaders, vendors' firmware and device trees.
