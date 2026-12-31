# A GSI that gets iOS by itself

`GSI_IOS=phone` makes `5-image/system.img`: the GSI of [gsi.md](gsi.md) without iOS in it. The first time a phone starts it, the
panel asks for a Wi-Fi network, and the phone downloads iOS from Apple's own server and prepares it. Nothing of Apple's is
in the image, so it can be given to others; the one with iOS in it cannot.

Where it stands, 2026-12-26: on a POCO X5 Pro, in its own Android, `darwin-setup` has read iOS 27.2 (24B119) from Apple's
server for 25 seconds (625 MB), was killed, went on from the IPSW's file and made a volume whose every sum is right, 181 seconds
in all. `darwin-installer` has shown its screens on that phone's panel, taken touches and found the networks around. **The
image itself has not been started on a phone**, and nobody has downloaded all of iOS with it. The menus below are of
2026-12-31: drawn and tested on a computer at six panels' sizes, not yet seen on a phone.

## For who installs it

The phone: one that starts Google's own Android 17 GSI (arm64), its bootloader unlocked, with 27 GB free. DSU Sideloader installs `system.img`; give
it 24 GB or more of userdata, as iOS takes 14 and its own data wants the rest. `USERDATA_MB=24576 gsi/install.sh put` does the
same from a computer, with root.

1. The phone starts into "HackiOS". Tap "Choose a Wi-Fi Network", choose one, type its password.
2. It downloads 10.4 GB. Leave it on its charger. Turned off, or out of the network's reach, it goes on where it was.
3. iOS starts when the bar is full. The first start takes some minutes.

The menus, in English, Russian and Ukrainian:

| | |
| --- | --- |
| This Phone | The model, the chip, the GPU, the memory, the screen, the battery and Linux's version, as the phone itself says them. What it does not say has no row |
| Language | Kept for the next start |
| Power and Reset | Restart, turn off, and, where an installation was begun, start over: it asks once more, then deletes `system.part`, `scratch.part` and `state` and nothing else |
| Pause | While it works. "Continue Installation" goes on from what is on the flash |

The list of networks is moved with a finger. Below 30% without a charger, the first screen says to connect one.

The next reboot is the phone's own system, unless DSU was told to stay.

**adb is open in this image**: root, over USB, with no key asked for, so that a phone that does not start can be looked into. Whoever
has the phone and a cable has all that is in the GSI's data. It is an image to try, not to keep one's own things in.

Without Wi-Fi, over adb, the IPSW can be given instead (its address is in `SETUP/build.config`):

```sh
adb push iPhone12,1_27.2_24B119_Restore.ipsw /data/darwin/ios/restore.ipsw
```

"Try Again", or a restart, then uses it. It is deleted when iOS is ready. The userdata must hold it as well: 11 GB more.

## Building it

```sh
userland/darwin/tools/unpack.sh IPSW ../ios27       # once
GSI_IOS=phone GSI_IPSW=IPSW GSI_BASE=~/system.img gsi/build.sh
```

It needs what [gsi.md](gsi.md) says, and Rust with the standard library for `aarch64-linux-android`, a JDK, OpenSSL's headers and
`liblzfse` (`LZFSE_LIB=`). `gsi/build.sh check` says what is missing. The recipe's build makes the whole volume once, as a phone
will, for its sums: 25 GB of room for some minutes, and the images' keys from Apple's server.

## How it works

Our iOS volume is made by `mkimage26.py`: files of the IPSW's three disk images, some changed, in an APFS of `mkapfs`. A phone
has neither the memory nor the tools for that. So a computer does it once and writes down where every byte came from.

| | |
| --- | --- |
| `gsi/setup/apfs-map.c` | Where each file of a disk image lies in it, and how it is compressed |
| `gsi/setup/recipe.py` | The volume as a list: this run of blocks from there; this file unpacked; these bytes changed, as code signatures and pointer authentication are; these bytes ours |
| `recipe`, `sums` | That list, 15 MB with our own bytes in it, and a SHA-256 for every 64 MB of the volume |
| `darwin-setup` | Rust, no crates. Reads the IPSW front to back, once, from the network or a file; decrypts Apple's AEA segment by segment; writes each run where it belongs |
| `darwin-fetch.dex` | HTTPS through Android's own Java, which has the certificates. Only Apple's hosts are asked |
| `darwin-installer` | The screens (`gsi/setup/screen/ui.c`), what the phone is (`phone.c`), Wi-Fi through `darwin-wifid`, DHCP, the clock |

The volume grows in `system.part`; `scratch.part` holds 0.7 GB that is needed out of order. `state` says how far both are on
the disk, and is written after them. At the end the whole is compared with `sums`, and only then is it called `system.apfs`.
A wrong sum starts the installation over.

What is asked of whom: the IPSW's ranges and the images' keys of Apple; the time of `time.apple.com` if the phone's clock is
older than the image. Nothing is sent to anyone else. The network's name and password are kept in the GSI's own data, readable by
root alone, for iOS to join it too.

`gsi/setup/screen/preview.c` draws every screen into picture files on a computer, and `tests/gsi_setup_test.c` checks that nothing on
them is cut and everything can be touched. `darwin-installer` ends with 0 when iOS is there, 1 when it could not show itself, 2 to turn
the phone off, 3 to restart it; `gsi/image/start.sh` does that.

The log is `/data/local/tmp/darwin/install.log` in the GSI (`gsi/install.sh logs`).
