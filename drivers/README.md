# The drivers

A directory for each kind, as Linux's tree has them. Which of them runs on a phone is its board file's to say
([Documentation/drivers.md](../Documentation/drivers.md) has every driver with what it needs), and which are in a kernel at
all, the configuration's ([Documentation/kconfig.md](../Documentation/kconfig.md); each directory has its `Kconfig`).

| Directory | What |
| --- | --- |
| `board/` | What every driver stands on: which board this is (`board.c`, `board.h`), the list they are started from and put away by (`drivers.c`), the log, registers, caches, waits, boot arguments and firmware files. |
| `soc/` | What the drivers of a Snapdragon share: pins, clocks, supplies, the buses of the PMICs and of the serial engines, TrustZone, the SMMU, shared memory, and the other processors with their firmware and their messages (GLINK, QRTR, QMI, FastRPC). |
| `cpufreq/` | The cores' and the memory's speed. |
| `power/` | The battery, the PMIC's clock, the thermal limiter. |
| `storage/` | The phone's UFS, an emulator's disk, an image with only some of its blocks, files of the RAM disks. |
| `input/` | Touch screens, keys, HID devices made by programs, the vibration motor. |
| `sensors/` | Accelerometers and gyroscopes on a bus, and the sensor hub of the audio DSP. |
| `video/` | The panel's light, where its refresh is, and the flashlight. |
| `gpu/` | The Adreno. |
| `sound/` | What Darwin plays and records. |
| `media/` | The cameras. |
| `net/` | `en0`, Wi-Fi and what Darwin's Wi-Fi daemon asks of it, an emulator's network. |
| `bluetooth/` | The controllers, and Darwin's side of them. |
| `modem/` | The modem: its services, its SIM, data sessions and packets, GNSS. |
| `virtio/` | The transport of an emulator's devices; each driver on it is with its kind. |
| `iokit/` | The stand-ins for Apple's closed kernel extensions, which Darwin's programs talk to. |

**In the kernel's tree** all of them but `iokit/` are one directory, `bsd/dev/board/` (`kernel/lib.sh`, `OVERLAY_PLACES`),
and `iokit/` is `iokit/Kernel/`. So a driver includes another's header by its name alone (`#include "soc.h"`), from
elsewhere in the kernel as `"board/soc.h"`, whichever directory it is in here; no two files may have one name
(`kernel/assemble.sh` refuses it); and a driver can move between the directories without a change to its code or to the
build. `tools/kernel-view.sh DIR` lays the tree's view out as links, for an editor or a compiler.

To write one: [Documentation/writing-a-driver.md](../Documentation/writing-a-driver.md); `scripts/new-driver.py` makes the
files it takes.
