# The GSI, a layer at a time

A system image that Android's DSU installs on an unlocked arm64 phone, with iOS 27's user space in it and nothing of the
phone's own replaced: the kernel is this repository's XNU, compiled as a Linux program (`gsi/kernel/`), running on the Linux
the phone already has. [gsi-internals.md](gsi-internals.md) says how that works and what the image does on a phone. This page is how to build it.

Where it stands: the parts come from [hakios-gsi](https://github.com/oosexgang/hakios-gsi), where such images ran on
phones. A whole image has been built from this tree, on a Mac, of iOS 27.2 (24B119) and Google's Android 17 QPR2
(CP4A.261205.010), without a GPU layer and with `GSI_GPU=arcturus`, and `gsi/build.sh verify` finds in both what went in. Nobody has booted an image
of this tree on a phone yet.

## The layers

```
  5  image    darwin-gsi.img: all of it in Google's image, signed, for DSU
  4  darwin   system.apfs, root26-ios.apfs, flashboot.apfs, identity.idnt: iOS, out of your IPSW
  3  gpu      darwin-gpud and a Metal plug-in (may be left out: the processors draw)
  2  host     darwin-launcher, darwin-stub and a daemon for each device: Android's side
  1  kernel   kernel.gsi: XNU as a Linux program
  0  base     Google's Android GSI, given: init, adb, the services the vendor's HALs need
  ---------------------------------------------------------------------------------------
     the phone's own: bootloader, boot image and Linux, vendor partition. Not touched.
```

| Layer | Needs | Made by | Goes to |
| --- | --- | --- | --- |
| 0 base | `GSI_BASE=system.img`: `aosp_arm64`, unpacked, of the phone's vendor's Android release or a newer one | nothing: it is Google's | |
| 1 kernel | a built `kernel.gsi` (`GSI_KERNEL=FILE`): this branch has no kernel sources, the kernel's branch builds it | nothing here | `/system/darwin/` |
| 2 host | Android's NDK; its SDK (a platform and build-tools) and a JDK | `gsi/host/build.sh` | `/system/darwin/`, `/system/bin/`, `/system/framework/` |
| 3 gpu | `GSI_GPU=arcturus`: the NDK, `meson`, `ninja`, `bison`, `flex`. `GSI_GPU=gpud`: a built `reims-vgpu` (`REIMS`), a macOS SDK (`MACOS_SDK`) | `gsi/gpud/build.sh`, `userland/darwin/userland/arcturus.sh`; `bundle.sh`, `turnip.sh` | `/system/bin/`, and the plug-in into layer 4's small image |
| 4 darwin | the IPSW you have, unpacked (`userland/darwin/tools/unpack.sh`), `ldid`, `mkapfs` | the phones' own scripts in `userland/darwin/`, then `gsi/image/mkroot.sh` | `/system/darwin/` |
| 5 image | `debugfs`, `resize2fs`, `e2fsck`, `avbtool`, `openssl` | `gsi/image/mkgsi.sh` | `build/gsi/5-image/` |

Where the tools come from, on a Mac (on Linux they are the distribution's, but for `mkapfs` and the SDK):

| Tool | From |
| --- | --- |
| NDK, SDK platform, build-tools | Android Studio's SDK Manager, or Google's archives unpacked under `~/Library/Android/sdk` (`gsi/sdk.sh` looks there) |
| JDK, `debugfs`, `resize2fs`, `e2fsck` | Homebrew's `openjdk` and `e2fsprogs`. Neither is linked into the PATH: add `$(brew --prefix)/opt/openjdk/bin` and `$(brew --prefix)/opt/e2fsprogs/sbin` |
| `mkapfs` | a checkout of [apfsprogs](https://github.com/linux-apfs/apfsprogs), then `tools/apfs/build-mkapfs.sh CHECKOUT OUT` |
| `avbtool` | `avbtool.py` of AOSP's `platform/external/avb`, saved as `avbtool` on the PATH |

A layer takes nothing from another but the files it made. So a layer can be built on another machine, or taken from
another build: put its files into its directory, and it counts as made.

## Building

```sh
gsi/build.sh list            # the layers, their files, which are there
gsi/build.sh check           # what is still needed, for every layer at once
userland/darwin/tools/unpack.sh IPSW ../ios27 # once: the IPSW you have
GSI_BASE=~/system.img make gsi       # every layer not made yet, then the image
GSI_KERNEL=FILE gsi/build.sh kernel image    # a new kernel in the image
gsi/build.sh verify          # the finished image read back: every file, the jobs, the ext4, the signature
```

`make gsi-check` is `check`. Nothing is downloaded, and nothing touches a phone. If something is missing, the build
stops before the first layer and says all of it. The configuration is `build.config.gsi`; any value of it can be given in
the environment instead.

The files end up so:

```
build/gsi/
  1-kernel/kernel.gsi
  2-host/       darwin-launcher darwin-stub secilc klog dsuput darwin-*d darwin-*.dex libdarwin-sfshow.so
  3-gpu/        darwin-gpud reims-graphics [libvulkan_freedreno.so] [arcturus-engine/]
  4-darwin/     system.apfs root26-ios.apfs flashboot.apfs identity.idnt; ios/ is its workplace
  machine/      links to all of these: what mkgsi.sh is given
  5-image/      darwin-gsi.img and its .sha256
  avb.pem       the key the image is signed with, if AVB_KEY gave none; keep it, an update needs the same one
```

Layer 4 works in `4-darwin/ios/`, a directory of links to the unpacked IPSW. A phone's own images beside the IPSW stay as
they are.

## With iOS in it, or without

`GSI_IOS=image`, the default, puts iOS into the image, out of your IPSW: for your own phone. `GSI_IOS=phone` makes
`5-image/system.img`, with a recipe in the place of iOS: the phone downloads it from Apple the first time it starts. That one holds
nothing of Apple's. [setup.md](setup.md) has both sides of it.

## Onto a phone

Where `/data` is on device-mapper, as stock firmware has it, DSU Sideloader installs the image. Where it is not, or a computer
is at hand:

```sh
gsi/install.sh check         # what the phone is and what stands in the way, all of it at once; only reads
gsi/install.sh put           # the same check, then the image, compared by its SHA-256 with what arrived; no reboot
gsi/install.sh boot          # the GSI, once; the reboot after it is the phone's own system
gsi/install.sh logs DIR      # while the GSI runs: all its logs. Back in the phone's own system: the kernel's
gsi/install.sh remove        # the GSI and its data off the phone
```

It needs root on the phone and an unlocked bootloader. The room on `/data` is the image's (9.2 GB), 4 GB for iOS
(`USERDATA_MB`), and what must stay free: a twentieth of `/data`, 2 GB at least; some 19 GB on a phone of 128. It writes files
in `/data/gsi` and `/metadata/gsi` and no partition the phone boots from. The script has been run against a stand-in for a
phone only.

## Where the code is

| Where | What |
| --- | --- |
| `build.config.gsi` | The configuration |
| `gsi/build.sh` | The layers in order: `list`, `check`, building |
| `gsi/layers/NAME.sh` | One layer: `layer_about`, `layer_needs`, `layer_build` |
| `gsi/files.list` | Every file the image gets, its layer, path, mode, owner and label. The one place a file is added |
| `gsi/image/mkgsi.sh`, `mkroot.sh` | Google's image changed; our small image made the GSI's |
| `gsi/image/verify.py` | A finished image compared with what went into it |
| `gsi/image/start.sh`, `darwin.rc`, `darwin.cil`, `secilc.c`, `klog.c` | What runs on the phone at boot |
| `gsi/install.sh` | The image onto a phone over adb, by `dsuput`: the check before, the logs after |
| `gsi/try-gpu.sh` | Whether the engine can draw with a phone's Vulkan driver, with nothing installed on it |
| `gsi/setup/` | iOS put onto the phone by the phone itself ([setup.md](setup.md)) |
| `gsi/image/dsuput.c` | Installs the image where gsid will not ([gsi-internals.md](gsi-internals.md#without-gsid-dsuput)) |
| `gsi/sdk.sh` | Finds the NDK and the SDK, on Linux and on a Mac |
| `gsi/kernel/`, `drivers/`, `iokit/`, `pexpert/`, `config/` | Layer 1's own code; the rest of it is the kernel every phone has |
| `gsi/host/`, `gsi/stub/`, `gsi/daemons/` | Layer 2: the launcher, the stub every process starts as, a daemon for each device |
| `gsi/gpud/` | Layer 3 |

## Adding to it

- A daemon for another device: its directory in `gsi/daemons/`, a line in `gsi/host/build.sh`, a line in `files.list`, and
  what starts it in `start.sh`. The test says which of these was forgotten.
- A layer: a file in `layers/`, its name in `build.sh`'s `LAYERS`.

## The GPU

By default (`GSI_GPU=none`) the image has no GPU's host, and CoreAnimation draws on the processors: it needs nothing that
is not in this repository, and it is slow.

`GSI_GPU=arcturus` is Metal on the Adreno this tree's own engine is written for, the A635 family (Snapdragon 778G and
7c+ Gen 3), and needs no other project's code but Mesa's shader compiler, which its script gets. On a phone with another
GPU such an image gives CoreAnimation the phone's OpenGL ES, and applications no Metal. The first start compiles the
shaders the system draws with, which takes minutes (576 s of CoreAnimation's on redwood); they are kept in the data volume,
and `ARCTURUS_SEED=DIR` puts the ones of an earlier run of the same build into the image (`gsi/image/cache-pull.sh`).

`GSI_GPU=gpud` is Metal on any phone whose Vulkan is good enough: `darwin-gpud` over `reims-vgpu`, a project of its own
whose checkout has to be given. `GSI_ARCTURUS=1` adds the engine to it.

What draws with an image of `GSI_GPU=arcturus`, by the phone's GPU:

| GPU | Phones, for example | By itself | Asked for, with `vulkan` |
| --- | --- | --- | --- |
| Adreno 6xx | Snapdragon 6xx to 8xx up to 2022 | The engine's own packets, through kgsl | The engine through Vulkan |
| Adreno 7xx and later | Snapdragon 8 Gen 1 and later | OpenGL ES, CoreAnimation alone | The engine through Vulkan |
| Mali | Pixel 6 to 9 (Tensor), Dimensity, Helio, Exynos | OpenGL ES, CoreAnimation alone | The engine through Vulkan |
| PowerVR, Xclipse | Pixel 10, some Helio; Exynos 2200 and later | OpenGL ES, CoreAnimation alone | The engine through Vulkan |

**The last column has not been seen on a phone yet**: how to ask for it, and what it says of itself, is in
[gsi-internals.md](gsi-internals.md#arcturus-engine-over-vulkan). Whether a phone's driver is good enough can be found out
without installing anything and without root:

```bash
make -C userland/arcturus compare MESA=1 RUST=1     # on a Mac
gsi/try-gpu.sh scenes scenes.arv           # the engine's test scenes, written down there
gsi/try-gpu.sh scenes.arv report.txt       # and drawn by the phone adb sees
```

The report has a line for each scene the driver drew otherwise than a Mac's GPU, or not at all. It is what to send for a
phone that is not in the table's examples.

## What is not in it

Apple's files, Google's image and vendors' firmware are never in this repository: the first two you give, the third stays
on the phone. An image with iOS in it is for your own use; `build/` is not committed.

In hakios-gsi these parts are in a directory `um` beside the processors', and their names begin with that: the launcher is
`umk` there, the kernel `kernel.um`, a boot argument `um_...`. Here all of it is `gsi`, so a file of one does not work with the other's: build the layers
from one tree.

These parts of hakios-gsi are not here: its FairPlay and App Store additions, and its graphics engine's Mali backend
and A7XX and A8XX streams, which belong to an engine that has since gone another way than ours.
