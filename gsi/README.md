# gsi: iOS as an Android GSI

The kernel of this repository compiled as a Linux program, and all that runs beside it on the Linux an Android phone
already has. Nothing of it is in a phone's own kernel, and a phone's own kernel needs nothing of it.

How to build an image: [Documentation/gsi.md](../Documentation/gsi.md). How it works, and what was measured on phones:
[Documentation/gsi-internals.md](../Documentation/gsi-internals.md).

| Here | Where it runs, or goes | What |
| --- | --- | --- |
| `build.sh`, `layers/`, `files.list`, `sdk.sh` | the computer that builds | The image, a layer at a time: `build.sh list`, `check`, or a layer's name. `../build.config.gsi` is its configuration |
| `install.sh` | that computer, over adb | The image onto a phone: `check`, `put`, `boot`, `logs`, `remove` |
| `kernel/` | `osfmk/gsi/` in the kernel's tree | What takes the machine's place: processors, interrupts, memory, processes, over Linux's threads, signals and mappings |
| `drivers/` | `bsd/dev/gsi/` | The devices: disks, touch, sound, cameras, sensors, positions, Wi-Fi, Bluetooth, the battery, the GPU's memory |
| `iokit/` | `iokit/Kernel/` | The GPU's service for Metal, and a Mali's |
| `pexpert/`, `config/` | `pexpert/pexpert/arm64/`, `config/` | The machine's header (`GSI.h`) and build configuration (`MASTER.arm64.gsi`) |
| `host/` | the phone, on Linux | `darwin-launcher`: makes the memory, loads the kernel, shows the picture, keeps the phone cool |
| `stub/` | the phone, in every process | `darwin-stub`: what each process of iOS starts as |
| `daemons/` | the phone, on Android's HALs | One for each device the vendor's driver is asked for: `audiod`, `btd`, `camerad`, `gnssd`, `hapticd`, `sensord`, `wifid`; `sfshow` shows the picture through SurfaceFlinger, `standin` answers for the services this image leaves out |
| `gpud/` | the phone, on Linux | `darwin-gpud`: Metal's work on the phone's GPU |
| `image/` | the phone, at boot | What makes the image of the layers (`mkgsi.sh`, `mkroot.sh`), and what the image starts with (`darwin.rc`, `start.sh`) |
| `spike/` | a phone, by hand | The first look: what a trap costs on a phone |

`../kernel/lib.sh` (`OVERLAY_PLACES`) is what puts the kernel's four parts into its tree. Changes to Apple's files are in
`../kernel/patches/`, each inside `#if DARWIN_GSI` or `__BUILDING_XNU_LIB_GSI__`. The tests are `../workbench/gsi_*`.

It comes from [hakios-gsi](https://github.com/oosexgang/hakios-gsi), by vcvkk ([NOTICE.md](../NOTICE.md)).
