# OpenDuet

OpenCore's own UEFI for Snapdragon phones, in place of a Mu-Silicium built for each phone. (OpenCore's OpenDuet is
UEFI on top of a PC's BIOS; this one is UEFI on top of a phone's ABL.)

| File | What |
| --- | --- |
| `OpenDuet.S` | the arm64 Linux image header ABL checks, the drop from EL2 to EL1, the relocation, the stack, the vectors, the MMU switched on |
| `OpenDuet.c` | the device tree read, the page tables, the payload put in place, the UEFI tables and services, the PE loader |
| `Efi.h` | the UEFI tables and protocols as the specification lays them out |
| `OpenDuet.ld` | one position-independent image from 0; its bss in the file, so the payload behind it is never under it |

## The boot

```
fastboot boot boot.img
  ABL: the kernel of boot.img decompressed -- OpenDuet, the payload behind it -- and started as Linux, x0 = the
       phone's device tree (picked from the boot image's, the memory and reserved regions filled in by ABL)
  OpenDuet:
    1. the tree read: RAM (/memory), reserved regions (/reserved-memory, /memreserve/), PSCI's call, a PL011 (QEMU)
    2. page tables, 1:1, 39 bits: the free RAM cached, the screen not cached, the reserved RAM not mapped at all (a
       cached mapping of a protected region faults the moment the CPU reads ahead into it); MMIO below 4 GiB as device
    3. the payload copied to its base (0xF0000000: where HackiOS's loader looks)
    4. the UEFI: memory map, pages and pool (given back when freed), GOP with Blt (the framebuffer ABL left lit),
       stall, events (signalled, or by a timer: SetTimer, WaitForEvent), text out, reset (PSCI), LoadOptions (the
       payload's command line, UTF-16), variables kept in RAM (boot-args under Apple's GUID from the start,
       as OpenCore's NVRAM > Add puts it; 16 of them, 1 KiB each; a restart forgets them), and GetTime: the time
       OpenCore packed the image, counted on by the timer (HackiOS's loader gives it to the kernel as boot-epoch)
    5. loader.efi from the payload, laid out and relocated as a PE32+ program, and started
```

What is per phone is not in the code but in the config block at 0x40 of the image (`struct duet_config`), which
`Library/OcDuetLib.py` fills in when it packs: the screen (base, width, height, stride), the payload's place, the
time.

## Seeing where it stopped

| Stripe at the top of the screen | Done |
| --- | --- |
| white | OpenDuet started, the screen written with the MMU off |
| blue | the page tables made, the MMU on |
| green | the payload in place, the UEFI tables made |
| yellow | the loader started (its own screen follows) |
| red, the whole top | a fault, or a check that failed: the reason is written under the stripes |
| magenta, the whole top | the loader asked for a reset: the screen is kept a minute, its last lines on it |

Under red stripes OpenDuet writes what stopped it, in capitals, and the value it was looking at: "OPENDUET STOPPED: THE
PAYLOAD'S PLACE IS NOT FREE RAM ON THIS PHONE, VALUE 0X00000000F0000000". A fault writes its vector, ESR, ELR and FAR.
On QEMU the same is on the serial port.

`opencore qemu EFI --duet` runs the same image in QEMU (`-kernel`, as ABL starts it), its log on the serial port.

## Built

`Library/OcDuetLib.py` (by `opencore build`): `clang --target=aarch64-none-elf -ffreestanding -fpie -mstrict-align`,
`ld.lld -pie`, `llvm-objcopy -O binary` with the bss kept in the file.

## What ABL leaves running

ABL starts OpenDuet as it starts Linux, and two things it leaves on are Linux's to look after. OpenDuet stops
them before it takes the RAM:

- Qualcomm's hypervisor watchdog (`qcom,hh-watchdog`, Linux's `hh_virt_wdt`): nothing here feeds it, and it reset
  the phone some seconds after the loader's screen. Stopped with its SMC (control 2).
- The USB controller of ABL's fastboot (`snps,dwc3`, the ones not disabled): halted and its event buffer taken from
  it, which is in what is now free RAM.

## The console

A phone has no serial port: what OpenDuet and the loader write (ConOut) is drawn on the screen under the stripes,
grey, from the top again when it reaches the bottom.

## The storage

ABL leaves the UFS host controller (`qcom,ufshc`) on, its link up and its transfer request list running: it has just
read the boot partition through it. OpenDuet puts a list of its own in, asks logical units 0-7 their size (READ
CAPACITY) and gives each that answers as Block I/O, a whole unit, with a device path that names its LUN
(Messaging/UFS). The loader reads the units' GPTs itself. One command at a time, polled; the caches cleaned and
invalidated around each (the controller is not coherent); DMA below 4 GB, through a bounce buffer when the caller's
memory is not. On redwood: units 0-5, 97 partitions, and the kernel's root read from `darwin` through it.

Each unit's GPT (the primary one, only when its header's and its entries' CRCs are right) is given as partitions too,
as a UEFI gives them: Block I/O inside the partition, Partition Info (the GPT entry), a device path (the unit's, then a
hard drive node). Writes are on (`UFS_WRITES`): on redwood the loader kept its log in `logdump` through them, read
back the same.

