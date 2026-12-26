# HackiOS GSI

iOS as an Android GSI: a system image that runs iOS's user space on XNU, which runs as a program on the Linux an arm64
Android phone already has. This branch holds what builds that image, and no kernel sources.

There are no Apple files here: no firmware, no IPSW, no system image, no screenshot. You make them on your own machine
from files you have, or the phone downloads iOS from Apple itself.

## Install on a phone

[doc/gsi/install.md](doc/gsi/install.md)

## Build

```sh
makedefs/toolchain.sh                      # the cross compiler for iOS's side, once
export GSI_BASE=system.img                 # Google's Android GSI for arm64
export GSI_KERNEL=kernel.gsi               # the kernel, built beforehand (see below)
gsi/build.sh check                         # what is still missing
gsi/build.sh
```

`GSI_IOS=phone` makes an image without iOS in it. [doc/gsi/gsi.md](doc/gsi/gsi.md) says what each layer needs,
[doc/gsi/setup.md](doc/gsi/setup.md) how an image without iOS sets itself up.

## The kernel

`kernel.gsi` is XNU built as a Linux program. This branch does not build it: its sources, with the rest of the tree, are
in `HackiOS-GSI-source.tar.xz`, beside the image: [download](https://drive.google.com/drive/folders/1-q9GpXftPkqYz6uBRm-Do4sS6KbxH7Xz).

## What is here

| Directory | What |
| --- | --- |
| [`gsi/`](gsi/README.md) | The image: its layers, what runs on Android, the GPU, the installer |
| `userland/` | What is put into iOS, and the programs beside it |
| `makedefs/` | The cross compiler |
| `SETUP/` | The build's configurations |
| `tools/` | Images, APFS, phones' descriptions |
| `tests/` | Tests that need no phone: `tests/run.sh` |

## Licence

`userland/`, `gsi/kernel/`, `gsi/drivers/` and `makedefs/deps/` are under the Apple Public Source License 2.0
([APPLE_LICENSE](APPLE_LICENSE)). The rest of our work is MIT ([LICENSE](LICENSE)). [NOTICE.md](NOTICE.md) says which file
has which, and what is others'.
