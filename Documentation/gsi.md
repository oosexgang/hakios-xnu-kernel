# The GSI, a layer at a time

A system image that Android's DSU installs on an unlocked arm64 phone, with iOS 27's user space in it and nothing of the
phone's own replaced: the kernel is this repository's XNU, compiled as a Linux program (`arch/um`), running on the Linux
the phone already has. [um.md](um.md) says how that works and what the image does on a phone. This page is how to build it.

Where it stands: the parts come from [hakios-gsi](https://github.com/oosexgang/hakios-gsi), where such images ran on
phones. In this tree the kernel has been built and linked for it, and the image's script has been run over stand-ins
(`workbench/gsi_layers_test.py`). Nobody has built a whole image from this tree yet, nor booted one.

## The layers

```
  5  image    darwin-gsi.img: all of it in Google's image, signed, for DSU
  4  darwin   system.apfs, root26-ios.apfs, flashboot.apfs, identity.idnt: iOS, out of your IPSW
  3  gpu      darwin-gpud and a Metal plug-in (may be left out: the processors draw)
  2  host     umk, um-stub and a daemon for each device: Android's side
  1  kernel   kernel.um: XNU as a Linux program
  0  base     Google's Android GSI, given: init, adb, the services the vendor's HALs need
  ---------------------------------------------------------------------------------------
     the phone's own: bootloader, boot image and Linux, vendor partition. Not touched.
```

| Layer | Needs | Made by | Goes to |
| --- | --- | --- | --- |
| 0 base | `GSI_BASE=system.img`: `aosp_arm64`, unpacked, of the phone's vendor's Android release or a newer one | nothing: it is Google's | |
| 1 kernel | the assembled tree (`kernel/assemble.sh`), what `kernel/build.sh` needs ([building.md](building.md)) | `kernel/build.sh`, `arch/um/host/link.sh` | `/system/darwin/` |
| 2 host | Android's NDK; its SDK (a platform and build-tools) and a JDK | `arch/um/host/build.sh` | `/system/darwin/`, `/system/bin/`, `/system/framework/` |
| 3 gpu | `GSI_GPU=gpud`, a built `reims-vgpu` (`REIMS`), a macOS SDK (`MACOS_SDK`) | `arch/um/gpud/build.sh`, `bundle.sh`, `turnip.sh` | `/system/bin/`, and the plug-in into layer 4's small image |
| 4 darwin | the IPSW you have, unpacked (`darwin/tools/unpack.sh`), `ldid`, `mkapfs` | the phones' own scripts in `darwin/`, then `arch/um/gsi/mkroot.sh` | `/system/darwin/` |
| 5 image | `debugfs`, `resize2fs`, `e2fsck`, `avbtool`, `openssl` | `arch/um/gsi/mkgsi.sh` | `build/gsi/5-image/` |

A layer takes nothing from another but the files it made. So a layer can be built on another machine, or taken from
another build: put its files into its directory, and it counts as made.

## Building

```sh
arch/um/gsi/build.sh list            # the layers, their files, which are there
arch/um/gsi/build.sh check           # what is still needed, for every layer at once
darwin/tools/unpack.sh IPSW ../ios27 # once: the IPSW you have
GSI_BASE=~/system.img make gsi       # every layer not made yet, then the image
arch/um/gsi/build.sh kernel image    # after a change to the kernel: those two again
```

`make gsi-check` is `check`. Nothing is downloaded, and nothing touches a phone. If something is missing, the build
stops before the first layer and says all of it. The configuration is `build.config.gsi`; any value of it can be given in
the environment instead.

The files end up so:

```
build/gsi/
  1-kernel/kernel.um
  2-host/       umk um-stub secilc klog dsuput darwin-*d darwin-*.dex libdarwin-sfshow.so
  3-gpu/        darwin-gpud reims-graphics [libvulkan_freedreno.so] [arcturus-engine/]
  4-darwin/     system.apfs root26-ios.apfs flashboot.apfs identity.idnt; ios/ is its workplace
  machine/      links to all of these: what mkgsi.sh is given
  5-image/      darwin-gsi.img and its .sha256
  avb.pem       the key the image is signed with, if AVB_KEY gave none; keep it, an update needs the same one
```

Layer 4 works in `4-darwin/ios/`, a directory of links to the unpacked IPSW. A phone's own images beside the IPSW stay as
they are.

## Where the code is

| Where | What |
| --- | --- |
| `build.config.gsi` | The configuration |
| `arch/um/gsi/build.sh` | The layers in order: `list`, `check`, building |
| `arch/um/gsi/layers/NAME.sh` | One layer: `layer_about`, `layer_needs`, `layer_build` |
| `arch/um/gsi/files.list` | Every file the image gets, its layer, path, mode, owner and label. The one place a file is added |
| `arch/um/gsi/mkgsi.sh`, `mkroot.sh` | Google's image changed; our small image made the GSI's |
| `arch/um/gsi/start.sh`, `darwin.rc`, `darwin.cil`, `secilc.c`, `klog.c` | What runs on the phone at boot |
| `arch/um/gsi/dsuput.c` | Installs the image where gsid will not ([um.md](um.md#without-gsid-dsuput)) |
| `arch/um/sdk.sh` | Finds the NDK and the SDK, on Linux and on a Mac |
| `arch/um/kernel/`, `arch/um/drivers/` | Layer 1's own code; the rest of it is the kernel every phone has |
| `arch/um/host/`, `stub/`, `hapticd/` ... | Layer 2 |
| `arch/um/gpud/` | Layer 3 |

## Adding to it

- A daemon for another device: its directory in `arch/um/`, a line in `arch/um/host/build.sh`, a line in `files.list`, and
  what starts it in `start.sh`. The test says which of these was forgotten.
- A layer: a file in `layers/`, its name in `build.sh`'s `LAYERS`.

## The GPU

By default (`GSI_GPU=none`) the image has no GPU's host, and CoreAnimation draws on the processors: it needs nothing that
is not in this repository, and it is slow. `GSI_GPU=gpud` builds `darwin-gpud` over `reims-vgpu`, a project of its own
whose checkout has to be given. `GSI_ARCTURUS=1` adds this tree's Metal engine for the Adreno it is written for, the A635
family (Snapdragon 778G and 7c+ Gen 3).

## What is not in it

Apple's files, Google's image and vendors' firmware are never in this repository: the first two you give, the third stays
on the phone. An image holds Apple's system, so it is for your own use; `build/` is not committed.

These parts of hakios-gsi are not here: its FairPlay and App Store additions, and its graphics engine's Mali backend
and A7XX and A8XX streams, which belong to an engine that has since gone another way than ours.
