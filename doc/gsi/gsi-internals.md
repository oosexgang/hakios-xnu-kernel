# How the GSI works: the kernel as a Linux process

<!-- paths of the old layout -->

> Paths under `bsd/`, `boot/`, `iokit/Kernel/` and `makedefs/` are of the kernel's branch: this branch has no kernel sources.

A system image any arm64 Android phone can boot through DSU, with Darwin's iOS 27.2 user space, cannot bring a
kernel of its own: DSU replaces the system and vendor partitions, never the boot image, and the phone's Linux keeps
running. So XNU runs on that Linux, as User-mode Linux does on Linux: the same kernel this repository builds for the
phones, compiled as user code (Apple's own `xnu_libraries` mode, which its unit tests run XNU in), with the
machine below it replaced by the host: Linux threads for the processors, a memfd for the physical memory, a Linux
process per Darwin process, its page tables for the TLB, signals for the exceptions, host timers for the timer.

The phones' processors run Darwin's code natively. What the image needs of the processor is ARMv8.2: Cortex-A55/A75
and newer. ARMv8.0's (Cortex-A53, A72, A73: Redmi 9C, Galaxy M21) are on the way -- see [ARMv8.0](#armv80) below. The
image's code is made for a core without pointer authentication
(`tools/arm64/pacstrip.c`: RETAB is RET in it, PACIBSP is left, a NOP there); on one with it (ARMv8.3 and later:
Snapdragon 8 Gen 1, Dimensity 9000 and newer) Linux gives every process keys of its own, on, and the first return of a
function signed went to the signed address. So the stub turns a process's keys off before its first instruction
(`PR_PAC_SET_ENABLED_KEYS`, Linux 5.13 and later), and every PAC instruction gives its pointer back as it is. A phone of
such processors with an older Linux cannot run it.

## Where things are

| Where | What |
| --- | --- |
| `gsi/spike/` | The first look: a stub, a host, a guest; what a trap costs on a phone |
| `gsi/host/launcher.c` | `darwin-launcher`, the launcher: an Android executable that makes the memory, loads the kernel, its device tree and disks, and starts its processors |
| `gsi/host/{image,fault,tree,hosts}.c` | `darwin-launcher`'s parts: the kernel's Mach-O read and checked; a fault's report with its symbols; the device tree, made of `struct machine` (`machine.h`); the processes with the phone's devices, started and asked |
| `gsi/host/display.c` | The phone's panel through DRM, showing the machine's framebuffer, or a frame of the display's memory by a plane |
| `gsi/host/input.c` | The phone's touch screen and keys, found among Linux's input devices and taken from Android |
| `gsi/host/screen.c` | Lines of text on the panel: the debug boot log (`klog -s`), and why darwin-launcher cannot start |
| `gsi/host/clock.c` | The time of day: Linux's clock made right where no Android framework sets it, kept in `/metadata/darwin/clock` |
| `gsi/host/thermal.c` | The phone's heat, kept down as native Darwin keeps it, in place of the vendor's thermal daemon |
| `gsi/image/` | The image, the last layer of `gsi/build.sh` ([gsi.md](gsi.md)): `mkgsi.sh` makes the image from Google's; `darwin.rc`, `start.sh`, `darwin.cil`, `secilc.c`, `klog.c` go into it; `dsuput.c` installs it where gsid will not |
| `gsi/stub/stub.c` | `darwin-stub`, the stub every process of the system starts as (6 KB, freestanding) |
| `gsi/host/link.sh` | Links `kernel.gsi` from the kernel's library |
| `gsi/host/build.sh` | Builds `darwin-launcher`, `darwin-stub` and the devices' daemons with Android's NDK and SDK (`gsi/sdk.sh` finds them) |
| `gsi/config/MASTER.arm64.gsi` (`config/`) | The machine configuration GSI: arm64 without the machine's page tables (`nos_arm_pmap`), exception vectors, context switch and boot code (`nos_arm_asm`, `config_pmap_ppl`) |
| `gsi/pexpert/GSI.h` (`pexpert/pexpert/arm64/`) | The board: no monitor, 4 KB pages for the kernel (the processes have 16 KB, as on the phones) |
| `gsi/kernel/` (`osfmk/gsi/`) | What takes the machine's place: start (`gsi_start.c`), processors and interrupts (`gsi_cpu.c`, `gsi_smp.c`), threads and context switch (`gsi_thread.c`, `gsi_pcb.c`), the kernel's own faults and copyio (`gsi_mmu.c`, `gsi_copyio*.c`), the processes (`gsi_user.c`, `gsi_user.h`: the protocol shared with the stub), Linux's system calls (`gsi_gate.s`, `gsi_linux.h`), the framebuffer's frames (`gsi_console.c`) |
| `gsi/drivers/` (`bsd/dev/gsi/`) | The launcher's disks as `/dev/gsi_NAME` (`gsi_disk.c`); the touch screen and keys (`gsi_input.c`); the vibration motor's `/dev/darwin-haptic` (`gsi_haptic.c`); the Wi-Fi, `en0` and the station (`gsi_wifi.c`); the Bluetooth controller for bluetoothd (`gsi_bt.c`); the battery (`gsi_battery.c`) |
| `gsi/daemons/btd/Btd.java` | `darwin-btd`, the Bluetooth controller's host: Android's Bluetooth HAL, AIDL or HIDL, with HCI's packets carried to and from the kernel |
| `gsi/daemons/hapticd/hapticd.c` | `darwin-hapticd`, the vibration motor's host: Android's vibrator HAL, or what such a HAL drives |
| `gsi/daemons/wifid/` | `darwin-wifid` (`wifid.c`, `hal.c`, `station.c`, `country.c`), the Wi-Fi's host: the radio brought up through Android's Wi-Fi HAL, networks joined through a `wpa_supplicant` of the vendor's of its own |
| `makedefs/patches/0008-gsi.patch` | What the GSI changes in Apple's files of its own; its changes in the files of other topics are in those patches, each inside `#if DARWIN_GSI` or `__BUILDING_XNU_LIB_GSI__` |

## Building and running

```
gsi/build.sh kernel host        # into build/gsi/1-kernel and build/gsi/2-host
```

which is

```
MACHINE_CONFIG=GSI makedefs/build.sh RC_ProjectName=xnu_libraries XNU_LibAllFiles=1 XNU_LibFlavour=GSI
gsi/host/link.sh OUT
gsi/host/build.sh OUT
```

`makedefs/build.sh` makes the kernel as a static library (`$XNU_SRC/BUILD/obj/DEVELOPMENT_ARM64_GSI/libmach.development.gsi.a`),
`link.sh` links it into `kernel.gsi`, and `build.sh` puts `darwin-launcher`, `darwin-stub` and the daemons beside it. On the phone (root, from one
directory):

```
./darwin-launcher [-m MB] [-c CPUS] [-s STUB] [-r IMAGE] [-R IMAGE] [-d NAME=PATH]... [-D NAME=PATH]... [-F DRM | -F sf | -G] \
    [-I IDENTITY] [-n] [-g GPUD | -N] [-v HAPTICD | -V] [-w WIFID | -W] kernel.gsi [BOOT-ARG...]
```

| Option | What |
| --- | --- |
| `-m MB` | the machine's memory (a memfd; by default 45% of the phone's, between 1536 and 3072) |
| `-c CPUS` | its processors (by default the host's) |
| `-s STUB` | the stub (by default `darwin-stub` next to `darwin-launcher`) |
| `-r IMAGE` | the ramdisk, `md0` (copied into the memory, as a bootloader does; `rd=md0` is added) |
| `-R IMAGE` | a second one, `md1` |
| `-d NAME=PATH` | a disk read from PATH as `/dev/gsi_NAME` (`-D`: writable too) |
| `-F DRM` | the DRM device whose panel shows the display (`/dev/dri/card0` by default); `-F sf`: a layer of SurfaceFlinger's, whatever else there is (below) |
| `-G` | no panel: the framebuffer is the iPhone X's size (1125×2436) and nothing shows it |
| `-S` | no display's memory: every frame of the window server's is copied into the framebuffer (below) |
| `-I IDENTITY` | which iPhone Darwin runs as: a blob of `boot/loader/mkidentity.py --blob` (from the IPSW's device tree) |
| `-n` | leave the touch screen and keys to Android (with a panel they are taken by default) |
| `-g GPUD` / `-N` | the GPU's host (`darwin-gpud` next to `darwin-launcher` by default) / no GPU |
| `-v HAPTICD` / `-V` | the vibration motor's host (`darwin-hapticd` next to `darwin-launcher` by default) / no vibration |
| `-w WIFID` / `-W` | the Wi-Fi's host (`darwin-wifid` next to `darwin-launcher` by default) / no Wi-Fi |

iOS 27.2 with this repository's images (`flashboot.apfs` the ramdisk with stage0, `root26-ios.apfs` Darwin's
init and its files, the system image as a disk):

```
stop; stop vendor.qti.hardware.display.composer      # (Android lets go of the panel)
./darwin-launcher -m 2560 -c 4 -I iphone12-1.idnt -r flashboot.apfs -R root26-ios.apfs -d system=system27-metal.apfs kernel.gsi \
    debug=0xa -v root_apfs=gsi_system launchd_unsecure_cache=1
start vendor.qti.hardware.display.composer; start     # (Android back)
```

Without `-I` the device tree says only "Darwin,gsi", MobileGestalt finds no device and lsd and backboardd wait
for it forever: the lock screen never comes.

`root_apfs=DEV` names the system volume: init mounts it and makes it the root (`kern.darwin_switch_root`).
`launchd_unsecure_cache=1` has launchd's boot task `launchd_cache_loader` take the job cache without its
signature and AMFI, as on the phones (`darwin26-boot.md`).

The kernel's console is the launcher's standard output, a line at a time (`gsi_console.c`: a `write` for each
character was 4.9 % of darwin-launcher's cycles on redwood at rest after boot), and its input the launcher's standard input --
none when that is `/dev/null`, as for the GSI's `darwin-launcher`, which then has no serial keyboard to poll every 16 ms.
The run ends with the machine: `darwin-launcher` exits 0 when the
system powers off and `GSI_EXIT_RESET` (82) when it restarts. `SIGQUIT` prints where every thread of the kernel
is (its pc, lr and frames, symbolized offline from `kernel.gsi`) and the machine runs on: end a run with
`timeout -k 20 -s QUIT`.

## The address space

The launcher's process is the kernel's machine: the kernel's window, `0x10_0000_0000` .. `0x60_0000_0000`
(`VM_MIN_KERNEL_ADDRESS` .. `VM_MAX_KERNEL_ADDRESS`), holds the physical aperture (the memfd mapped whole), the
kernel's image (at `0x20_0000_4000`) and the kernel's virtual memory, whose faults the kernel answers itself
from its own pmap.

A process of the system is a Linux process of its own, and the kernel is not mapped into it:

| Virtual address | What |
| --- | --- |
| `0` .. `0xFC0000000` | the process's own (Darwin's `MACH_VM_MAX_ADDRESS`), its commpage at `0xFFFFFC000` |
| `0x7e_0000_0000` | the stub's code: the only code Linux's system calls are allowed from (seccomp, by the instruction's address) |
| `0x7e_1000_0000` | the process's page (`struct gsi_uproc`): the kernel's requests to it |
| `0x7e_2000_0000` + n × 16 KB | thread n's page (`struct gsi_uthread`): its registers, its state, the fills |
| `0x7e_4000_0000` + n × 64 KB | thread n's stack for the signals |

The shared pages are pages of the machine's memory (16 KB, at 16 KB in the memfd), mapped by the stub; the
futexes on them are shared ones.

## Processes and threads

- An XNU thread is a Linux thread of the launcher, made with a bare `clone`. A processor of XNU is a slot one
  thread at a time holds; a context switch hands the slot to the next thread's Linux thread (a futex) and sleeps.
- A Darwin process is a stub (`gsi_spawn`: `clone(CLONE_VM | CLONE_VFORK)` and `execve`), given the place of
  its page in the memfd. It maps the page, sets up its signal handlers and seccomp filter, and becomes the
  process's service thread: it does what the kernel asks of the process (`GSI_R_THREAD`: start a thread;
  `GSI_R_FLUSH`: unmap; `GSI_R_EXIT`). It ends when the launcher does: it looks at its parent at least once a second (not
  `PR_SET_PDEATHSIG`, which follows the launcher's thread that made it, and a thread of the kernel ends before
  the processes it started do).
- A Darwin thread has two halves: its XNU thread, in the launcher, which runs the kernel's part, and a Linux
  thread in the process, which runs the user's. Going to user space (`arm64_thread_exception_return`) takes the
  ASTs as `locore`'s `return_to_user` does, puts the saved state in the thread's page, sets it `RESUME` and
  waits for it to come back.
- The halves wait for each other awake for a while before they sleep on the futex (`gsi_spin_change()`): a system
  call's round trip is 3-5 µs so, 25-35 µs through the futex. Each wait is fitted to the thread. The kernel's, for
  the next trap, is `gsi_kspin` (20 µs) after a run of the thread's code it would have caught, half as long after one
  it would not have, none below an eighth: the stub writes the counter at each trap (`trap_at`), so the kernel knows
  how long the code ran even when it slept (boot-arg `gsi_kspin_adapt=0`: always `gsi_kspin`). The stub's, for the
  answer, is `gsi_spin` (50 µs), unless the thread's XNU half went off its processor in the trap (blocked, or
  preempted: `gsi_user_off_cpu()` from `machine_switch_cpu_data()`) and its last such wait was longer than
  `gsi_spin`: then the kernel sets the state `BLOCKED` and the stub sleeps at once. On redwood, idle, 13,000 a minute
  went off their processor and fewer than 1% were answered within `gsi_spin`; as the home screen was paged, about half
  were, which is why the last wait decides (3-4% of those told to sleep were then answered within `gsi_spin`). A
  request to the stub's service thread (a flush, the flushes put off, a thread's start) holds its own lock (`req`),
  not the process's: the process's threads trap and resume while the stub does it. Held throughout, the process's
  lock had them spin for the stub's answer: 9-20% of the launcher's time with the phone idle, 1-2% since.
  Against the kernel before these, idle on the lock screen: 21-25% of a core in all (the launcher 10-12%) became 19%
  (9.4%), `umbench`'s pipe round trip 44-89 µs became 37-46, and paging the home screen stayed at 56 frames a
  second.
- In the process every trap is a signal: `svc` a `SIGSYS` from the seccomp filter, a fault `SIGSEGV` or
  `SIGBUS`, `brk` `SIGTRAP`, and `SIGILL`, `SIGFPE`. The stub's handler saves the registers (Linux's signal
  frame: general registers, FPSIMD, the ESR) into the thread's page, sets it `TRAP`, and waits. The kernel half
  makes the exception's syndrome (`svc #0x80` with `ESR_EC_SVC_64`, a fault's from the host's or as the
  processor would report it) and calls `sleh_synchronous`, as the exception vectors do.
- An interrupt for a processor whose thread is in user space (a timer, another processor's IPI) is signal 42,
  `GSI_SIG_KICK`, to the user half: it traps, and the kernel takes the interrupt then.
- A system call without a signal (`gsi_user.h`'s `GSI_SVC_*`; boot-arg `gsi_svc=0` turns it off). Linux's
  delivery of `SIGSYS` and its `rt_sigreturn` cost tens of microseconds on some phones' kernels: on the Galaxy
  M21's (software PAN, Samsung's hypervisor), a round trip of a signal is 61 µs on a big core and 85 on a little
  one, where `getppid` is 0.7 and 1.0. So the handler tells the kernel where each `svc #0x80` it took was (the
  learn ring the timer's reads use), and the kernel puts a branch in its place, in the shared cache's page, to a
  trampoline of its own in one of the region's holes (`gsi_lse.c`). The trampoline moves sp below the red zone,
  keeps `x16` and `x17` there and goes to the stub's `svc_entry`, which finds the thread by `TPIDR_EL0`'s bits
  32-47 (the slot and a mark, set at every return to the process's code: the shared cache's 58 reads of the
  register take bits 0-31 or bit 48, and its writes keep the rest), writes the registers to the thread's page as
  the handler would, and waits for the kernel on the slot's signal stack. Back by the trampoline, if pc and sp
  are where the `svc` left them: the kernel's `x16` and `x17` where the trampoline takes them, the rest loaded by
  the stub. Otherwise -- a signal of Darwin's, `sigreturn`, a call restarted -- by a frame: signal 43,
  `GSI_SIG_FINISH`, whose handler loads the registers. A kick that comes on the way is the trap's if it came before
  the kernel answered, else the thread goes back by a kick's trap; from the point the thread is to go back on, the
  handler ends the way back from the thread's page. A process's statistics (`gsi_trapstat`) count these calls apart.
- Darwin's thread pointer: `x18` is the platform's register, so the kernel sets `x18` to the thread's TSD
  base (`cthread_self`) and `TPIDR_EL0` to the processor's number on every return to user space; Linux keeps
  `TPIDRRO_EL0` for itself. Code pages are changed in memory before the process runs them: each
  `mrs Xt, TPIDRRO_EL0` becomes `mov Xt, x18` (once; `gsi_user_patch_text`). A page is read through once
  for a content (`gsi_text`: a word each 4 KB of RAM, its low bit set once read through, the rest a count every
  change of the page's mappings that may bring new content raises); a fill of a page read through already
  costs nothing more. Before (boot-arg `gsi_text_once=0`), every fill of code read its page through: a fifth
  of the kernel's own time on the phone while the home screen was paged.

## Memory: the process's page tables as its TLB

The process's pmap is XNU's own; its Linux page tables are only what is cached of it.

- A fault on an address the pmap allows is a miss of the TLB: the stub maps the page of the memfd at that address
  with the pmap's protections before it returns from the signal (a fill), and the access is made again. Nothing
  of the VM runs. A fault the pmap does not allow goes to `sleh_synchronous` and `vm_fault`.
- A TLB flush (`flush_mmu_tlb_region_asid_async`, `flush_mmu_tlb_full_asid_async`) is an unmap, done by the
  process's service thread before the flush returns. A flush of a nested pmap (the shared cache's region) or of
  the commpage is one of every process -- of every process that may have filled some of it: each keeps a bit a
  64 KB of the shared region (`nested`), set by its fault before the fault reads the tables, and a process
  whose bits the flush's range has none of is not asked (boot-arg `gsi_nested_all=1`: every process is). With
  the pageout daemon taking pages of the dyld cache, the flushes had cost 2 to 5 of the phone's processors.
- Flushes a processor needs and gsi does not: `arm_clear_fast_fault` only gives access (the access flag, the
  write a mapping was kept from), and a process that still has the page without it faults and gets a fill from
  the tables (boot-arg `gsi_cff_flush=1`: flushed as on a processor). Clearing the referenced and modified bits
  of a range (`pmap_clear_refmod_range_options`, malloc's `MADV_FREE_REUSABLE`) is one flush of the range,
  not one a page, as with ranged TLBI (boot-arg `gsi_refmod_range=0`: a page at a time).
- With boot-arg `gsi_trapstat`, the report also has the VM's page counts and where the flushes came from: the
  ten call sites that took the most time, their counts and how many were of a nested pmap.
- A fill and a flush can cross: the fill made while a flush was under way is undone and the access made again
  (`flush_begin`, `flush_end`, `fill_seq`).
- A cache maintenance instruction (`dc cvau`, `ic ivau`) faults with WnR and CM set: it is a read, as
  `sleh_synchronous` takes it.
- A fetch is allowed as the processor allows it, by UXN alone (`gsi_desc_allows()`): pmap's execute-only page
  (`vm_protect(VM_PROT_EXECUTE)`, `AP_RONA` without UXN) runs, mapped readable as well, since the stub reads the
  instruction of a trap there (`stub_peek32()`). JavaScriptCore makes one where the processor has no fast JIT
  permissions -- the thunk that writes its JIT code through the region's writable alias (WebKit's
  `initializeSeparatedWXHeaps()`) -- and until it ran, every process with a JIT (WebContent, anything signed
  `dynamic-codesigning`) faulted on it forever at its first compilation, millions of faults a second the VM found
  answered. The kernel reads an instruction it does for the process (`osfmk/arm64/a64emu.c`: the thunk's
  RETAB on a processor without pointer authentication) and the crash report's as fetched as well
  (`darwin_a64emu_fetch()`), not by `copyin()`, which an execute-only page refuses.
  `userland/userland/src/jit_test.c` (signed for the JIT) goes through the separated heap step by step and then
  JavaScriptCore's JIT; on redwood both are right, where before the fix it never ended. The JIT's code is the
  processor's own except what it lacks. Pointer authentication's instructions -- in every call through a signed
  pointer and every return -- were a trap to the kernel each: fib(27) took 0.8 s under the JIT against 27 ms in the
  interpreter. One done there is now rewritten in place as pacstrip has the shared cache's (RETAB RET, BRAA BR,
  BLRAA BLR, PAC and AUT NOP, PACGA EOR: `jit_patch()` in `a64emu.c`), only in the region JavaScriptCore tags as its
  JIT's, only where the word is still the one done (a compare-and-swap), the caches cleaned and invalidated over it;
  it traps once. On redwood fib(27) then took 25 to 35 ms warm (the interpreter 30 to 76), a loop of whole numbers
  45 to 66 ms (280 to 330). Boot-arg `a64emu_jit=0`: left as traps. FJCVTZS, which no one word does, still traps
  each time, in the stub: a loop of ToInt32 of doubles 11 s under the JIT against 0.8 s in the interpreter.
- A flush for a process none of whose threads is running user code just now (`running`, counted between a
  thread's resume and its trap) is not sent: it is kept in the process (`pending`, ranges merged; when they are
  more than a request holds, the two nearest become one) and sent as one `GSI_R_FLUSH` before the next resume.
  The pmap's flush is then a store, not a round trip through a process that may be asleep: with a spinlock held
  (`pmap_disconnect` of a shared-cache page under `cpm_allocate`) waiting for every process's service thread
  panicked with a spinlock timeout. A process with no threads at all forgets its mappings (`stale`) and unmaps
  everything when it gets one.
- A fill that keeps faulting (10000 times at the same pc and address) is reported on the console with the
  thread's process: a loop the kernel answers forever would otherwise look like a busy, healthy process.
- The kernel's own mappings are host mappings, made as the pmap writes each descriptor (`gsi_kernel_pte()`): a page
  of a kernel mapping is a host `mmap()` to make and another to take away, made with the kernel pmap's lock held,
  which every other mapping of the kernel's waits for meanwhile. The system volume's page-in
  (`bsd/miscfs/apfs/apfs_vnops.c`) writes the pages where the physical aperture has them, not through a mapping of the
  UPL. On redwood at idle the mapping had been 45 % of the page-in's samples in darwin-launcher (4.9 % of all of darwin-launcher's); the
  time a page-in takes by the volume's own counts (`kern.apfs_stats`) went from 8.7 and 9.9 µs a KB to 5.6 and
  6.8 (two windows of 120 s on each kernel), and 400 of the volume's files (309 MB) read through mappings hash
  the same on both.

## Time

The processes read the counter themselves (`mrs CNTVCT_EL0`, as the phones' Darwin does through the commpage),
and the host's counter does not run at 24 MHz, the rate iOS assumes on every phone (`timebase-24mhz`). Their
reads of `CNTVCT`, `CNTPCT` and `CNTFRQ` are changed with the `mrs TPIDRRO` ones into `udf #0xC0xx` (xx: the
register and the instruction's destination); the stub answers them in its `SIGILL` handler, from the host's counter
scaled by `darwin_tb_num / darwin_tb_den` (24 MHz over the host's), without a trip to the kernel.

## The display

The framebuffer is memory of the machine: pages of the memfd right after its RAM, then a page `struct gsi_display`
(`gsi_boot.h`: `seq`, the frames drawn, a futex; the size and stride). `boot_args` `Video` points at it, as a
phone's loader leaves it, and `MiniIOMobileFramebuffer` scales the iPhone's display (828×1792 for an iPhone 11)
into it and counts a frame (`gsi_display_frame()`) each time it shows one. CoreAnimation renders on the GPU
(below), or on the processors where there is none (its software renderer).

On a panel taller for its width than the iPhone's screen, what is drawn is a canvas of the iPhone's width and the
panel's shape: 828×1840 on 1080×2400, 414×920 points, scaled onto the panel the same both ways (boot-arg `fbcanvas=0`:
none, the display stretched up and down, 2.7 % on that panel). The display reported stays the iPhone's 828×1792 at
326 pixels an inch, which MobileGestalt knows as a screen of its class, and CoreAnimation places its layers in it; the
canvas goes to IOMobileFramebuffer.framework as `canvas-width` and `canvas-height`. SpringBoard tells its screen types
apart by the size in points, and takes 414×920 for the iPhone 11's type (`userland/components/screen/inject_screen.c`): its
notch is then the exclusion area applications get, and the status bar its iPhone 11 layout.

The launcher shows it on the phone's panel through DRM, as recovery's minui does: the master, the first connected
connector (a built-in one first: DSI, eDP), its preferred mode, a dumb buffer, `SETCRTC`. A thread of its own
waits on `seq` and copies each frame into the dumb buffer. Android's composer must not hold the panel: stop it
first (above). redwood: DSI connector 54, CRTC 112, 1080×2400 at 120 Hz. The mode's refresh goes into `gsi_display`'s
`hz`, and `MiniIOMobileFramebuffer` tells the window server that rate (`gsi_display_hz()`; boot-arg `fb_hz=N` still
first): with the 60 Hz it said before, CoreAnimation drew at most 60 frames a second on the 120 Hz panel.

Where the phone has no DRM device -- Samsung's Exynos phones, whose display controller (DECON) is an fbdev device only
the vendor's composer drives -- the picture goes the way Android's own does: a layer of SurfaceFlinger's above all others,
which the vendor's composer puts on the panel, whatever drives it (`display.c`'s `sf_open()`, `gsi/daemons/sfshow/`).
`darwin-sfshow`, a dex and a JNI library that the launcher runs with `app_process` as the graphics user (SurfaceFlinger
lets that user make a layer at the top and switch the display on without asking system_server's permission service,
which is not there), takes the built-in display's token (`SurfaceControl`'s, `DisplayControl`'s of `services.jar` from
Android 14 on), switches the display on, makes a layer the size of its active mode, and gives its `Surface` to its
native side, which tells the launcher the size over their socket. The launcher draws each frame into one of two buffers
of memory it shares with `darwin-sfshow` (RGBA: red and blue swapped as it copies), which copies it into the layer's next
buffer and posts it. SurfaceFlinger and the composer keep running; zygote does not (there is no framework, as in the
GSI), and the boot animation is stopped. Samsung's SurfaceFlinger asks servicemanager for system_server's
`CustomFrequencyManagerService` (its game performance hints) on its main thread every few seconds, waiting 5 s each time
for it and compositing nothing meanwhile: the layer's first buffer was never given back. `darwin-sfshow` puts a stand-in
for it in servicemanager, which answers every call with nothing, when the framework is not running. In the GSI
SurfaceFlinger is in the image, disabled: darwin-launcher starts it for this. `darwin-launcher -F sf` takes the layer whatever else there is.
The fbdev framebuffer is driven only where there is neither, and never an Exynos's DECON (`exynos-decon`, `s3c-fb`):
its composer gives it windows of the composer's own buffers, which it goes on fetching until told otherwise; once the
composer is stopped and has freed them, the next fetch is a fault of the display's System MMU, and Linux panics
("Unrecoverable System MMU Fault": the Galaxy M21's console in pstore, darwin-launcher the last task). On the M21 (1080×2340 at
60 Hz) the layer shows from the boot's first frame; each frame `darwin-sfshow` waits 2.9 ms for a buffer of the
layer's, copies for 8.4 to 8.8 ms (10 MB) and posts for 3.3 ms, averaged over its first thousands of frames, besides
the launcher's own copy into the shared buffer.

The window server's frames are not copied, where the GPU is kgsl's: they are shown as they are, as a phone of Darwin's
own shows them (`fb_scanout`). The launcher takes memory of Android's display for them, the display's memory (a dma-buf
of ION's system heap, not cached: room for four frames of the panel's size, 40 MB on redwood), every process's
`GSI_FD_SCANOUT` and the machine's at `GSI_SCANOUT_PHYS` (36 GB; `gsi_mmu.c`, `gsi_user.c`: the stub maps its pages from
that descriptor). `darwin-gpud` gives it to kgsl for good (`KGSL_USER_MEM_TYPE_DMABUF`: kgsl takes a dma-buf only where
it likes, not at an address of the kernel's -- `gsi_gpu_kgsl_page`'s `scanout_gpu` says where), and the kernel's buffers of
it are at that address (`darwin_gpu_fixed()`). `MiniIOSurfaceSetScanout()` lays the window server's frames out there;
a swap whose one layer is such a frame over the whole display (`scanoutOf()`) is not drawn into the framebuffer at
all -- the kernel says where it is (`gsi_display_scanout()`: `gsi_display`'s `scan_*`, then `seq`), and the launcher has
the panel's plane fetch it, stretched to the panel by the plane's scaler (an atomic commit: `SRC_*` the frame,
`CRTC_*` the panel), and says when its flip is done (`taken`). Until the next frame has taken its place the surface
stays held (`shownReading`): no GPU work draws into it while the plane may fetch it. Any other frame -- several layers,
a video, a picture of the processor's -- is drawn into the framebuffer and copied as before. The launcher tries the
stretch once as it starts; where the plane would not show a frame after all it stretches that one itself and tells the
kernel (`scan_refused`), which copies them all from then on. `darwin-launcher -S`, or boot-arg `fb_scanout=0`: every frame copied.
redwood, the same image and kernel, three boots of each taken in turn (150 s after the lock screen is swiped away, the
Control Center opened and closed six times, then the home screen's pages four times; frames a second while moving):
shown as they are 60.8, 59.6, 52.8 in the Control Center and 78.6, 91.2, 83.1 on the pages; copied 46.2, 44.1, 47.0 and
61.3, 61.8, 63.5. (One more boot shown as they are, the first after a boot of the kernel's log on its console, gave
27.7 and 32.2, all its frames shown as they are; why, not found.) The driver's part of a frame: 1.6 ms, most of it
waiting for the flip before, where the copy took some 3.6.

Where the GPU is kgsl's (Arcturus Engine) and the picture a layer of SurfaceFlinger's, the display's memory is not
ION's but one buffer of Android's, and a frame is shown as a part of it: nothing is copied, as with DRM's plane.
`darwin-sfshow` makes it when the launcher asks (`display_memory_sf()`, `sfshow.h`'s `struct sfshow_scan`): BGRA
(HAL format 5, the window server's frames as they are), linear, for the GPU and the processors, rows at least the
panel's width (1088 pixels on redwood), as many as four frames and room to spare need (11204 rows, 46.5 MB); it sends
it back (`AHardwareBuffer_sendHandleToUnixSocket`), the launcher takes its first descriptor -- its memory, a dma-buf --
as `GSI_FD_SCANOUT`, and gpud imports it into kgsl as it does ION's. The kernel lays its four pieces on the buffer's
rows (`gsi_display`'s `scan_row`: each frame's first pixel at a row's start, `MiniIOSurfaceSetScanout()`) and gives
the window server's frames of the display's size the buffer's rows as theirs. A frame is said as for DRM (offset,
size, stride); `darwin-sfshow` gives its child layer the buffer with the frame's rectangle as the crop, stretched to the
layer, and says it shown once SurfaceFlinger has presented it (`shown_complete()`: the transaction's present fence, 15
to 16 ms after it on redwood, 21 at the most) -- only then does the kernel let the window server draw into the frame
before. Said as soon as the frame was handed over, as a GPU frame of OpenGL ES's is (below), elements of redwood's lock
screen flickered while it stood still, the window server drawing into what SurfaceFlinger could still be composing;
darwin-launcher's hashes of each frame's rows, taken as it is handed over, as it is presented and as the next is, found none
changed in 960 frames of swipes on the lock screen since (789 of them unlike the frame before: the hash sees a change). SurfaceFlinger composes the layer by its GPU (`dumpsys SurfaceFlinger`:
`CLIENT`): `darwin-sfshow` sends its "disable HW overlays" (debug transaction 1008) once the buffer is made. Handed to
the composer as an overlay (`DEVICE`), the buffer -- 11204 rows -- was taller than a framebuffer of redwood's display
controller may be: every frame the composer failed ("CreateFbId failed ... height 11204 ... error 22") and the panel
stayed black, lit. SurfaceFlinger's composition is then GPU work of its own every frame, at a higher priority than
gpud's context, and kgsl (preemption on, with skipsaverestore) switches to it at the end of a tile of the window
server's tiled passes; coming back, the registers outside the command processor's context banks are not kept. Arcturus
Engine's binned passes took each tile's visibility streams by offsets from the VSC's registers: on redwood, while a
finger dragged slowly on the lock screen, the command processor read them at 0 (read faults at 0x0 to 0x48), kgsl
skipped the command and gave the context up after three faults, and frames came without the clock, the date and the
buttons -- 43 and 52 faults in two 15-second drags, 23 such frames among 331, none with kgsl's preemption off. The
plug-in now sets a preamble the command processor runs on coming back (`CP_SET_AMBLE`, `render::binPreamble` in
arcturus: the static registers outside the banks, `RB_CCU_CNTL`, the bins' `VSC_STATE`), gives each tile its
streams by address, and clears the preamble after the pass: three drags, 116 to 511 preemptions each, without a fault,
and none of 293 frames without the clock, the date and the buttons; the same image booted with `metal_bin_preamble=0`
(the plug-in as before): 2 and 61 faults, 13 contexts given up. That count looked at whole layers; looked at block by
block, frames of the unlocking swipe still came with parts missing -- the icons, the dock, the wallpaper, the glass of
the buttons --, in each of eight recordings, with the passes tiled or all in sysmem (`metal_gmem=0`): skipsaverestore
leaves out more than the preamble sets, and for a pass in sysmem nothing says what. gpud turns kgsl's skipsaverestore
off while it drives the GPU (gsi/gpud/kgsl.cpp: given back when gpud ends after darwin-launcher; after init's `stop darwin`,
which kills both, only at the phone's next start), and kgsl saves and restores the whole state at a switch: none in
eight recordings, the unlock's frames as fast (60 and 64 a second against 56 and 60 in the same boot). The figures that follow were taken that way, of frames handed over, not shown: redwood with Arcturus
Engine drawing, the lock screen at 114 to 117 frames a second, 23 to 38 us of the driver's a frame, 3 ms waiting for
the GPU. The comparison with DRM's plane that follows was made with a small image that had no Arcturus plug-in (the
window server drew on the processors into the same memory, both ways alike); the lock screen at 103 to 119 frames a
second on its 120 Hz panel, 17 us of the driver's a frame; four swipes between the home
screen's pages, three runs each way on one boot each: 64.4, 59.6 and 65.8 frames a second against DRM's 57.1, 54.8 and
60.4 (frames over 34 ms 59, 85, 58 against 84, 88, 71) -- no loss; one boot a way is too few to call it a gain. (Each
run began with a swipe up: in the first the lock screen's unlocking, smooth at 78 to 99 frames a second, in the others
the same swipe on the home screen at 12 to 23. Counted in, they made the first run look faster than the others, which
was not the case.) The GSI starts darwin-launcher with `-F auto`: this
layer first, DRM only where there is none (`$LOG/display-drm`: DRM first). Two of the launcher's own: a descriptor that
came by SCM_RIGHTS onto the number it was to have kept its close-on-exec (`fd_to()` now clears it) and gpud never had
it; the cameras' memfd at a low number was the GPU's region's place, taken over and then closed as the cameras'.

Where the GPU is reims-vgpu's and the picture a layer of SurfaceFlinger's, the display's memory is the same buffer of
Android's, and `MiniIOMobileFramebuffer` lays the window server's frames out in it as for kgsl's (`flipStart()`:
`gsi_gpu_kind()` is reims-vgpu's and `gsi_display_memory()` has the buffer). reims-vgpu's GPU does not draw there: it
draws into a block of memory of its own, and at the completion of a command buffer that wrote a frame the guest's
bundle copies the frame back into the IOSurface's pages -- which are now the display's memory, given to the layer as a
crop, as for kgsl's. That is one copy a frame where there were four: the bundle's into ordinary pages, the processors'
composition of them into the framebuffer, the launcher's copy into the memory it shares with `darwin-sfshow`, and
`darwin-sfshow`'s into the layer's buffer. The launcher gives the display's memory back only where there is no GPU or
it is OpenGL ES's, whose frames are buffers of their own. redwood with `$LOG/noarcturus` (reims-vgpu over the vendor's
Vulkan), eight swipes between the home screen's pages 240 s after the start: every frame copied, 21.7 frames a second
while moving (the mean of 33 five-second lines), 8.2 ms of the driver's a frame, `darwin-launcher` 106 % of a processor; shown as
parts of the buffer, 32.1 and 30.3 in two boots (20 lines each), 0.7 to 1.5 ms, 65 to 68 %. `darwin-gpud` stays at 84
to 88 %; backboardd, whose bundle makes the copy that is left, went from 51 to 60 and 61 % with the frames it made.
redwood's graphics allocator maps the buffer uncached for the processors, so the bundle's writes are in memory when
SurfaceFlinger's GPU reads them; where an allocator maps it cached they would have to be written out of the caches for
it, which nothing here does yet -- not met on a phone so far.

Where the GPU is the phone's OpenGL ES ([OpenGL ES](#opengl-es)) and the picture a layer of SurfaceFlinger's, the
window server's frames are not copied either: the GPU draws them into buffers of Android's, and the layer is given
those buffers as they are. `darwin-sfshow` has a second socket, from `darwin-gpud` (`SFSHOW_GPU_FD`, the launcher's
socket pair): gpud sends it each such buffer (`AHardwareBuffer_sendHandleToUnixSocket`) as it makes it, with the
IOSurface's number, and after each batch of drawing a fence of the GPU's (`EGL_ANDROID_native_fence_sync`). The
launcher says `gpu_show` in `gsi_display`; `MiniIOMobileFramebuffer` then takes a swap whose one layer is a whole frame
the GPU holds (`MiniIOSurface`'s `gpuHeld`) as it takes one in the display's memory, and tells the launcher its number
(`gsi_display_gpu()`: `scan_gpu`, then `seq`). The launcher passes it on (`SFSHOW_GPU_FRAME` | the number), and
`darwin-sfshow` gives the buffer, with the last fence as its acquire fence, to a child layer of its own over the
other (`ASurfaceControl`, `ASurfaceTransaction_setBuffer`), stretched to the layer. A frame is said shown -- and the
window server may draw into the one before it -- once SurfaceFlinger has shown the frame before it: the window
server's frames go round three buffers, and the one it draws into next has been off the panel since. Any other frame
(several layers, a picture of the processors') is drawn into the framebuffer and copied, and hides the GPU's layer.

## The panel's light

The kernel's backlight driver (`bsd/dev/board/video/backlight.c`: `hw.backlight.*`, the slider, automatic brightness, the cap
when hot, the fades, the display off) has a backend of its own under the GSI, `host`, chosen wherever the launcher
shows the display on a panel (`backlight=0` turns it off): each level goes through the driver's curve to a share of
the panel's range, linear, 1 to 1000 (10 at level 0: dim, not dark; 0 dark, the display off), which the kernel writes
into `gsi_display`'s `backlight` and `backlight_seq` and wakes the display thread's futex
(`gsi_display_backlight()`). The launcher puts it on the panel: where the picture is a layer of SurfaceFlinger's,
through SurfaceFlinger's brightness (`darwin-sfshow`'s `SFSHOW_BRIGHTNESS`, `SurfaceControl.setDisplayBrightness`:
the composer then sets the panel, as for Android's own slider; -1 off), else every backlight's sysfs. Darwin's side is
`userland/components/brightness/inject_brightness.c`, which hands the slider of Control Center and Settings to
`hw.backlight.level`: iOS 27's Control Center first asks CoreBrightness `CBBrightnessControlAvailable` -- unanswered, the
slider sent nothing -- and sets `DisplayBrightness` as a dictionary (`Brightness`, `Commit`, `CommitType`), not as the
number iOS 16.5 set. redwood, Control Center's slider: the panel at 82, 3923 and 70 of 4095 as it was moved; the side
button: 0, and back to 70.

The automatic brightness follows Android's ambient light sensor, and Darwin has the phone's other sensors too -- the
accelerometer, the gyroscope, the magnetometer, the proximity, the step counter and the pick-up gesture -- as it has
them from a phone's own sensor hub. `darwin-launcher` starts `darwin-sensord` (`-x` its dex, found as gnssd's; `-X` none) with
`app_process` and a socket (`gsi/kernel/gsi_sensors.h`); the kernel (`gsi/drivers/gsi_sensors.c`, `/gsi-sensors`) reads it
with a thread call -- every 10 ms while the accelerometer, gyroscope or magnetometer streams, so that each sample keeps
its own time, every 250 ms otherwise -- and hands each sample to the sensor hub's driver as its own would be
(`bsd/dev/board/sensors/ssc.c`'s `darwin_motion_input()`: `kern.darwin.motion`, `kern.darwin.motion_ring`, the light to the
backlight's automatic curve). Darwin's side is the one of a phone of Darwin's own: backboardd's HID services for
CoreMotion, the orientation, the compass, the light and the proximity (`userland/userland/src/inject.c`, boot-arg
`sensors=1`, which `start.sh` gives; under the GSI no hub of the kernel's is looked for), locationd's steps. Which
sensors stream is Darwin's say (`kern.darwin.sensors_wanted`), passed on to `darwin-sensord` when it changes; the light
streams while the display is lit (`hw.backlight.power`), and so does the accelerometer when backboardd says
`DARWIN_MOTION_LIT_ONLY` -- it does while no client takes the accelerometer's own samples, nor a raise or a pick-up
waits for which way up the phone is. backboardd waits for the sensors in `kern.darwin.motion_wait` (the ring once a
sensor has a sample it has not seen, or a second on), where it had looked at `kern.darwin.motion_ring` fifty times a
second: with the display dark, backboardd's traps into the kernel (`gsi_trapstat=`) went from about 290 a second to 37,
and the Sensors HAL and `darwin-sensord` stream only the step counter and the pick-up gesture. Lit again, the
accelerometer's first sample came 0.42 s after the display. Android's sensor service is system_server's, which the GSI
does not run; `darwin-sensord` does with the Sensors HAL what it does, whichever the vendor has: AIDL's
`android.hardware.sensors.ISensors/default` (Android 13's vendors on: `activate` 1, `batch` 2, `getSensorsList` 5,
`initialize` 6), else HIDL 2.x's (Android 10 to 12: `getSensorsList` 1, `activate` 3, `initialize` 4, `batch` 5; 2.1's
serve 2.0's), else HIDL 1.0's (Android 8 and 9: `poll` 4 in place of `initialize`, called over and over by a thread of
its own). AIDL's and HIDL 2.x's events come through a fast message queue the client makes: shared memory (ashmem) with a
read pointer, a write pointer, the data and an event flag word, handed over as AIDL's
`android.hardware.common.fmq.MQDescriptor` (its grantors and a `NativeHandle` of the memory's descriptor) or HIDL's
`MQDescriptorSync` (the grantors' vector and a native handle, written with the framework's hidden `HwBlob`). An event is
the time, the sensor's handle and type, then the payload: AIDL's from 24, 96 bytes in all (the NDK's layout of its
union: the HAL refused a queue of another size), HIDL's from 16, 80 in all. `darwin-sensord` reads what was written and
moves the read pointer on. Of each kind the first sensor that does not wake the phone; the accelerometer, gyroscope and
magnetometer at 50 a second, the others when they change; the proximity near below 5 cm and its range. `darwin.cil` lets
`hal_sensors_server` use its descriptors and call it. redwood (AIDL): all seven found (BMI3x0, AK0991x, STK3A5x, the
proximity, the pedometer, the pick-up); in 6 s the accelerometer 295 samples, the gyroscope 309, the magnetometer 295;
backboardd's services made, the device "face up (acceleration -0.02 -0.02 -1.02 g)", the proximity far; the automatic
brightness led the panel from 333 to 14 of 1000 at 10 lux. The HIDL halves had no phone to run on (redwood's HAL is AIDL
only): HIDL's GNSS parcels went through the same `HwParcel`, its queue descriptor not.

What system_server's SensorService serves the vendor's own processes, `darwin-sensord` serves too: Android's sensor
manager, `android.frameworks.sensorservice@1.0::ISensorManager/default`, registered with hwservicemanager -- the HAL's
list of sensors (54 on redwood), the default sensor of a type, event queues whose sensors are on beside Darwin's (at
the shortest period and batching latency either asks for; Darwin's samples stay at their 50 a second) and whose events
go to their callbacks (`IEventQueueCallback.onEvent`, one way). Unserved, each vendor process that looks for it waits:
libhidl asks hwservicemanager again every second, hwservicemanager asks init to start it (`ctl.interface_start`), and
init said "Could not find 'android.frameworks.sensorservice@1.0::ISensorManager/default'" into the kernel's log twice a
second for as long as the phone ran -- 4811 times in one run. Served, it is asked for 9 times as the phone boots and
then no more; on redwood a vendor process turns on Qualcomm's collision detector (a sensor of its own type, 33171115,
reporting in its special way, not at a rate). `darwin.cil` lets any domain call this one: which may find the service is
the vendor's policy's to say. The events of a sensor that wakes the phone are told handled to the HAL through the wake
locks' queue, as SensorService tells them. Xiaomi's multihal (redwood's HAL) died (SIGSEGV in
`HalProxy::initializeCommon`) when it was initialized a second time, by the `darwin-sensord` of a darwin-launcher started again --
37 of the 50 tombstones the phone kept from two days of tests; init starts it again at once, and `darwin-sensord`
gives the new one its queues, as it does with a HAL that dies while it runs: the sensors that were on, on again (the HAL
killed by hand: "the Sensors HAL is back: 5 of the 5 sensors on again", the accelerometer's 50 samples a second
going on). The three daemons in Java keep the `ParcelFileDescriptor` of darwin-launcher's socket for as long as they run: one no
longer referenced closes the descriptor when the collector finalizes it, and `darwin-sensord`, once the events it
passed on had the collector running, ended minutes into a run on a write that failed (EBADF).

The flashlight is Android's camera server's torch, set by `darwin-sensord` too: through the framework's own
`android.hardware.ICameraService` (`setTorchMode`, its arguments filled by their types, as they differ between Android's
versions -- the camera, on or off, a token, an `AttributionSourceState` of this process with its arrays empty, which the
camera server wants not null, 0; any other parcelable a newer Android added -- Android 17's `CameraCompatibilityInfo`
-- as made by default), on the camera whose characteristics say it has a flash (`getCameraCharacteristics`, filled the
same way, the target SDK its first number). Where the camera has strength levels -- Android 15's
`FLASH_TORCH_STRENGTH_MAX_LEVEL` or 13's `FLASH_INFO_STRENGTH_MAXIMUM_LEVEL` above 1 -- at a level
(`turnOnTorchWithStrengthLevel`: Darwin's 0 to 1000 to the camera's 1 to its maximum). Where it has none -- a HIDL
camera provider has none to give, whatever the LED can: redwood's (both keys 1; the camera server refuses levels to it,
"HIDL does not support turning on torch with variable strength") -- the level is set on the LED Linux has the torch as
(`/sys/class/leds/<...torch...>`, Qualcomm's `led:torch_N`): the camera server switches the torch on, each torch LED it
lit is then set to the level as a share of the current it lit it at, Android's own, at least 1 -- never more, as a
phone of Darwin's own keeps it (`bsd/dev/board/video/torch.c`) -- and that current is given back once the camera server has
switched it off (Qualcomm's driver takes a torch LED's new current at once while it is lit, and only sets its target
while it is not: the switch lights it). Else on or off. redwood, Control Center's flashlight levels: 125, 106, 63 and
31 mA of Android's 125 for Darwin's 1000, 850, 500 and 250, then off and 125 given back. Where it is there, the kernel makes `/dev/darwin-torch` as
`bsd/dev/board/video/torch.c` does on a phone of its own (a level, 0 to 1000) and passes each level on (`GSI_SENSOR_TORCH`), and the
launcher writes the identity's camera `flash` into the device tree (MobileGestalt's `camera-flash`): cameracaptured's
FigFlashlight (`userland/components/camera/src/inject_capture.c`) then serves Control Center and the lock screen's button.
redwood, a fresh `/var`: the lock screen's flashlight and camera buttons there, the flashlight's long press on and off
("Torch for camera id 0 turned on"). A `/var` kept from a boot without the flash keeps its layout without the button.

## The GPU

`darwin-gpud` (`gsi/gpud/`) is the GPU's host: a process the launcher starts (`-g`) from Android's `/system/bin/`,
where the linker gives it the system's libraries. It says HELLO on the launcher's socket with its region and a kind
(`gsi_gpu.h`), and serves the kernel over SEQPACKET channels (`gsi_gpu.c`). Its kinds:

- **reims-vgpu's** (`GSI_GPU_KIND_REIMS`): Metal's calls, serialized by the guest's plug-in
  (`DarwinMetal.bundle/reims-graphics` of the small image) into rings, run by metal2vulkan on the vendor's Vulkan driver, or on
  Mesa's Turnip. Its region is views of the machine's memory; the kernel's side is `GsiGpu.cpp`.
- **Arcturus Engine's** (`GSI_GPU_KIND_KGSL`): the GPU taken through Linux's kgsl as Darwin's own phones take it through
  their driver (`bsd/dev/board/gpu/adreno.c`). The plug-in, `arcturus`, compiles Metal's shaders into Adreno's
  code in the process that draws and writes the command streams itself. gpud only maps memory and submits
  (`kgsl.cpp`, from darwin-quest2's `q2gpud`).
- **The phone's OpenGL ES** (`GSI_GPU_KIND_GLES`), where there is neither: no Metal, but CoreAnimation's OpenGL ES
  renderer, whose calls gpud runs on the vendor's driver ([OpenGL ES](#opengl-es)).
- **Whatever GPU there is, through the phone's Vulkan driver** (`GSI_GPU_KIND_VULKAN`), for Arcturus Engine: the engine
  records streams, gpud plays them (`vulkan.cpp`, [Arcturus Engine over Vulkan](#arcturus-engine-over-vulkan)).
- **The phone's Mali through kbase** (`GSI_GPU_KIND_KBASE`), Arcturus Engine's way for Arm's GPUs: gpud only puts memory
  into the GPU's address space and runs the job chains it is given (`kbase.cpp`); the kernel's side is
  `gsi/drivers/gsi_mali.c`. No Metal plug-in of this tree draws on it: Arcturus Engine's Mali backend is
  hakios-gsi's and is not here ([The Mali through kbase](#the-mali-through-kbase)).

With `DARWIN_GPU=arcturus` (`start.sh` sets it), gpud opens `/dev/kgsl-3d0`. It checks the chip against Arcturus
Engine's table (below; `DARWIN_GPU_ANY_CHIP=1` lets one of no row or another generation through) and has the GPU write
256 words through a second mapping of memory of its own. Then it says HELLO with `GSI_GPU_KIND_KGSL` and a 16 KB page,
`struct gsi_gpu_kgsl_page`, as its region: the GPU's parameters, the fence retired, counts. Where any of that fails it is
reims-vgpu's device, as before.

kgsl takes a process's memory by its address (`IOCTL_KGSL_MAP_USER_MEM`), but not memory whose file a descriptor of
the process has open. Its `kgsl_setup_dmabuf_useraddr` looks the file up among the descriptors, takes it for a
dma-buf, and refuses it (`EINVAL`). The machine's memory is a memfd, so gpud closes every descriptor of it
(`close_every`, by inode). Each run of a buffer's pages becomes a mapping of its own at the GPU address the kernel
chose: an `mremap` of size 0 of the shared mapping, another view of the same pages. That mapping is imported
I/O-coherent, so the GPU sees the processors' caches and nothing is flushed for it. kgsl decides that by the chip
(`ADRENO_IOCOHERENT` in its `adreno-gpulist.h`: of the A6XX there, all but the A610 and the A680) and says so in
the flags it gives back; where it does not, the kernel cleans the caches for the GPU ([A GPU that does not see the
caches](#a-gpu-that-does-not-see-the-caches)). A buffer is as many mappings
as runs: 29000 eight minutes after a start, so `start.sh` raises `vm.max_map_count`.

The kernel's side is `gsi/drivers/gsi_kgsl.c`. It hands `adreno.c`'s GPU calls (map, unmap, submit, done, recover;
`darwin_gpu_elsewhere()`, `struct darwin_gpu_far`) to gpud as `GSI_GPU_CALL` messages. The GPU's addresses are the
kernel's to give, in gpud's range. `BoardGPU`, the user client the plug-in speaks to, is as on a phone.
`gsi_kgsl_test=1` tests the chain at the start: 64 words written by the GPU, 200 submissions waited for, 500 at
once. The counts are in `sysctl kern.darwin.gsi_kgsl`. Of a submission that is never done the log says whose command
buffer it is (the oldest one not done: the GPU's registers are kgsl's to read); `gpu_hang_dump=1` puts its words there
too, and those of the buffers and draw states it runs, two levels down, which `tools/gpuhang.py LOG` takes apart
packet by packet. `sysctl kern.darwin.gpu_memory` says what memory each program has of the GPU's, and what it still maps of
surfaces and buffers that are gone, which should be nothing.

Metal makes the plug-in's path from `IOAcceleratorES`'s `MetalPluginName`: `/System/Library/Extensions/` + the name
+ `.bundle`. The system image links `DarwinMetal.bundle` there to the small image's. With kgsl's GPU,
`MiniIOMobileFramebuffer` names `DarwinMetal.bundle/ArcturusEngine`, the bundle within it (`mkroot.sh` `ARCTURUS=`).

The shaders are compiled in the processes, and under gsi that is slow. CoreAnimation's warm-up (its two uber shaders
and their folds) took 576 s on redwood without a seed, against 28 s on Darwin's own phone, and the lock screen
waited for it. Each stage compiled is kept in `/private/var/db/arcturus-engine-cache/UID`. `gsi/image/cache-pull.sh`
reads them out of `var.apfs` on the phone through adb, in the GSI with darwin-launcher stopped, a few hundred reads of the file.
`mkroot.sh` `ARCTURUS_SEED=` bakes them into the small image's `share/arcturus-engine-cache`, where the plug-in looks
after its own: the warm-up is then 10 s. A stage is found only by the compiler that made it (`compiler.cpp`: `kCacheBuild`),
and `mkroot.sh` refuses a seed whose `BUILD` is another compiler's.

On redwood (Snapdragon 778G), the same image and `/var` with each, after a cold start:

| | reims-vgpu | Arcturus Engine, seeded |
| --- | --- | --- |
| lock screen after the start | 81 s | 59–62 s |
| CoreAnimation's warm-up | 0.8 s | 10 s |
| home screen paging, frames a second while moving | 18.1 (median 17.3, p90 21.4) | 23.7 (19.3, 31) |
| `darwin-gpud`'s processor time | 161 % | 2 % |

The paging was measured six minutes after the start, eight swipes each way, with about seven of the eight
processors busy with the boot's other work.

### The Mali through kbase

kbase, Arm's driver, chooses every GPU address itself: it refuses a mapping at an address it was given, and it takes no
code from memory it imports (`kbase_check_import_flags`: no `GPU_EX`, no growing on a fault). So with
`DARWIN_GPU=mali` gpud makes the kernel a region at the start: an uncached dma-buf of ION's system heap (or the
`system-uncached` dma-heap), 192 MB (`DARWIN_KBASE_REGION_MB`), imported once and pinned. Its first 16 KB is gpud's
page, `struct gsi_gpu_kbase_page`: the GPU as panfrost's `GET_PARAM` numbers it, kbase's version, the last submission
finished, counts. The rest is the kernel's to give out with no call, at the GPU's `region_gpu` + its offset: nothing
caches it, for the processors or the GPU. Beside it, by call (`GSI_GPU_KBASE_*`): kbase's own memory (private, a tiler heap
that grows on the GPU's faults, code in kbase's executable zone, written by gpud), pages of the machine's (runs, as for
kgsl: each an `mremap` view of the memfd, the whole imported as a process's memory, `USER_BUFFER`, and kept mapped by a
job of kbase's soft kind and its sticky resource), freeing after a submission's end, submissions -- up to 64 job
chains, one kbase atom each, in order (each after the one before), a fragment chain as kbase's `FS` and the rest as its
compute and tiler kind -- and `WAIT`, a thread asleep in its channel until a submission is done. Atom numbers come round
after 255; a number is used again only once the chain 255 before it has ended. What `FREE` let go after a submission
goes before the page's `retired` says the submission is done: kbase invalidates the lines of the machine's pages in the
processors' caches as it lets them go, which would lose what a core wrote there since, so gpud writes them back to
memory first, and the kernel may give the pages to somebody else as soon as `retired` says so.

kbase gives the Galaxy M21's Mali-G72 (Exynos 9611) no coherence with the processors' caches, so the kernel cleans
them before a job reads the machine's pages and drops them after it wrote them (`darwin_gpu_to_memory()`).

gpud tests the road before it says HELLO, and gives the GPU up (to reims-vgpu's device) if any of it fails:
words written by the GPU into the region, into kbase's memory and into a memfd's pages entered as the machine's,
with the caches' hazards (half written by the processor before, half read by it over and over while the GPU wrote);
200 submissions waited for and 500 at once, each job written anew (the GPU writes its end into the job's header).
`gsi_mali_test=1` runs the same from the kernel through `gsi_mali.c` (two pages of the kernel's for the machine's), and
`sysctl kern.darwin.gsi_mali` gives the counts. On the M21 both pass, with no fault: the round trip 220 us in gpud,
600 us from the kernel while the system starts. Left out, the cleaning before is caught (64 and 80 of 128 words
right); the dropping after is not, there: the words a core read over and over while the GPU wrote come back right
without it.

Then the kernel publishes `DarwinMali` (`gsi/iokit/GsiMali.cpp`), for programs that draw on the Mali themselves --
a Mali plug-in, and `mali_test`. A program speaks Linux's panfrost DRM interface to it, each request a call
of the user client whose selector is the request's number, its structure in and back, and ours past it:

| Request | | |
|---|---|---|
| `0x42` CREATE_BO | `NOEXEC` | a buffer of data: a piece of the region, zeroed (ours: `1 << 30` not), its GPU address back |
| | `HEAP` | the tiler's heap, kbase's, grown on the GPU's faults |
| | neither | a buffer of code, kbase's, in its window for code: no program maps it |
| `0x43` MMAP_BO | | a buffer of data mapped into the program, write-combined: `offset` back is the program's address |
| `0x40` SUBMIT | | one chain; `jc` back is the submission's number |
| `0x76` | ours | up to 64 chains as one submission, in order (a pass's) |
| `0x41` WAIT_BO, `0x7d` | ours | a buffer's last submission, or a number, waited for |
| `0x73` | ours | gpud's page, read-only, in the program: `retired` without a call |
| `0x74` | ours | bytes into a buffer of code |
| `0x7e` | ours | an IOSurface as a buffer: its pages entered through gpud's `MAP`, where it starts in them, its rows |
| `0x7b` | ours | pages of the program's own as a buffer, the same way |
| `0x7a` | ours | a range of those out of the processors' caches |
| `0x44` GET_PARAM, `0x45`, `0x48`, `0x09` | | panfrost's numbers from gpud's page (ours past them: `0x7a00` the region's bytes, `0x7a01` free, `0x7a02` coherent); a buffer's GPU address; kept; given back once its last submission is done |

A surface or a program's pages named in a submission are cleaned out of the processors' caches before it (a surface's
when its seed moved, or 4 ms after it last was); a surface it writes is marked with it, and a lock of the surface, or
the display's driver, waits for the GPU and drops the surface's lines from the caches first (`GsiMaliSurfaceDrawn()`,
from `MiniIOSurfaceDrawn()`). Every program's buffers are in gpud's one kbase context: a job of one can reach another's.
A Metal plug-in over it (hakios-gsi's `graphics/arcturus/mali`) is not in this tree. The kernel would name one
`DarwinMetal.bundle/ArcturusMali` where gpud's GPU is kbase's (`iokit/Kernel/MiniIOAccelerator.cpp`); what
is here is the road to the GPU and its tests.

`mali_test` (`userland/userland/src/mali_test.c`, in the small image: `mali_test now`, or boot-arg `gsi_mali_usertest=1` and a
job list's line) checks it the way a program would, with Bifrost's write-value jobs, which need no shader: buffers of
data (made zeroed, written by a chain of jobs in another, the window's free bytes), code and the heap (an `UPLOAD` past
the end refused, no mapping of code), a 64x64 surface whose first half the processor wrote under a lock and whose
second half it read, written by the last 128 of 131,200 jobs, then locked while the GPU is still at them (which is
checked: else a lock that did not wait would pass), and eight times 64 KB of its own pages, half of them written by
the processor just before the submission and the other half read while the GPU wrote, then `SYNC`ed; then the round
trip. On the Galaxy M21 it passes, 52 checks: the lock waited the GPU's 45 ms and saw all 128 words, the program's
pages 8 x 16,384 words right. Changed, it fails: a lock that does not wait sees none of the 128 words; a submission
that does not clean the program's pages out of the caches first has 880 words wrong in 6 of the 8 times, all in the
half the processor wrote (the lines it still held dirty, written back over the GPU's words). As with the kernel's test,
leaving out the dropping after is not seen there.

The round trip from a program is the scheduler's more than gpud's. A submission takes the kernel 1.4 to 1.6 ms (most of
it gpud's channel, `kern.darwin.gsi_mali`), and a call that does not reach gpud 21 to 31 us. At the fixed priority 55 of
CoreAnimation's render thread a submission waited for came back in 1.5 ms while the system started, 500 one after the
other in 1.9 ms each; at a program's own 31 the same took 345 ms (10 s at worst) and 167 ms, and 6.8 and 4.3 ms a
minute later: a thread that slept in the channel waits for a processor behind the daemons starting.

### Which Adreno

`darwin-gpud` decides by Mesa's table of Adrenos, the A3XX to the A8XX (`gsi/gpud/arcturus-engine/chip_table.inc`,
from Mesa 25.0.7's `freedreno_devices.py`; its A8XX rows are Mesa 26.3.2's). A chip id finds its row as Mesa's
`fd_dev_info_raw` does: the id itself, then a row whose patch level is any (`0xff`), then one whose speed bin is any
(`0xffff` in bits 47..32), and, for a kgsl id with a speed bin no row names, the id without it.

| Chips | Support | What happens |
| --- | --- | --- |
| The A635 family (Mesa's info of `0x06030500`: the 642L, 643, 7c+ Gen 3, 8c Gen 3) | Verified | Arcturus Engine, where the image has its plug-in (`GSI_ARCTURUS=1`) |
| Every other A6XX row | Experimental | reims-vgpu's (`DARWIN_GPU_ANY_CHIP=1` tries Arcturus Engine all the same, the hang mark armed) |
| The other generations' rows, or no row (A308, A418) | Unsupported | reims-vgpu's (`DARWIN_GPU_ANY_CHIP=1` as above) |

This is narrower than in hakios-gsi, whose engine reads each chip's values from the table: the whole A6XX, with the
A7XX's and the A8XX's streams under way. The engine of this tree writes the A635's (`userland/arcturus/`), so no other
chip is given to it unasked.

### A GPU that does not see the caches

kgsl gives the A610 (the Snapdragon 662 to 685) and the A680 no I/O coherence: their GPU reads memory, not what a core
has yet to write back, and its writes go round the cores' caches. gpud asks kgsl for coherence on every buffer and finds
it taken away (`kgsl_memdesc_init()`); it then says so on the page (`cleaned`, `GSI_GPU_KGSL_VERSION` 3), and the start's
test cleans the caches for its own words. The test is made to fail where that cleaning is wanting: half its target is
written by the core after kgsl has taken it (lines that, left in the cache, would be read in place of the GPU's
words), the other half read by the core before the submission (lines that, kept, would hide them). Where it fails, gpud
does not take the GPU, as before.

On a phone of Darwin's own, the kernel's buffers for programs are write-combined, and nothing is cached. Here every
mapping is of the memory file as it is, cached. So where `cleaned` is set, DarwinGPU (`BoardGPU.cpp`, `gpuCleaned()`)
does what Linux's DMA API does for such a device:

- before a submission, each buffer it names that the program has mapped goes out of the caches by its physical
  addresses (`DC CIVAC` through the physical aperture), once a submission;
- what the GPU wrote into such a buffer is dropped from the caches once the GPU is done with it (`dropWritten()`),
  after the wait that finds it done. A core fetches ahead what it may read, and lines fetched while the GPU wrote
  would be read in place of the GPU's.

IOSurfaces were done so already (a lock waits for the GPU and drops the surface's lines). The display's memory is
Android's buffer, which nobody's cache holds.

`DARWIN_KGSL_UNCOHERENT=1` (`start.sh`: `$LOG/kgsl-uncoherent`) has gpud ask kgsl for write-combining for the GPU instead,
which kgsl gives no coherence either, so the same path runs on a phone whose Adreno has it. gpud's log says
"without I/O coherence", the kernel's "gsi-kgsl: ... they are cleaned for it", and every five seconds of drawing
"DarwinGPU: the GPU sees no cache" with what it cost.

That is all redwood can tell: its GPU sees the cores' caches whatever kgsl says. A gpud whose start's test cleaned
nothing passed it (256 of 256 words) with kgsl's coherence taken away, so the test cannot fail there, and whether the
cleaning is enough on an A610 or an A680 is not known until one runs it. What it costs is: redwood, the lock screen
swiped away 240 s after a start, eight swipes between the home screen's pages, Arcturus Engine drawing: cleaned, 45 MB
out of the caches a submission in about 2 ms, and every five seconds 1.2 to 5.6 GB of 408 to 2038 buffers the GPU
wrote dropped in 58 to 328 ms; darwin-launcher 74 % of a processor against 67 % not cleaned, 53.0 frames a second while moving
against 51.3 -- no loss beyond the boots' spread. The cores of an A610's phone (Cortex-A73 and A53) are slower at it.

UBWC's swizzle and macrotile mode are what turnip on kgsl takes from kgsl's UBWC version (`tu_knl_kgsl.cc`):
swizzle 7 for version 1, else 6; 8 channels for version 4, else 4; the 663 and the 680 have 8 channels, the 663
swizzle 4. The page carries them to the kernel (`GSI_GPU_KGSL_VERSION` 2 on), which answers Arcturus Engine's
`UBWC_SWIZZLE` and `MACROTILE_MODE` with them. On the A6XX the kernel programs the chip with them; Arcturus Engine
writes none of them.

`start.sh` takes Arcturus Engine where gpud can, and logs which in `start.log`; gpud's `kgsl: chip` line in
`console.log` says the chip and its support. `$LOG/noarcturus` takes reims-vgpu's always; `darwin-launcher`'s boot-arg
`arcturus=0` (`arcturus=1`) sets `DARWIN_GPU` for a run of it by hand. Two runs with Arcturus Engine in a row that
ended in under 5 minutes, and not by the system's own restart or power-off, make the next runs reims-vgpu's
(`$LOG/arcturus-failed`). On an experimental chip (`DARWIN_GPU_ANY_CHIP=1`), the third time in a run kgsl gives up on a submission (the
context lost: the GPU hung) gpud writes `$LOG/arcturus-hangs` (`DARWIN_ARCTURUS_MARK`) with the chip and the count,
and the next runs are reims-vgpu's while it is there. `$LOG/arcturus-anew` tries Arcturus Engine again and takes
both marks away.

### Samsung's GPUs

Samsung's Exynos phones have Mali GPUs (and AMD's RDNA, Xclipse, from the Exynos 2200 on) under their vendor's Vulkan
driver, with no kgsl: `darwin-gpud` runs Metal on that driver through reims-vgpu, as on any vendor's, where the driver
meets metal2vulkan's floor -- Vulkan 1.3, buffers that are device addresses reached with 64-bit integers
(`bufferDeviceAddress`, `shaderInt64`), descriptor indexing with update after bind, subgroup size control, robust image
access. A Bifrost Mali does not: the Galaxy M21's Mali-G72 under its vendor's r38 driver is Vulkan 1.1.213, without
`shaderInt64`, descriptor indexing, subgroup size control, `depthClamp`, `shaderClipDistance` or `samplerAnisotropy`
(`VK_KHR_buffer_device_address` is there, but no 64-bit integers to make an address of). That is not a lack a layer can
make up for: metal2vulkan's buffers are device addresses. gpud says so (reims-vgpu: "metal2vulkan-runtime refused it
(Mali-G72: the device is below the runtime's floor ...)") and makes no device; darwin-launcher goes on without a GPU, the kernel
has no Metal, `metal=1` notwithstanding, and CoreAnimation draws on the processors. Mesa's PanVK drives Bifrost and
Valhall Malis through Linux's Panfrost and Panthor drivers; Samsung's kernels have Arm's kbase instead, and
`gsi/gpud/kbase/kbase_drm.c` answers Panfrost's interface over kbase's (a job manager kbase, interface 11) inside
PanVK's library (`panvk.sh`, `panvk.patch`). A buffer object is kbase memory at the same address for the processors and
the GPU, shareable among the GPU's units: kbase leaves memory unshareable unless asked, and then what a shader core
writes the tiler and the texture unit do not see within a job (the positions of the draw before are binned, descriptors
a copy job wrote are read as nothing). The library speaks Panfrost 1.6: an object made `WB_MMAP` is cached on the
processors (kbase's `CACHED_CPU`), and the GPU does not see those caches (the M21's Mali has no `dma-coherent` in its
device tree; `SELECTED_COHERENCY` says none): PanVK cleans and invalidates the lines itself, or through `SYNC_BO`,
which is kbase's `MEM_SYNC`. That is the memory type metal2vulkan keeps Shared memory in (host-visible and cached),
which Panfrost 1.5 had none of. `DARWIN_KBASE_UNCACHED=1` maps such objects uncached all the same, a test of the
cleaning. A job chain is an atom, each after the one before; sync objects are kept in the
library. On the M21's Mali-G72 PanVK is Vulkan 1.3 with `shaderInt64` and `bufferDeviceAddress`, and draws (a triangle,
into AFBC and linear images) and computes right. The first Bifrost (v6: G71, G72) encodes two subgroup instructions
otherwise than Mesa's compiler did (`panvk-bifrost-v6.patch`): it has no CLPER of v7's kind, only the older one, and
its WMASK (a ballot) has bit 6 set, as Arm's own compiler packs it; Mesa's faulted the job (INSTR_INVALID_ENC), so
textures indexed by a value that differs among a subgroup's lanes, which take their index lane by lane through a
ballot, did not draw. Descriptors of images and texel buffers may be updated after their set is bound, and arrays bound
in part (`panvk-bifrost-descriptors.patch`): Bifrost's tables are filled from the sets by a job on the GPU when the
commands run, so a descriptor written before the submission is the one drawn with. A table of textures, or of samplers,
is one a stage and a draw, and the GPU faults the job on an index from its renderer state's 16-bit count up; where a
stage's textures (or samplers) all come from one set and span at most 65,535 of its descriptors, the GPU reads them from
the set itself (`panvk-bifrost-direct-tables.patch`), where PanVK copied the descriptors each draw uses into tables of
its own, a job that broke past about a thousand. Textures indexed differently by a subgroup's lanes are read one index
at a time, in a loop Mesa builds (`nir_lower_non_uniform_access`); NIR's global code motion moved Bifrost's texture
instruction out of that loop, so all four lanes read the first one's texture, which a fragment shader whose quads share
one index never showed and a compute shader did (`nir-gcm-waterfall.patch` keeps it in). More of the floor
(`panvk-bifrost-floor.patch`): the job that copies the descriptors of a stage's textures from two sets, or of combined
image samplers, into its tables runs a workgroup of one thread for each, where all in one workgroup faulted the job from
about a thousand; a stage has 65,535 samplers (its renderer state's count); timestamps are the GPU's timer, read by a
job that asks for the cycle counter (`kbase_drm.c` runs it with PERMON, without which the timer reads 0), at the 26 MHz
of the processors' counter; a vertex shader may write the layer and the viewport index (dropped: Bifrost has one
viewport), and one that writes no layer draws into layer 0 alone, where JM drew into every layer. Storage images and
texel buffers went through the attribute table, whose 9-bit index held a stage to 32 storage images, a set to 256, and a
stage's uniform texel buffers and sampled images to 256; now the shader reads their descriptor from the set and
computes a texel's address itself (`panvk-bifrost-storage-images.patch`): linear or in 16×16 u-interleaved tiles with
the descriptor's strides, the element times its stride in a texel buffer, and the conversion descriptor of the load or
store from the descriptor's format and the access's type. Out-of-bounds accesses are checked there: a load gives 0, 0,
0, 1, a store or an atomic does nothing. Two faults of Mesa's showed on the way and are mended in the patch: Bifrost's
scheduler let a store's conversion descriptor come from the passthrough of the same instruction pair, which the GPU does
not decode (INSTR_INVALID_ENC), and NIR did not take Panfrost's converting store for a write to memory, so a fragment
shader whose only effect was an image store, with no colour written, was not run. PanVK on the G72 answers 65,535
sampled images and samplers a stage and 1,048,576 storage images. What it is short of, metal2vulkan as Darwin builds it
takes from the device (not in metal2vulkan's public repository yet): tessellation where the device reports it (PanVK
has none on Bifrost, so a pipeline with a post-tessellation vertex function is refused), workgroups of the device's
size (the G72 runs 384 invocations, Arm's driver too, where the floor asked 1,024), and arrays of 16,384 textures (the
floor's three arrays of 65,536 were 196,608 sampled images a stage). `darwin-gpud` loads PanVK, `libvulkan_panfrost.so`
beside it, by no loader where the vendor's driver is below the floor (reims-vgpu's `rt_driver.rs`, which tries Turnip
first). metal2vulkan's conformance replays on the G72 so: of 1,434 cases 1,064 match Metal exactly, 79 as announced,
282 are refused with their reason (no BC formats, no 2x MSAA, no host memory imported, ...), 6 diverge as they do on
other GPUs, and 3 are those where Metal itself never returned; no GPU fault. With `metal=1` iOS's boot logo and lock
screen are drawn through Metal on it, the lock screen within 6 minutes of a start with the data kept. The guest's pages
are copies there: the phone has no udmabuf and PanVK imports no host memory, so reims-vgpu keeps each block a command
buffer uses in memory of the GPU's, writes into it at each commit the bytes the processors changed, and writes back at
the completion the bytes the GPU changed. Where the kernel has udmabuf (Android's GKI from 6.1 on), reims-vgpu makes
dma-bufs of those pages, as on a desktop's Linux, and PanVK over kbase imports them (`kbase_drm.c`'s
`PRIME_FD_TO_HANDLE`: kbase's import of a dma-buf, UMM, mapped for the processors and the GPU at one address and kept
on the GPU as a sticky resource, as kbase maps an import only for the jobs that name it where it is built so and
panfrost's jobs name none); the same dma-buf again is the same object, and its export the dma-buf itself. Nothing is
copied then; no phone with both a kbase Mali and udmabuf has run it yet. Whichever way, a write of reims-vgpu's is in
the surface's pages only once the plug-in retires it (`GsiGpu.cpp`'s `gpuWrites`, 9 to 175 ms after the commit on the
Pixel 7), and carries no fence of the kernel's: an `IOSurfaceLock` waits for those as well (`surfaceSyncWithGPU()`,
as reims-vgpu's kext does on a Mac), or SpringBoard's snapshots came with bands of black -- Settings opened on its
snapshot without its title and account cell, and closed into it (20.12). The shim also imports the process's own
memory by its pointer (`DRM_IOCTL_PANFROST_DARWIN_USERPTR`, Darwin's own, in `kbase/darwin_panfrost.h`), for PanVK,
which offers VK_EXT_external_memory_host over it (`panvk-host-ptr.patch`, the last of `panvk.sh`'s): kbase's
import of a user buffer, cached on the processors, kept on the GPU from the import to the object's free. kbase pins
such pages only for a job that names them, so the shim submits one of kbase's own (`SOFT_EXT_RES_MAP`, with the buffer
among its external resources) and then takes the stay as a sticky resource, which it never lets go before the free:
kbase's `STICKY_RESOURCE_UNMAP` is a forced release that ends every reference at once, the soft job's too
(`kbase_sticky_resource_release_force`). kbase's `MEM_SYNC` takes no user buffer, so the shim cleans and invalidates
its lines itself (`DC CVAC`, `DC CIVAC`); `DARWIN_KBASE_NOUSERPTR=1` withholds the import, and the driver copies.
`gsi/gpud/kbase/kbase_probe.c` tells which memory a phone's kbase takes and what its GPU's writes show the
processors (ION and dma-buf heaps, udmabuf, the process's memory). On the M21 (kbase 11.35, no coherency with the
system, no udmabuf and no dma-buf heaps) it took each ION heap and the process's memory, anonymous and a memfd's shared
mapping alike, the GPU's writes read back in place; the process's memory without kbase's job, or with
`STICKY_RESOURCE_UNMAP` before the writes, faulted the GPU (`TERMINATED`). With that PanVK, iOS's Metal there took
the guest's pages in place: swiping between the home screen's pages, `darwin-gpud` spent 22 to 27 ms
of processor time a frame, against 45 to 60 ms with the copies; the frames, 10 to 20 a second either way, are set by
the heat there (at 62 to 70 C the cores were held back). The shim's own tests run on the host
(`gsi/gpud/kbase/test.sh`, a kbase of their own behind `/dev/mali0`, whose `STICKY_RESOURCE_UNMAP` is kbase's
forced release).
Valhall's Malis (G57, G68, G77, G78, G710
and later) and the Xclipses under drivers of Vulkan 1.3 are what can meet the floor as they are; none has run here yet
(the Mali-G720 of a Dimensity 9300+ phone is being tried). The picture of such a phone goes through SurfaceFlinger ([The
display](#the-display)). Where Metal cannot be had, CoreAnimation draws with OpenGL ES on the GPU all the same ([OpenGL
ES](#opengl-es)): the Galaxy M21's Mali-G72 draws its lock screen.

### Arcturus Engine over Vulkan

Asked for with `adb shell touch /data/local/tmp/darwin/vulkan` (as root; `start.sh` then sets `DARWIN_GPU=vulkan`), in an image
built with `RUST=1`, and never taken otherwise: **no phone has run it yet**. It is for the GPUs the engine has no packets for, a Pixel's Mali first
of all, and it asks less of a driver than reims-vgpu does: Vulkan 1.1.

A process that draws opens a client of the accelerator (`GSI_GPU_VULKAN_CLIENT`), and the kernel takes its calls to gpud as
they are. What they say is `userland/arcturus/vulkan/wire.hpp`: open, allocate, release, play a stream. Each process has a `VkDevice`
of its own, so one that hangs or is refused takes nobody with it. A GPU that has not answered for 5 seconds is given up on,
for that process alone.

The memory of all of them is the region: one `AHardwareBuffer` of 384 MB (`DARWIN_VULKAN_REGION_MB`), which gpud gives out in
pieces of 64 KB and has the kernel map into the process that asked. A process has half of it at most and finds zeros in it.
Before anybody draws, gpud has the GPU copy in that memory and reads the copy, eight times over, to see whether the GPU and
the processors see each other's writes. Where they do not, it tries a buffer the processors do not cache, then a file of
memory taken by its address (`VK_EXT_external_memory_host`), and then gives up with a line in `console.log`.

An IOSurface is not in the region. Its rows are copied into it before a drawing that reads them and out of it after one that
wrote them, on the processor. The display and anybody who locks the surface wait for that: the engine names the surfaces as
it commits the work and says when they are drawn (`GsiGpu.cpp`, as for reims-vgpu's bundle).

What the driver has compiled for one process the next one need not compile again, nor the next start:
`/data/local/tmp/darwin/vulkan-pipelines` holds it, with a sum, and may be deleted at any time.

What to look for in `console.log`: `darwin-gpud: vulkan:` with the GPU's name and the kind of memory, then a line for each
process that draws. A call that was refused says why, the first eight of each process.

Known limits: a shader that counts on 32 lanes is refused where the GPU has 16 (Mali's Valhall); a play waits for the GPU
before the next one is recorded into Vulkan; textures are not in the region and are not counted against a process.

### OpenGL ES

Every Android phone has OpenGL ES 3 under its vendor's driver, whatever its Vulkan is. Where reims-vgpu makes no
device and there is no kgsl, `darwin-gpud` takes that (`gles.cpp`: EGL's display, OpenGL ES 3, a context made to see
that it can) and says HELLO with `GSI_GPU_KIND_GLES`. The kernel has no Metal then; `IOAcceleratorES` says `DarwinGLES`,
and user clients of type `GSI_GPU_GLES_CLIENT` are OpenGL ES contexts (`gsi_gles.h`).

iOS 27's CoreAnimation still has its OpenGL ES renderer (`CA::OGL::GLESContext`), though the window server no longer
falls back to it: `AccelServer::renderer()` makes a Metal context or none, and without Metal draws on the processors
(`SWContext`). `libdarwin.dylib` in backboardd (`inject.c`) loads `libdarwin-gl.dylib` (`userland/darwin/userland/gl27.sh`:
`eagl.c`, the `EAGLContext` of Darwin's own phones, over `gl_gpud.c`) where the accelerator says `DarwinGLES`, and
changes two places of QuartzCore in memory, each checked word by word first (24B119's): the call that makes the Metal
context calls the library's function instead, which makes an `EAGLContext` and a `GLESContext` of it (QuartzCore's
`gles_new_context`); and `Context::push_surface`'s assertion that a surface pushed is one the context tracks always
holds -- `GLESContext::make_buffer_current` pushes the display's surface, which it makes without tracking it and frees
so too (`release_display_surface`).

`gl_gpud.c` writes each call of OpenGL ES down as a command in the context's span: 32 MB of a memfd of gpud's, mapped
into the process when the context is made (as reims-vgpu's windows are), commands before `GSI_GPU_GLES_REPLY` and answers
after. The commands go to gpud in batches -- a selector `RUN` with the bytes written -- at `glFlush`, when the span is
full, or when a call wants an answer; gpud runs them on the context's own thread, an EGL context with no surface. The
pointers a call is given are not passed: a texture's pixels, a draw's client arrays (CoreAnimation draws with no
buffer objects), a shader's text are copied into the command. The names of objects are the library's, and gpud keeps
which of the driver's each is. What can be answered from the state the library keeps -- the names bound, the viewport,
the pixel store, the capabilities, whether a vertex array is enabled, the colour attachment of each framebuffer alive,
a linked program's uniforms' locations, the driver's limits once asked -- is answered without asking. Each answer
waited for is a round trip of about a millisecond on the Galaxy M21: when the attachments were kept only for the 64
framebuffers made last and `eagl.c`'s questions about the arrays went to gpud, the window server's GL frame took 59
to 63 ms on average, and 23 to 25 ms once both were answered here.

The window server's frames are drawn on the GPU and not read back. A frame's surface is one of backboardd's in the
memory region `PurpleGfxMem` (`MiniIOSurface`'s `displayFrame`); when CoreAnimation attaches one to a texture,
`gl_gpud.c` asks gpud to make that texture the frame (`SURFACE`; the kernel refuses any other surface, before gpud
hears of it). gpud makes a buffer of Android's for it (`AHardwareBuffer`, for the GPU's drawing and the composer), an
EGLImage of it, and the texture of that, and hands the buffer to `darwin-sfshow`; the same surface again, the same
buffer. The kernel marks the surface held by the GPU, and the display shows the buffer ([The display](#the-display)).
The library draws into that texture as it is (`darwin_gl_targets_in_place()`), and a frame's end neither waits for the
GPU nor pushes a fence (`darwin_gl_frames_fenced()`): SurfaceFlinger waits for gpud's fence. Any other surface is
copied: uploaded when its contents change, read back when drawn into.

The Galaxy M21 (Mali-G72, its driver r38), the lock screen, frames a second while it moves, one boot each, in the
boot's busy first minutes (several of iOS's daemons using the processors): every frame read back and copied, 2 to 9;
the frames held by the GPU, 13 to 22; with the library's answers of the colour attachment and the uniforms' locations,
mostly 19 to 24 (up to 32). The display's driver takes 38 µs of a frame. What is left is backboardd's: about 17 ms of
a frame in the library, 6 of them for the batch's round trip to gpud (whose own part is under 1 ms), 4 for attaching
the frame's surface.

## Touch and keys

The launcher picks them out of `/dev/input` by what they report, as Android's InputReader does: the touch screen
is the first device with multi-touch positions (or one contact's, `ABS_X`, `ABS_Y` and `BTN_TOUCH`) that is not a
touch pad; keys are every device with the power key or a volume key. It takes each from Android (`EVIOCGRAB`)
and gives the kernel its descriptor, `/gsi-input/inputN` in the device tree (`fd`, `kind`, the touch screen's
`x-min`..`y-max`).

The kernel (`gsi_input.c`) reads them on a Linux thread of its own in `ppoll`: contacts by the multi-touch
protocol's slots, each report's changes as a landing, a move or a lift; key presses and releases. They go into a
ring, the first processor gets an interrupt (`GSI_IRQ_INPUT`), and a thread call posts them as a phone's touch
driver does (`darwin_touch_post()`, `/dev/darwin-touch`, which backboardd's libdarwin reads): positions 0..65535
over the touch screen's range. redwood: `goodix_ts`, 0..10800 × 0..24000.

## The vibration motor

Darwin plays its haptics -- the system's feedbacks, the ringer's vibration, UIKit's and CoreHaptics' -- as waveforms on
its audio plug-in's actuator, which writes them to `/dev/darwin-haptic`; on a phone of its own the motor driver
(`bsd/dev/board/input/haptic.c`) plays them on the motor's chip. Here the motor is Android's, and so is what drives it:
`darwin-launcher` starts `darwin-hapticd` (`-v`; beside it if not given, `-V` none) with one end of a `SOCK_SEQPACKET` socket.
It finds the motor, first that answers of: the AIDL vibrator HAL (`android.hardware.vibrator.IVibrator/default`, or
`IVibratorManager/default`'s first vibrator; through the system's `libbinder_ndk`, opened at run time), an input
device with force feedback, `/sys/class/leds/vibrator`, `/sys/class/timed_output/vibrator` -- and says which. Where it
found one the kernel gets the socket's other end (`/gsi-haptic`: `fd`, `by`), makes `/dev/darwin-haptic` and
registers `AHSFirmwareReadyNotifier`, which Darwin's haptic server waits for; without one there is neither, as on a
phone with no motor. Each write of Darwin's is one message (`gsi/kernel/gsi_haptic.h`): how loud and how long, or
silence after sound. `darwin-hapticd` makes taps and vibrations of them as `haptic.c` does: a tap the HAL's own effect
(TICK for a soft waveform, CLICK for a loud one, its strength by the loudness), a vibration `on()` with
`setAmplitude()` following Darwin's, until it stops. `darwin-hapticd -t` on the phone's own Android, as root, says what
it finds and plays a tap and a vibration. redwood: the HAL (init's `vendor.qti.vibrator`), capabilities 0xf,
effects CLICK..HEAVY_CLICK; its input device `awinic_haptic` (FF_CONSTANT, FF_GAIN) as well.

## The sound

Darwin's audio plug-in writes what it plays to `/dev/darwin-audio` (48 kHz, 16-bit stereo) and reads what it hears
from `/dev/darwin-mic` (48 kHz mono); on a phone of its own a sink of the board's plays the one and the codec's driver
fills the other. Here both are Android's: `darwin-launcher` starts `darwin-audiod` (`-a`; beside it if not given, `-A` none) with
one end of a `SOCK_SEQPACKET` socket (`gsi/kernel/gsi_audio.h`), and the kernel (`gsi/drivers/gsi_audio.c`, `/gsi-audio`:
`fd`, `can`) becomes the sink of `/dev/darwin-audio` -- each write one message, Darwin's volume after it when it
changed -- and makes `/dev/darwin-mic`, whose opening and last close start and stop the listening and whose reads take
what came back. `darwin-audiod` plays and records through AAudio, which is the audio server and the vendor's audio HAL
under it, whatever their version: the phone's speakers, headphones and microphones, routed as Android routes them.
The output stream (low latency, shared) is opened by the first sound and closed after three seconds without one; what
comes waits in a ring 40 ms deep, whose oldest is skipped past 200 ms (the writer keeps the audio server's clock, the
stream the codec's). Neither side waits on the other: what there is no room for is lost and counted. `darwin-audiod -t`
on the phone's own Android, as root, opens both streams, plays silence for three seconds and says how they ran (`-T`: a
quiet tone instead); `DARWIN_AUDIOD_QUIET=1` in its environment plays everything as silence, for a test on a phone
whose speakers are not to sound.

Android's volumes are AudioService's: as it starts it gives the audio policy each stream's range of indexes
(`AudioSystem::initStreamVolume`). In the GSI it never runs, every range stays -1 to -1, the policy's curves answer NaN
for any index and a vendor's HAL refuses the track's volume -- the Pixel 7 (20.12): "Can not set a stream output volume
{nan, nan} outside [0,1]", the stream running and nothing heard. So where no `audio` service is registered,
`darwin-audiod` sets the music's range to 0..100 and its index to 100 on the default device (the curves' 0 dB) before
each output stream, through the platform's `AudioSystem` (`libaudiobase.so` from Android 17, `libaudioclient.so`
before); Darwin's own volume is in the samples. The M21 (Android 15), its framework stopped and its audio server
restarted: music's range -1/-1; after `darwin-audiod -t` (silence), 0/100 at 100.

Android's audio server does not start without its framework: before it publishes `media.audio_policy` it links to the
death of `activity` and asks `sensor_privacy`, then for each track `appops`, and its threads ask `scheduling_policy`
for their real-time priority -- all system_server's, and each waited for for ever (or until the server's watchdog ends
it). `darwin-standin` (`gsi/daemons/standin`), which init starts with the core services, registers them and answers the
native side's few transactions: every uid active and at the top, every permission and operation allowed, no sensor
privacy, no packages; `scheduling_policy` does what system_server does, SCHED_FIFO at 1 to 3 for the thread asked
for. A name already registered (a phone whose own framework runs) is left alone. redwood, its framework stopped and its
audio server started alone, as in the GSI: without the stand-ins nothing plays or records; with them the output
stream runs (48 kHz stereo, bursts of 144 frames) and the microphone is heard, as under the whole of Android.

The camera server asks for more of system_server than the audio server: `permission_checker` (ten seconds a call
without it), `media.camera.proxy` (without it every camera is "disabled by device policy") and `processinfo` (its
clients' priorities before an open: every open failed without it) -- `darwin-standin` answers those too, `processinfo`
with arrays as long as the pids asked about, as libbinder's proxy wants.

A vendor's processes wait for one more of system_server's, `android.frameworks.stats.IStats/default` (the vendor's
statistics, one way), for ever: the Pixel 7's camera provider waited for it in its main thread before it registered, so
the camera server listed no camera and the torch had none (and its fingerprint HAL and others likewise).
`darwin-standin` registers it too, version 2 as the framework's manifest declares it, marked VINTF-stable
(`AIBinder_markVintfStability`, as a `@VintfStability` stub marks itself: libbinder refuses a vendor's process a call
of a binder of the system's stability, and the service manager adds such a binder only under a name a manifest
declares). The M21 (Android 15), its framework stopped: found, `getInterfaceVersion` 2.

The media metrics service asks `package_native` for the name of each uid that reports to it and takes the first of the
names it gets back without looking whether there is one (`UidInfo::getCachedInfo()`, `names[0]`): given an empty array
it died of a null pointer (SIGSEGV), twice each time darwin-launcher started and its audio and camera daemons reported, a tombstone
each. `darwin-standin` answers `getNamesForUids` with an empty name for each uid, and the service names the uid by
`getpwuid_r()` instead, as its code does where the package manager knows none: no deaths in a boot of the GSI since.

## The cameras

Darwin's capture device (`userland/components/camera/src/camera_device.c`, in cameracaptured) reads frames from
`/dev/darwin-camera` and asks there for the other camera. On a phone of its own they are the sensor's RAW10 and Darwin
makes pictures of them (`camera_isp.c`). Here `darwin-launcher` starts `darwin-camerad` (`-k`; beside it if not given, `-K` none)
with a socket and a memfd of three 8 MB places (`gsi/kernel/gsi_camera.h`); the kernel (`gsi/drivers/gsi_camera.c`,
`/gsi-camera`: `fd`, `mem-fd`) maps the memfd read only and makes `/dev/darwin-camera`. `darwin-camerad` asks Android's
camera server through the camera NDK what cameras there are -- again every second, then every five, while there are
none (the provider can come up after it) -- and runs the one Darwin wants with the preview template: Android's own auto
exposure, white balance and focus, at the largest 4:3 YUV size no wider than 1920, each picture written as NV12 into
the next place seqlock-wise. A read copies the newest whole picture into a buffer of the kernel's (`copyout` takes
only the kernel's own memory as its source) and gives it as format 2 of `sys/board/camera.h`; Darwin only crops,
scales and turns it (`camera_isp.c`'s `nv12_render()`), and its exposure and focus commands are taken and nothing comes
of them. It needs its own binder threads (the camera server's callbacks, and each picture through the image reader's
queue: none came without them), and where SurfaceFlinger does not run it registers a stand-in for it at a camera's
first start -- every output stream the camera server makes has a `DisplayEventReceiver`, which waits for
`SurfaceFlingerAIDL` for ever -- not at boot, since a phone without DRM has `darwin-launcher` start the real one. A camera runs at
least a second, a stop waits two for the same camera, and a close waits for the session to go idle.
`darwin-camerad -l` lists the cameras, `-t [N [SECONDS]]` runs one and keeps its last picture.
Where Android gives no camera (its camera server stopped, or none to give: a Pixel 7's in the GSI said "0 cameras of
use"), every read waits out a camera's start, 15 s, and Darwin's capture device stopping a stream waited for the read
in progress: the capture graph's stop ran out of time and ended cameracaptured (`-[BWGraph
_timedOutWaitingForOperationToCompleteWithDescription:briefReason:offendingNodes:]` from `-[BWGraph stop:]`, and
FigXPC's server timeout). A stop now writes `DARWIN_CAMERA_WAKE` to the device first: the read waiting (or, none
waiting, the next) answers `EAGAIN` at once, and the reader finds itself stopped; the native driver answers it so too.
redwood with its camera server stopped, Camera opened and closed: a stream's stop waited 9.4 to 13.7 s for the read
before, 1 to 2 ms after. Finding no camera, `darwin-camerad` says the state of each of Android's services whose name
has "camera" in it.

redwood, its framework stopped, the stand-ins, the camera server alone: both cameras run, 1920x1440 at 28 and 23
frames a second. Under `darwin-launcher` Darwin's capture device took the back camera's 1920x1440 frames from the kernel; then the
close hung. Qualcomm's CamX tells the display about the camera (`HAL3Module::syncCameraStatusThread`,
`DisplayConfigInterface::SetCameraStatus`) through the composer's `vendor.display.config@2.0::IDisplayConfig`, and
waits for it for ever -- and on a phone whose panel `darwin-launcher` drives through DRM the composer is stopped: the camera
server's watchdog ended it a minute later, and the provider restarted after that waits for the same service at its
start (no cameras until a reboot). Where the composer keeps running it does not arise: shown as a layer of
SurfaceFlinger's (`darwin-launcher -F auto`, the GSI's) on redwood, a camera closed at once and the camera server lived on, and
Darwin's capture device took both cameras' frames. With DRM's panel (`$LOG/display-drm`) it is still so.

Camera.app is on the home screen only where MobileGestalt finds a camera: it looks for the iPhone's ISP node
(`IODeviceTree:/arm-io/isp`, its `camera-rear`), which the launcher writes where `darwin-camerad` runs, as the loader
of a phone of Darwin's own does with `cam=5`. cameracaptured needs Metal (`metal_procs=cameracaptured`, which
`start.sh` gives: Arcturus Engine shows the device only to the processes it names); without it the capture graph's
video filter thumbnail pipeline throws "Output can't be nil" and the daemon aborts at every start of the camera.
redwood, Arcturus Engine: the capture graph runs and takes the back camera's pictures at 26 to 30 frames a second, 17
to 25 ms of the processors each, and the preview on the screen is live: of ten screenshots of it about a second and a
half apart no two are alike.

That they change is not enough: the preview went round old pictures at first, and any two looks at it differed. Its four
or five 828x1792 '420f' surfaces get a new picture from the preview scaler's GPU work 30 times a second; backboardd
samples them as Metal's format 500 through an RGBA8 copy, converted by the processor and made again when the surface's
seed moves, and a GPU's write left the seed where it was (1), so what was on the screen was each surface's first picture,
in turn. A submission that writes a surface now moves its seed (`BoardGPU.cpp`), counted apart from the processors' own
writes, which are what a buffer is taken out of the cache for (`MiniIOSurface.h`, `cpuSeed()`). The conversion, now made
for every picture, left the display at 14 frames a second while it worked pixel by pixel in float; with NEON
(hakios-gsi's `ycbcr_rows.c`) it takes 4.5 ms a picture, and the display shows 30 to 53.

The preview's shape: the Preview Scaler makes the whole frame 828x1792, whatever its own proportions, and Camera's
picture layer showed that over the whole screen, a 3:4 photograph's frame 1.62 times too tall. The picture now goes over
the preview layer's primary capture rect, the part of the screen Camera says is taken (`inject_camera_app.c`), and the
front camera's is mirrored as the stitcher that is passed by would have (`inject_capture.c`). Measured by the points
matched between the camera's frame and a screenshot, photographs and video, both cameras: 2.6 % taller than wide, which
is the panel's own (828x1792 pixels of picture over 1080x2400, all of Darwin's screen), nothing cut off at the sides.
That was the display stretched onto the panel; with the canvas (above) the screen is not stretched, and the preview's
shape has not been measured again.

With the camera open the machine ran short of memory (2304 MB): cameracaptured samples each
of the camera's '420f' frames as Metal's format 540, and Arcturus Engine read each through an RGBA8 copy of its own --
64 of about 8 MB, 507 MB of the GPU's memory, at the camera's first start -- until the kernel ended backboardd for
vm-page shortage. 540 is now read where the frame lies, the GPU's NV12 format with its channels swizzled
(`userland/arcturus/metal/plugin/texture.m`; boot-arg `metal_ycbcr_copy=1` goes back to the copy), the kernel
describing a two-plane surface by its first plane's rows (`BoardGPU.cpp`'s `describePixels()`: CoreVideo's 1654x1240
'420f' says 2516 bytes a row, its planes have 1664). redwood, the same first start from a fresh boot on each: through
the copy jetsam ended 250 processes, 45 of them for vm-page shortage, backboardd and cameracaptured among them; read in
place it ended none; in another such start cameracaptured held 61 MB of the GPU's memory of its own. While the memory
available is below jetsam's threshold for idle processes, the kernel says what holds it every ten seconds at most
(`memory short:`, `gsi/kernel/gsi_start.c`, as a phone's heartbeat does): its memory line, then each GPU client's
buffers, its own counted by size once they pass 64 MB.

## The GNSS receiver

Darwin's GNSS device (`userland/components/location/gnss_device.cpp`, in gpsd) reads `kern.darwin.gnss` once a second while a
session runs, starts and stops sessions with `kern.darwin.gnss_run` and gives the receiver what locationd knows
(`kern.darwin.gnss_inject`). On a phone of its own those are the modem's receiver's (`bsd/dev/board/modem/mpss.c`); here
`mpss.c` is given another source (`sys/board/loc.h`'s `darwin_gnss_set_source()`), Android's: `darwin-launcher` starts
`darwin-gnssd` (`-p` its dex, beside it or in `/system/framework/` if not given; `-P` none) with `app_process`, one end
of a `SOCK_SEQPACKET` socket on fd 3 (`gsi/kernel/gsi_gnss.h`); the kernel (`gsi/drivers/gsi_gnss.c`, `/gsi-gnss`: `fd`)
has the other. `darwin-gnssd` is Java, the half of Android's location service that talks to the vendor's GNSS HAL,
whichever it has. HIDL first: IGnss@1.0 over hwbinder, which every HIDL GNSS HAL serves (the 2.x ones too), its parcels
through the framework's hidden `android.os.HwParcel` (`gsi/daemons/gnssd/stubs/` declares it for the compiler alone), its
callback answering HIDL's own questions (its descriptors, ping) and every call that is not one-way. Else AIDL,
`android.hardware.gnss.IGnss/default` from version 2 (Android 13's vendors on; version 1 has no sessions and comes with
a HIDL 2.1 HAL): calls by transaction number in `IGnss.aidl`'s order, which only grows at its end (`setCallback` 1,
`start` 14, `stop` 15, `injectTime` 16, `injectLocation` 17, `setPositionMode` 20, `startSvStatus` 23 from version 3),
stable AIDL's parcelables (a non-null mark, their size, their fields), and a callback marked VINTF-stable as a
`@VintfStability` stub marks itself -- the vendor's HAL may not call it otherwise. It sets the callback, starts a session
(standalone, a fix a second) when gpsd does, stops it a minute after gpsd stops one (locationd's sessions are seconds
long; a receiver stopped between them never gets the satellites), answers the HAL's requests for the time and passes
on locationd's position (`injectLocation`). Each fix and the satellites used and in view go to the kernel; a read of
`kern.darwin.gnss` gives the last fix while it is at most 3 s old. The HAL calls the callback back from its own
domain: `darwin.cil` allows `hal_gnss_server` to call `darwin`. A phone with neither HAL: `darwin-gnssd` says so and
the kernel answers `ENODEV`, as for a phone without a receiver. The HALs start with the GSI, beside darwin-launcher: one the
device's manifest declares is waited for (HIDL's `getService` with retry, AIDL's 30 s at most) -- asked once, at 3 s
after the boot, redwood's Sensors HAL was not there yet (it registers after finding its sensors). `darwin-gnssd -t [SECONDS]` runs a session by hand (as
root, Android's framework stopped: the HAL has one callback, and system_server's would be replaced).

redwood (HIDL 2.1): the callback is set, gpsd's sessions start and stop the HAL's, Maps shows the position (with
Location Services on, which a new `/var` has off); indoors the receiver saw no satellite in minutes, so a fix of its own
is not seen yet. The AIDL half has had no AIDL GNSS HAL to run against (redwood has HIDL only); its mechanics did run
against redwood's AIDL vibrator HAL, the same way (a VINTF-marked callback in `IVibrator.on()`, which the vendor's HAL
called back), and its GNSS parcels are AOSP's frozen `android.hardware.gnss` versions 2 to 4.

## Bluetooth

Darwin's bluetoothd talks HCI, in H4 packets, to what `bsd/dev/board/bluetooth/bt_host.c` makes -- the service `bluetooth`, the
kernel control `com.apple.uart.sk.bluetooth` and its Skywalk pipe -- for a controller's driver (`sys/board/bt.h`), and
on the way answers or changes what a controller other than Broadcom's or Apple's does not answer as bluetoothd wants
(`bt_hci.h`). On redwood natively the controller is the WCN6750 on a UART, which the kernel boots
(`bt_wcn6750.c`, `bt=2`). Here it is Android's: `darwin-launcher` starts `darwin-btd` (`-b` its dex, found as gnssd's; `-B` none)
with `app_process`, one end of a `SOCK_SEQPACKET` socket on fd 3 (`gsi/kernel/gsi_bt.h`), and the kernel
(`gsi/drivers/gsi_bt.c`, `/gsi-bt`: `fd`) is `bt_host.c`'s controller. `darwin-btd` takes the place of Android's
Bluetooth stack, which the GSI does not run, at the vendor's Bluetooth HAL -- which powers the controller, loads its
firmware and keeps its transport: AIDL `android.hardware.bluetooth.IBluetoothHci/default` where the manifest declares
it (Android 14's vendors on; transaction numbers in `IBluetoothHci.aidl`'s order, a VINTF-marked callback), else
HIDL `IBluetoothHci@1.0`, which the 1.1 HALs serve too (ISO data, LE Audio's, is not carried there). It initialises
the HAL, says to the kernel whether that came through (`GSI_BT_HELLO`), and carries the packets: an H4 packet a message,
its type first, to `sendHciCommand`, `sendAclData`, `sendScoData` or `sendIsoData`; what the callback is given back
with its type before it. A thread of Linux's in the kernel waits on the socket and puts the packets in a ring, and the
first processor's interrupt (`GSI_IRQ_BT`) wakes `bt_host.c`'s thread in the controller's receive; only once the HAL
has the controller is it handed to Darwin (`board_bt_start()`) and `kern.darwin.bt_state` 2 -- what BlueTool's
stand-in (`userland/darwin/userland/inject_bluetool.c`) answers bluetoothd's "boot" by, now set by whichever controller's
driver there is (`board_bt_set_state()`). The address bluetoothd is given is the machine's
(`/chosen mac-address-bluetooth0`), as on redwood natively: bluetoothd's Broadcom command that would write it into the
controller is answered here, and the controller keeps its own. The HAL calls the callback back from its own domain:
`darwin.cil` allows `hal_bluetooth_server` to call `darwin`. `darwin-btd -t` (as root, with Android's Bluetooth off)
initialises the HAL, resets the controller and asks its version and address.

redwood (HIDL 1.0): in the GSI the HAL takes the controller about a second after it is asked, bluetoothd brings it up
through BlueTool's stand-in, Settings' switch turns it on and off and the search for devices runs (300 packets to the
controller and 350 from it in the first minutes, none dropped); pairing has not been tried yet. With `-t` on redwood's
Android (Bluetooth off): the HAL initialised in 21 ms; the controller answered the reset, its version (HCI 11,
manufacturer 29: Qualcomm) and its address.

## The Wi-Fi

On a phone of its own the kernel drives the radio's chip and is the station itself (`bsd/dev/board/net/wifi.c`, `lx.c`:
the firmware, 802.11, WPA). Here the chip is Android's, as are its driver, the firmware loading, the regulatory
domain and, on every vendor, a different HAL: what is the same on all of them is Linux's `nl80211` interface
(`wlan0`) and the vendor's `wpa_supplicant`, which every Android has for its framework. So:

- `darwin-launcher` starts `darwin-wifid` (`-w`; beside it if not given, `-W` none) with one end of a `SOCK_SEQPACKET`
  socket on its descriptor 3 and gives the kernel the other (`/gsi-wifi`: `fd`) at once: the radio takes seconds
  to come up, and `darwin-wifid` says when it has.
- `darwin-wifid` brings the radio up: the AIDL Wi-Fi HAL (`android.hardware.wifi.IWifi/default`, through the
  system's `libbinder_ndk`): `start()`, the chip, its station interface (made in a mode that has one, if there is
  none yet); without the HAL an interface of `/sys/class/net` with a `phy80211` (`wlan0` first), or the old
  character devices (`/dev/wlan` "ON", MediaTek's `/dev/wmtWifi` "1"). It keeps Linux off the interface (no IPv6,
  no router advertisements, no forwarding, no GRO) and brings it up.
- It runs the vendor's `wpa_supplicant` (`/vendor/bin/hw/`) on that interface alone, with a configuration of its
  own in `/dev/darwin-wifi` (no networks; country from `ro.boot.wificountrycode`), and speaks to it on its control
  socket there: `SCAN`, `BSS`, `ADD_NETWORK`/`SELECT_NETWORK` (open, or a passphrase as WPA2 and WPA3 at once:
  `WPA-PSK WPA-PSK-SHA256 SAE`), `SIGNAL_POLL`, `GET_CAPABILITY freq`, and its events. Android's
  `wpa_supplicant` makes itself the `wifi` user as it starts, so `/dev/darwin-wifi` is that user's.
- The kernel (`gsi_wifi.c`) has a thread of Linux's that reads the socket and a packet socket on the interface
  (`ETH_P_ALL`, its own frames and EAPOL left out: the keys are the `wpa_supplicant`'s), puts both into rings and
  raises `GSI_IRQ_WIFI`; a thread of the kernel's hands the frames to `en0` (`darwin_net_input()`) and the
  answers to whoever asked. Once the radio is up `en0` is attached (`darwin_net_attach()`, the interface's
  address) and the station is `sta.c`'s (`darwin_sta_attach()`): Darwin's `wifid` scans, joins and leaves through
  `apple80211` as on the phones, the kernel asks `darwin-wifid` (`gsi/kernel/gsi_wifi.h`), and iOS does DHCP and
  everything above Ethernet itself. Frames `en0` sends go out on the packet socket.
- The country the radio keeps to is the radio's own as Linux has it for its wiphy (`nl80211`'s `GET_REG`, what
  `iw reg get` shows for a self-managed radio: the one Android's Wi-Fi set last); "00", the world's, when it has none.
  Darwin's `wifid` reads it (`COUNTRY_CODE`) and sets its own locale's back: that is kept and read back, and
  `darwin-wifid` asks the radio for it (`GSI_WIFI_COUNTRY`: the `wpa_supplicant`'s `DRIVER COUNTRY`, else `SET country`).
  With no country at all `wifid` made Settings' scans without its scan manager and set its locale again every few
  seconds.

A network to be joined whenever the radio is on is the second line of a file named by `-n` or
`DARWIN_WIFI_NETWORK` (its name on the first): `start.sh` gives `/data/local/tmp/darwin/wifi-network` when it
is there, and moves there (root's alone) one adb's shell wrote into `/data/local/tmp/darwin-wifi.txt`. `darwin-wifid -t [-n FILE]` on the phone's own Android, as root and with Android's Wi-Fi off, brings the
radio up, scans and joins. redwood (WCN6750): the HAL (`start()` in 0-2 ms, `wlan0` already there), 38 channels;
a WPA2 network at 5260 MHz joined, -46 dBm, 866 Mbit/s over 80 MHz; DHCP gives en0 its address (the console says
which: "gsi-wifi: DHCP gave en0 ..."), the status bar and Settings' Wi-Fi page show the network joined, and the page's
"Other Networks" fills from the beacon cache a few seconds after it opens. Not in the first minutes after a boot:
`wifid`'s manager starts ("WiFiManager started") only once `locationd` answers it, which takes 2 to 3 minutes while
the whole system starts (4 processors busy throughout); until then the page has no list, and its switch can read off.

Android's `wpa_supplicant` sends "CTRL-EVENT-CONNECTED - connection to ... completed (auth)" on every
`SIGNAL_POLL`; it writes no pid file unless it is a daemon, and loses `PR_SET_PDEATHSIG` when it becomes the
`wifi` user: `darwin-wifid` stops it itself however it ends, and stops one a killed run left behind (found by its
configuration in `/proc`) before it starts its own.

## The battery

`gsi_battery.c` reads Linux's power supply class every 5 s -- the supply of type `Battery` (`battery` first), and
the chargers' (`USB*`, `Mains`, `Wireless` with an `online`) -- and hands it to the battery's driver
(`darwin_battery_report()`, `bsd/dev/board/power/battery.c`): the charge and the voltage, the current (its sign made
right by the status where a vendor's is the other way), the temperature, the status, the capacities and cycles, and
what charges it. Darwin's `IOPMPowerSource` and the status bar take it from there. `gsi_battery=0` among the
boot-args leaves it out. redwood: `battery` and `usb`, 3661 mAh.

## Heat

Android holds a phone back by how warm its skin and board are, through a daemon of the vendor's: redwood's
`mi_thermald` had the big cores at 1651 and 1862 of 2400 MHz and the GPU at 450 of 550 MHz with the board at 41-44 C,
through the kernel's cooling devices (`thermal-cpufreq-*`, `thermal-cluster-*`, `cpu-hotplug*`, `thermal-devfreq-*`;
its own interface for the processors, `thermal_message/cpu_limits`, sets the same devices). Darwin on a phone of its own
holds it back by the SoC's own sensors, from 70 C (`bsd/dev/board/power/thermal.c`, `thermal=2`), and the SoC's limits
hardware has the last word. Here so does the launcher: a process of its own (`darwin-launcher --thermal`, `gsi/host/thermal.c`)

- stops init's services that run and have `thermal` in their name, not a HAL's and not a Pixel's
  `vendor.thermal.symlinks` (the one-shot after which alone init starts the thermal HAL: stopped as darwin-launcher started, it never
  finished, and no `IThermal` came all boot -- the USB HAL's main thread waiting for it) (`ctl.stop`), and gives back what they
  left held back: the cooling devices of the processors and the GPU (state 0; the kernel's own thermal zones, which use
  them too -- redwood: at 95 and 100 C, the battery's current limits -- raise them again as they see fit), the cores
  taken offline, and on a Xiaomi kernel `thermal_message/cpu_limits`, a request of its own for each core that outlives
  the daemon's stop (the big cores stayed at 1651 and 1862 MHz from one run of Android's to the next of ours). "cpuN F"
  there holds core N three rows of its table above F, and a row past the top is not taken: tried from the top row down,
  four at most, until the group is at its top;
- reads the SoC's sensors each second (the thermal zones of its cores, GPU, DSP, memory, video, camera, modem
  subsystem and always-on block -- 27 on redwood -- not the thermistors of the board, the battery or the skin), and
  with native Darwin's arithmetic (`bsd/dev/board/power/thermal_core.h`) holds every cpufreq policy back a row of its table
  a second at or above 70 C, gives a row back a second at or below 62 C, and all the way to its floor at once at 95 C,
  through `scaling_max_freq`; the floor is the first row at 45 % of the policy's top speed or at 1 GHz, whichever is
  more (redwood: 1152, 1228 and 1324 MHz, the rows of native Darwin's board file). The panel's light is held to 60 %
  of what Darwin asks (its slider, its automatic brightness) when every policy is at its floor;
- and when darwin-launcher ends -- however: it waits on a pipe darwin-launcher holds the other end of -- gives it all back: the limits at the
  top, the light, the daemons started again.

On a warm redwood (the SoC at 62-68 C when a run began, the battery at 43-44 C) Android's kept the big cores at 1651
and 1862 MHz, then 1517 and 1766, and the GPU at 315 MHz; this kept them at the top until 70 C, then one to three rows
down (1324, 1900 and 2035 MHz at the third), the GPU at 550 MHz. Three runs of each, Control Center opened and closed
and the home screen's pages turned: frame rates from 24 to 54 a second either way, too scattered on a phone that warm
to say which is faster.

Boot-args, as native Darwin has them: `thermal=0` Android's own, nothing stopped (`start.sh`: `$LOG/thermal-android`);
`thermal=1` the daemons stopped, nothing held back but by the kernel's own zones and the SoC's hardware (native
Darwin's default); `thermal=2` (the default here) as above; `th_trip=N th_clear=N th_critical=N` in tenths of a degree,
`th_period_ms=N`. The log: `darwin-launcher: thermal: ... held back N of M, MHz ...` at each step, the hottest each minute.

## Who the machine is

Darwin's MobileGestalt answers from the device tree: the iPhone's model, its product properties, the display's
size and scale, and this unit's serial number, ECID and addresses. The launcher writes the same nodes the phones'
loader does (`boot/loader/src/run.c`): the iPhone from `-I` (`identity_given.c`, the blob `mkidentity.py --blob`
makes from an IPSW's device tree), the unit from a 64-bit seed (`unit.c`): `identity=` among the boot-args, else
the Android's serial number (`ro.serialno`), else a random one.

## The GSI

`gsi/build.sh` makes a system image DSU installs (DSU Sideloader, or `gsi_tool install`): Google's Android GSI
(`aosp_arm64`, of the release the phone's vendor is, or newer) with the machine in `/system/darwin`. How it is built, a
layer at a time, and what each layer needs is [gsi.md](gsi.md); this is what the image does on a phone.

- init starts `darwin.rc`'s service on `boot`, after `init.rc`'s own (whose `class_start hal` starts the vendor's
  composer, which darwin-launcher then stops): `start.sh` runs darwin-launcher with the panel, the touch screen and the keys, and its console
  goes to `/data/local/tmp/darwin/console.log` (`adb shell` reads it: adb needs no key, the bootloader being
  unlocked). The system powering off powers the phone off.
- Android's framework never starts: the zygote's `init.zygote*.rc` are empty, SurfaceFlinger's and the boot
  animation's are gone. darwin-launcher stops the vendor's composer itself (a service with "composer" or "hwc" in its name,
  through init's `ctl.stop`) before it takes the panel, and turns the backlight on.
- No Android networking either: `bpfloader` (the Tethering module's `netbpfload`, which in Android 17 wants Linux
  5.10 and reboots the phone on an older kernel) and `netd` are not started, nor what waits for them
  (`netbpfload.rc`). The GSI's `init.vndk-nodef.rc`, which reboots to the bootloader when `ro.vndk.version` is not
  set, is empty.
- APEXes whose payload is EROFS with more than LZ4_0PADDING (big pclusters and on: Linux 5.13 and later) are left
  out: on an older kernel they do not mount, and `apexd-bootstrap` failing reboots the phone. In Android 17's GSI
  that is `com.android.virt` (Android's VMs). mkgsi.sh stops if such an APEX is one the system needs (runtime,
  i18n, tzdata, adbd).
- The kernel's log goes to `/metadata/darwin/boot.log` (`boot.log.1`: the boot before; 1 MB each) from before
  `apexd-bootstrap` on, the whole boot: `klog -f` (`klog.c`), the service `darwin-kmsg`, which mkgsi.sh has
  `init.rc` start. A phone that does not boot the GSI says why there, read afterwards from its own system as root
  (/metadata outlives the reboot; in the GSI, adb is not root). While it runs, what processes write to `/dev/kmsg`
  is not rate-limited: apexd and init say why a boot fails there, before logd.
- The time of day: Android's framework sets Linux's clock at every boot, and none runs here; on many phones
  (Qualcomm's) Linux's clock is then the RTC's, which counts from anywhere. darwin-launcher keeps the time itself
  (`gsi/host/clock.c`): `/metadata/darwin/clock` holds the time of day less the RTC's and the latest time known.
  At the start, Linux's time if it is plausible (not before darwin-launcher was built, before DSU's installation -- the newest file
  of `/metadata/gsi` -- or before the latest time known); else the RTC's plus the offset kept; else the latest of
  those. When Darwin sets the time (timed, or Settings by hand), the kernel sets Linux's clock (`gsi_set_time()`), and
  darwin-launcher keeps it.
- iOS's data, `/private/var`, is kept as on Darwin's phones (`var_apfs=1`, `userland/init/init.c`): an APFS volume the
  kernel writes itself (`bsd/miscfs/apfs/apfs_rw.c`: a commit a second after a change, at every `fsync` and at a shutdown).
  Here it is a file of the GSI's `/data`, `/data/darwin/var.apfs`, root's alone, which `start.sh` makes at the first
  boot and gives darwin-launcher as `-D var:ufs_darwin_var=FILE`: init finds `/dev/ufs_darwin_var` as on a phone and, while the
  file holds no container, writes the empty volume the small image carries (`etc/var-apfs.tmpl`, which `mkroot.sh`
  makes at `VAR_MB`, 3072). The keychain is kept with the rest, as on the phones. Only one darwin-launcher writes it: a disk given
  with `-D` is taken under an exclusive lock (`flock`, `add_disk()` in `gsi/host/launcher.c`), and a darwin-launcher started
  while another still has the file -- a restart a few seconds after a kill, while the last commits -- waits up to 60 s
  for that one to end, then gives up rather than write beside it. A volume restarted that way without the lock (a test
  phone, kill and start 3 s apart) had all three of its trees end in blocks that held other nodes of later
  transactions -- what two writers taking the same free blocks make -- and was not mounted to be written again:
  `/private/var` was in memory from then on. Before a commit the kernel also reads the container's checkpoint ring
  again and writes nothing (`EBUSY`) when a newer superblock than its own is there; a tree's node read from the flash
  must have a good checksum and be the node its parent names, or the operation fails with `EIO` instead of building on
  what was written over it (`bsd/miscfs/apfs/apfs_bt.c`, `apfs_w_read_obj()`). Without room for `VAR_MB` and
  256 MB more, or with `/data/local/tmp/darwin/var-in-memory`, `/private/var` is in memory and new at every boot;
  `/data/local/tmp/darwin/var-anew` has the next boot begin it anew. On redwood a
  boot after the first shows the lock screen 63 s after darwin-launcher starts; in memory every boot was a first one, lsd
  seeding LaunchServices' database and the daemons setting themselves up for minutes.
  A new volume starts with the files of ours the small image carries (`etc/var.skel`'s, from
  `userland/userland/var`), among them Location Services on -- `LocationServicesEnabledIn8.0` in mobile's
  `com.apple.locationd`, where Settings' switch writes it: off, Maps, the Camera's places and the Weather asked for
  it to be switched on first. `mkroot.sh` puts in those a tree made before them lacks; init writes each only where the
  volume has none, so a choice made since stays.
  The file is as big as the room DSU's userdata has, 1 GB (`VAR_KEEP_MB`) left for the GSI's own and `VAR_MB` at
  least -- the userdata size given to DSU Sideloader or `dsuput -u` is what iOS has -- and its blocks are had when it
  is made (`fallocate`): what iOS writes has its room on the flash whatever else fills `/data` (sparse, `VAR_MB`, where
  that is refused). The kernel grows the container to its device as it mounts it (`apfs_w_grow`, `rw_grow`): the
  last chunk filled, chunks added, all free, with their chunk-info blocks, the counts and the free queues' limits
  those of a container made that size, and the internal pool -- three blocks a chunk, which must hold every chunk's
  bitmap -- moved whole to the start of what is added, the old one freed; one transaction, the old size the live one
  until its superblock is down. A userdata with room for `VAR_GROW_MB` (512) more later -- a bigger one DSU kept, or
  `dsuput -g` made bigger where it is -- has `start.sh` make the file bigger at the next start, and the container
  follows: iOS's data stays. On redwood a
  volume iOS had used (3 GB, 41 orphans) grew to 7 GB at a mount, then to 9 GB at the next, iOS beginning on it each
  time, and apfsck found it whole after each; on the host, apfs-wtest `grow` and `fill` (every block of a volume
  grown from 3 to 40 GB taken and given back, twice) with apfsck after every step.
  A volume of more than about 16 GB has more chunks than its internal pool's free queue may take in one commit (the
  queue's node limit is newfs_apfs's, one node up to 47 GB, and apfsck holds to it): the writer counts the bitmaps and
  chunk-info blocks the commit will move, commits before the queue would pass the limit, and gives freed blocks back
  to the bitmaps only as far as there is room (`fq_flush`). Without that, a commit after every block of such a volume
  had been taken failed (`a free queue past its node limit`); with it, at most 127 moves a commit, against 142.
  iOS fills the 3 GB in a few hundred runs: dirs_cleaner's trash of each run's `/tmp` and the like (850 MB after
  264 runs), a speech model of Siri's it downloads (650 MB), its logs (470 MB). A volume filled to its last blocks
  could not be mounted read-write any more (the purge of the orphans a killed run leaves could not commit), and
  every boot was a first one in memory again. The writer keeps room now (`bsd/miscfs/apfs/apfs_rw.c`, "Room"): what makes
  the volume hold more stops 1 % short of full (8 to 64 MB; root's goes on to the last 2 MB, as iOS's boot tasks
  are root's and one that cannot write is launchd's panic), counting what writes have been promised before their
  pages take it; removals and renames go on; statfs says what is left; and a volume found with less than the 1 % at
  the mount has dirs_cleaner's trash emptied before iOS has it (a full one: 11930 names, 870 MB back).
  The volume's fsid, which `stat()` gives as `st_dev`, is its disk's device number, as the read-only mounts' and
  APFS's own are. `vfs_getnewfsid()`'s, which it had, is `makedev(nblkdev + the type's number, n)`, and APFS's number
  makes that 0x8b000002: an `st_dev` below 0 for all of `/private/var`, which FileProvider takes for none --
  ResolverService checks its user's home and ended at its every start ("lstat succeeded but st_dev is invalid.").
  The page cache's reads and writes go from the pages where they lie (`gsi/drivers/gsi_disk.c`): a `preadv` or
  `pwritev` over the physical aperture, the UPL's pages as a controller's DMA would take them. They were mapped into
  the kernel first (`buf_map()`), a `mmap` of Linux's for each page and another to take it out -- and a mapping of
  the kernel's pmap that may write marks its page modified (`pmap_enter()`), which the commit of a page pushed in
  place (`msync`'s clean in place, what each of the volume's commits does to every file) leaves set. So every page
  a commit had pushed was dirty again after it and went out again at the next commit, a second later, for as long
  as the run lasted: on redwood at rest, 439 of the volume's requests a second 11 minutes after boot, and 337 a
  second in a run some hours old, where the commits were 58 % of darwin-launcher's cycles and the mappings a third of them.
  From the pages where they lie: 0.6 to 5 requests a second at rest, and an 8 MB file written once is 139
  requests, after which the volume goes back to that.
- Ways in. adb's shell is root's: `mkgsi.sh` sets `ro.secure=0`, so adbd keeps root and moves to its
  `root_seclabel`, `su`, which a user build's policy declares and gives nothing -- `darwin.cil` lets adbd move there
  and makes `su` permissive. Darwin has the SSH server of Darwin's phones (dropbear, `userland/darwin/userland/ssh.sh`) where
  the small image's tree has its keys (`etc/ssh`): `mkroot.sh` puts it among the jobs, keys only, on port 22 of the
  address the phone's Wi-Fi gives Darwin (`ssh root@ADDRESS`; `scp -O`; the shell is mksh, with no PATH: the
  package manager's tools are in `/var/jb/usr/bin`). The package manager, Sileo, is the system image's (`/jb`, which
  init grafts on `/var/jb`); its `prep.sh`, among the jobs too, registers the prefix's applications and puts
  "firmware" into dpkg's database. A tree holds this machine's keys and `fw/network` (a Wi-Fi network's name and
  passphrase, which the GSI does not use: its Wi-Fi is Android's): `SHARE=1 mkroot.sh` leaves both out of an image
  that is going to somebody else. `/data/local/tmp/darwin/bootargs`, as root: more of the kernel's arguments, read
  before each run (`start.sh`), for a test.
- SELinux: darwin-launcher and the system it runs are in the domain `darwin` (`darwin.cil`, added to `plat_sepolicy.cil`),
  which is permissive: XNU is that system's boundary. Its permissiveness lets through what it does, not what a
  confined domain does to it: the kernel asks whether a service manager may pass it a binder. servicemanager may;
  hwservicemanager only by `darwin.cil`'s rule -- without it a HIDL `getService` fails (`FAILED_TRANSACTION`): on
  redwood's GSI darwin-sfshow's buffers lost the graphics allocator, Android's libui aborted it ("Failed to load
  matching allocator for mapper version 4", the panel dark), and the HIDL GNSS HAL was not found. (The test of
  each daemon as root on Android's own system does not see that.) init compiles the policy at boot with the vendor's; a
  vendor's policy can name types only its own system declares (a ROM's `system_ext`), which stops the compiler and
  the boot. `/system/bin/secilc` is `secilc.c` for that: it runs Android's (`secilc.aosp`) and leaves out each
  statement it cannot resolve, saying so in the kernel's log. redwood's vendor has three:
  `(typepermissive graphicsengine)` and two rules for `vendor_perf_service`.
- The image is signed again: a hashtree footer under `AVB_KEY` (an RSA key; one is made for the build if none is
  given), with the build properties of Google's. First-stage init mounts a DSU's system with the vbmeta in its footer;
  an unlocked bootloader takes any key, but an image without a footer does not mount where verity is on.
- The disk images go into the image first and its size grows in steps of 512 MB: a new kernel or darwin-launcher changes a few
  blocks of it, not where the rest is, and an installed image is brought up to date with what changed (below).

What a phone needs: an unlocked bootloader; DSU, which needs `/data` on device-mapper (metadata encryption, as stock
firmware has since Android 11) -- else `dsuput` (below); a vendor of Android 12 or newer (the GSI's mapping files:
31.0 .. 202604); Linux 5.4 or newer (redwood's is 5.4; darwin-launcher and the kernel themselves run on 4.4 and later,
[below](#armv80)), 5.13 or newer on processors with pointer authentication;
ARMv8.2 processors (Cortex-A55/A75 and newer), or ARMv8.0's, slower ([below](#armv80)); a panel through DRM, else a
layer of SurfaceFlinger's (any phone's Android has it), else an fbdev framebuffer of 16, 24 or 32 bits a pixel (not an
Exynos's); the image's 9 GB and DSU's userdata free on `/data`.

### A phone nobody has a shell on

`DARWIN_DEBUG=1 gsi/image/mkgsi.sh ...` makes an image for a phone someone else tries and reports back on, without
root (not for a release): `klog -s -p -m` (`klog.c`) as `darwin-kmsg`.

- The kernel's log is on the panel (`gsi/host/screen.c`, the 8x16 font of Darwin's console, 60 columns or more)
  from the moment the DRM device is there, early in the boot: what init does (the action it is in, in the title), its
  failures in red. It lets the panel go when the vendor's composer starts and when darwin-launcher takes it (darwin-launcher says so in the
  kernel's log first: "darwin: darwin-launcher takes the panel"), and takes it back when init reboots the phone, with why, in red,
  until init kills it (3 s on redwood). A film of the screen from power-on shows it.
- `/data/local/tmp/darwin/boot.log`, a copy adb's shell reads, once `/data` is there: `adb pull /data/local/tmp/darwin`
  takes it with darwin-launcher's consoles.
- Into pstore at the reboot (`printk.always_kmsg_dump`), and every message to the consoles when none of them is a serial
  line: `adb bugreport` from the phone's own system takes pstore's, no root needed -- where the phone keeps it
  (redwood's ramoops does not).
- `/metadata/darwin/boot.log` as always, for root.

darwin-launcher checks the phone before anything else, in every image: on processors with pointer authentication a Linux that lets
a process turn its keys off; it says Linux's version, processors, memory, page size, whether the processors have
ARMv8.1's atomics (LSE), whether Linux answers their ID registers and pointer authentication (`darwin-launcher: this phone: ...`);
a phone without what it must have has it said on the panel, and darwin-launcher stays for it to be read.

### Without gsid: dsuput

gsid maps its images through device-mapper on `/data` and refuses a `/data` that is not on it (redwood's firmware:
"Cannot map image: /data must be mounted on top of device-mapper"). First-stage init does not need that: it maps
DSU's images from `/metadata/gsi/dsu` itself. `dsuput` (`dsuput.c`, run as root on the phone's own system) writes
what gsid would, through the file system -- on an unencrypted `/data` the same bytes on the disk. `gsi/install.sh`
([gsi.md](gsi.md#onto-a-phone)) looks at the phone first and then does this:

```
adb push OUT/dsuput /data/local/tmp/
adb shell -T '/data/local/tmp/dsuput - SIZE' < darwin-gsi.img     # (or dsuput IMAGE; -u MB: DSU's userdata, 4096)
adb reboot                                                          # the GSI, once; the next boot is the phone's own
adb shell /data/local/tmp/dsuput -e                                 # the GSI once more (extents checked again)
adb shell /data/local/tmp/dsuput -g 12288                           # its userdata made that big, iOS's data kept
adb shell /data/local/tmp/dsuput -r                                 # all of it removed
```

The images are `/data/gsi/dsu/{system,userdata}_gsi.img.0000`, pinned (f2fs) and allocated whole; their extents (FIEMAP)
go into `/metadata/gsi/dsu/dsu/lp_metadata` (liblp's format, the userdata partition as its block device), and what is
read back from the raw partition at them must be what was written (SHA-256), before `install_status` makes the next
boot take them. An image installed this way is brought up to date with the 4 MB pieces that differ, written in place
(`dd ... seek= conv=notrunc` into `system_gsi.img.0000`; a pinned file's blocks stay where they are), the file's
SHA-256 then checked against the image's, and `dsuput -e`.

`dsuput -g MB` makes the userdata bigger where it is, for iOS's room, without putting the GSI again. Nothing changes
until all is found as it must be: the images' files where `lp_metadata` says, the file system the GSI made in it --
an f2fs whose newest checkpoint is an unmount's (data fsync'd after a checkpoint is found again only by the kernel's
next mount, and `resize.f2fs` does not keep it; a GSI ended without unmounting `/data` is started and rebooted once
first) and that `fsck.f2fs --dry-run` finds whole, or an ext4 `e2fsck -f -y` checks -- and the room on `/data`. Then
the file is allocated further, pinned as it was; what is added is written with zeros and read back as zeros from the
raw partition at its new extents, the old extents must be where they were, and `lp_metadata` is replaced whole by one
with the new extents (written beside it and renamed); last `resize.f2fs` (`resize2fs`) grows the file system to the
file and `fsck.f2fs --dry-run` (`e2fsck -f -n`) checks it. Up to the new `lp_metadata` the GSI boots as it was; after
it with the new size, its file system the old size until resized, and the same `dsuput -g` again finishes that part.
`resize.f2fs` is called with no flag and "y" on its input: f2fs-tools after 1.16.0 (redwood's) ask before resizing and
skip the question with `-F`, which Android 12's `resize.f2fs` does not know (its `-f` forces) and Android 10's takes no
flag of the kind. The resizer rewrites the file system's own blocks in place, so a copy of `userdata_gsi.img.0000`
first is wise where iOS's data matters. On redwood: 4096 MB to 12288 in 53 s, the f2fs 4096 MB to 12288, `fsck.f2fs`
clean after; at the next start `start.sh` made the data volume's file 3072 MB to 10444 and the kernel grew the
container in it from 786432 blocks to 2673664, iOS's data kept (`df` in iOS: 10.2 GB, 7.6 GB of it free);
`system_gsi`'s extents in the new `lp_metadata` the same as in the old, `userdata_gsi`'s old 68 the first of its 430.
The ext4 path was tried only by hand, with the same commands on a 64 MB image made 128.

## ARMv8.0

The phones of Cortex-A53s, A72s and A73s (the Snapdragon 625 to 835, Helio P and G of their years) lack what ARMv8.1
and ARMv8.2 added, and iOS 27's shared cache has it all over: in its code about 1.09 million LSE atomics (CAS, LDADD,
SWP and the rest: every lock, every reference count), 165 thousand LDAPRs, 78 thousand half-precision instructions
(libBNNS, VideoToolbox, CoreGraphics, vImage, QuartzCore ...), 25 thousand of FCMA (libBLAS's complex arithmetic),
about a thousand each of the dot product, BF16, SHA-512 and JavaScript's FJCVTZS, 700 of I8MM, 550 of SHA-3 and 180
of RDM. Done so far:

- The system's LSE and RCpc instructions (CAS, CASP, LDADD .. LDUMIN, SWP, LDAPR, LDAPUR*, STLUR*) are done by the stub
  when they trap (`gsi/stub/a64v80.h`, from its `SIGILL` handler): decoded, made with the compiler's atomics of the
  same order (a load- and store-exclusive pair each), the result in the thread's registers, on to the next instruction.
  A fault of the access is the instruction's: the handler of `SIGSEGV` finds the emulation armed for the thread, takes
  it back to where it began (`a64v80_unwind`) and the kernel gets the fault as the instruction's, which it pages in
  and retries. A signal's cost each: on redwood about 1 us on its Cortex-A78 and 3 us on its A55, against 7 to 35 ns
  for the instruction itself, which only the code rewritten makes up for (below).
- The half-precision arithmetic (FEAT_FP16: scalar, vector, by element, pairwise and across the lanes, the conversions,
  FRECPE and the rest) and FMLAL/FMLSL (FEAT_FHM) are done by the stub too, after the atomics (`gsi/stub/a64fp16.h`),
  on the single- and double-precision instructions ARMv8.0 has: each half widened bit for bit (a signalling NaN stays
  one), so that the processor's own instruction picks the NaN and raises the flags, and its result narrowed under the
  thread's FPCR (rounding mode, DN, FZ16). The fused ones (FMLA, FMADD, FRECPS, FRSQRTS) are computed in double rounded
  to odd and so rounded once, as the processor's are; FRECPE, FRSQRTE and FRECPX are ARM's pseudocode on integers.
  Every register after one, FPSR's flags and NZCV too, is what a processor with them gives (`tests/a64simd_test.c`,
  against QEMU's at random encodings, operands and FPCRs).
- FCMA (FCADD, FCMLA), the dot product (SDOT, UDOT), RDM (SQRDMLAH, SQRDMLSH), SHA-512 and SHA-3 likewise
  (`gsi/stub/a64simd.h`): every Apple processor iOS 27 runs on has them. FCMA's lanes are the processor's own
  single- and double-precision additions and fused multiply-adds under the thread's FPCR (a half's as above), the rest
  integers as the ARM ARM has them. Of the SIMD and FP instructions in the cache's code that ARMv8.0 lacks (some 109
  thousand places) the two take all but 3 thousand: FJCVTZS, and BF16 and the int8 matrix multiplications (I8MM),
  which Apple's processors have from the A15 on.
- FJCVTZS (JavaScript's double to int32: 991 places in JavaScriptCore, 139 in WebCore) is WebKit's JSValue of a double,
  asked of no processor, and the Cortex-A55 and A78 lack it too. The kernel did it (`osfmk/arm64/a64emu.c`, from the
  undefined instruction the stub passed on), a trip to it and back each; the stub does it now (`a64simd.h`, with the
  FPSR's flags the kernel's leaves out), checked against QEMU's as the rest. On redwood a script of doubles
  (`userland/userland/src/js_test.c`, its answers checked against another engine's) took 2.0, 2.6 and 17 s with the
  kernel's and 1.4, 1.1 and 0.9 s with the stub's, at the end of a boot. The cache's FJCVTZS are now trampolines as its
  atomics are (below): the same script, three starts each alternated, 1.10 to 1.19 s with the trampolines off
  (`gsi_lse=0`: the stub's traps) and 0.54, 0.12 and 0.15 s with them; under QEMU's Cortex-A53s, where a trap costs
  far more, 601 s before and 2.9 s after. What is left of the cache's later instructions
  (`ID_AA64ISAR1`'s BF16 and I8MM: libBNNS, HybridDatabase, the AV1 encoder, WebCore; CSSC's minimum and maximum in
  libBNNS; SME's streaming code in libBLAS, libLAPACK and libBNNS) is in libraries that choose their code by what the
  processor has; on redwood, whose cores lack all of it as well, no process has ended on one.
- The kernel is built without them (`-march=armv8.2-a+nolse -moutline-atomics`, `makedefs/build.sh` for `GSI`): each atomic
  is a call of `gsi/kernel/gsi_atomics.s`, which takes the LSE instruction where the processors have it
  (`__aarch64_have_lse_atomics`, from the launcher's `AT_HWCAP`, `gsi_boot.hwcap`) and its load- and store-exclusive
  loop where not. On redwood the kernel with the calls is as fast as the one with the instructions inline: Control
  Center's frames 62 to 78 a second with either, the shader warm-up 7.1 to 8.0 s with either (five starts each,
  alternated).
- Linux before 4.11 does not answer a process's MRS of the processors' ID registers (`ID_AA64ISAR0_EL1` and the rest:
  what `commpage.c` tells the system the processors have); there the kernel's `SIGILL` gets the register made of
  `AT_HWCAP` field by field (`gsi/kernel/gsi_idregs.h`), as later Linux makes `AT_HWCAP` of them. `MIDR_EL1` is
  the first processor's as Linux's sysfs (from 4.7) or `/proc/cpuinfo` says it (the launcher's `gsi_boot.midr`,
  `gsi/host/midr.h`), `MPIDR_EL1` and `REVIDR_EL1` what 4.11 answers (`0x80000000`, 0). The kernel reads `MIDR_EL1`
  first in `cpu_init()`, before the rest of its traps are set up, so that one handler is in place from the start
  (`gsi_traps_early()`).
- darwin-launcher no longer refuses such a phone; it says the processors lack the atomics.
- The shared cache's code is rewritten as it is first run (`gsi/kernel/gsi_lse.c`): each LSE instruction (CASP too)
  and LRCPC2's LDAPUR and STLUR becomes a branch to a trampoline that does the same with ARMv8.0's exclusives
  (`gsi_lse.h`: a load- and store-exclusive loop, the registers it needs kept below Darwin's 128-byte red zone and given
  back, NZCV too where it compares, the instruction's acquire and release; CASP's pair that differs stored back as read,
  which is what makes the read whole), and LDAPR an LDAR in its place. FJCVTZS likewise (`gsi_lse_jscvt()`, 55 words):
  the double taken apart with integers as the architecture's FPToFixedJS has it -- NaN and infinity 0, outside int32
  the integer's low 32 bits, FPSR's IOC, IXC and IDC (a denormal FPCR.FZ flushes) or-ed in as the instruction's own,
  NZCV 0Z00 -- checked against QEMU's own FJCVTZS and a model of doubles (`tests/gsi_jscvt_test.c`). When a page of the cache's code is first filled
  into a process (`gsi_user_text()`), its instructions are found and patched, and its trampolines written as one block
  into the region's holes: the 2.5 to 3.5 MB after each 128 MB of the cache's code that nothing maps, within a
  branch's reach of all of it. Their pages are the kernel's memory, mapped into a process where it touches them, by the
  fault path (`gsi_lse_fill()`); a page read from its file again gets its block again, the same. Only the instructions:
  the sections the images' headers say hold them, read when the cache is first mapped (through the region's config
  map, by a thread of its own: 27 s under QEMU's Cortex-A53s; a page filled meanwhile is done at its next fill, and the
  region's mappings are taken from every process when the reading is done). The rest of `__TEXT` is data, and a quarter
  of a million of its words -- strings, Swift's metadata, constants -- read as atomics; the images that check their
  own text (corecrypto's FIPS self-test, a section `__fips_hmacs`) are left as they are. A process that runs a page as it
  is being patched traps on the old instruction, and the stub, finding a branch or an LDAR there, runs it again.
  Boot-arg `gsi_lse`: 0 never, 1 (the default) what the processors lack (`AT_HWCAP`: on redwood LRCPC2's and FJCVTZS), 2
  everything, a test of the trampolines on processors that have the instructions. `gsi_lse_watch=OFFSET` says what is
  done with one page of the cache, each fill.
- ARMv8.2's half precision (`FEAT_FP16`), which the Cortex-A53, A72 and A73 lack, is some 78 thousand instructions
  of the cache's code (CoreGraphics, vImage, QuartzCore, libBNNS and the rest; 19,930 distinct words), and the stub's
  emulation of each costs a signal, several microseconds: on the Galaxy M21 a loop of pixels in halves held
  SpringBoard and iconservicesagent nine tenths of their time in the stub, and the traps were a quarter of all the
  processors' time. Each becomes a branch to a trampoline (`gsi/kernel/gsi_fp16.h`): a scalar one done in double
  precision -- FCVT up, the operation, FCVT down: one rounding more, which for addition, subtraction, multiplication,
  division and the square root of halves gives the same half, and a fused multiply-add of halves is exact in double
  wherever that matters --, a vector one in single precision four lanes at a time (FCVTL, the operation, FCVTN), the
  fused ones in double, two lanes at a time, rounded to odd (FCVTXN) before FCVTN; FNMUL and FABD round first and
  change the sign after, as directed rounding needs. The temporaries are kept below the red zone, as the atomics'.
  Not as the architecture has it: a signalling NaN is quieted on the way up (which NaN comes out, and FMAXNM's and
  FMINNM's choice, can differ), FCCMP raises IOC even when its condition is false, FPCR.FZ16 is not honoured.
  `tests/gsi_fp16_test.c` holds each trampoline against QEMU's own instruction (`-cpu max`) and the stub's
  emulation, from random states -- every register, NZCV, FPSR, FPCR's rounding, FZ and DN --, and every one of the
  cache's 19,930 words twenty times (`gsi_fp16_test words FILE`); under `-cpu cortex-a53` against the emulation.
  The reads of the timer the kernel makes traps (`GSI_UDF_COUNTER`: the kernel's 24 MHz over the counter's 26 MHz)
  become trampolines too, the stub's scaling with UDIV and MSUB: audiomxd's loop of `mach_absolute_time()` had been
  half its time in the stub.
  These two only where they ran: the stub, having done one, tells the kernel where it was (`gsi_uproc.learn`, a ring),
  and the kernel, at the process's next trap, puts a trampoline of its own in a hole within reach and the branch in its
  place (`gsi_lse_learn()`), and again at each later fill of the page. For their encodings are data's too, and the
  code sections hold data: libcompression's masks, `(1 << n) - 1`, are among its instructions, and `0x1fffffff` is an
  FNMSUB of halves -- made a branch at the page's fill, it garbled what libcompression decompressed, and
  iconservicesagent's SVGs came out as "Generatob8 82-r11501" (the clock's face, the apps' icons); libsystem_m's
  doubles; JavaScriptCore's, MapsUI's and BiomeStreams' tables of offsets, 23 of whose words read as the timer's
  `udf`. On the M21 by the home screen 257 such instructions had been made trampolines; the stubs then answered tens
  of traps a second -- SpringBoard 11 of halves in 10 s, iconservicesagent 507 while drawing the icons --, most of the
  rest atomics (logd, audiomxd, fseventsd: one to three hundred a second each). The atomics and the
  rest are still taken at the page's fill, but none next to a word in A64's reserved space or all ones (UDF, small
  numbers): AudioCodecs had 3 "atomics" among coefficients, and of the cache's instructions none is lost so. Boot-args
  `gsi_fp16=0` and `gsi_counter=0` turn the two off; `gsi_trapstat=SECONDS` also says what the stubs answered.
- The Cortex-A53's errata 843419 and 835769 -- every revision of the A53 has them, and Qualcomm's Kryo 2xx Silver (the
  Snapdragon 4xx, 6xx and the 835's little cores) is an A53 -- are in code Apple's toolchain makes, for processors
  without them: 843419, an ADRP at 0xff8 or 0xffc of a 4 KB block, a load or store, then a load or store of an
  unsigned offset from the ADRP's register (which may go to a wrong address); 835769, a 64-bit multiply-accumulate
  right after a load or store (which may give a wrong result). Android's toolchain keeps its code off them (the NDK's
  clang turns on `-mfix-cortex-a53-835769` and lld's `--fix-cortex-a53-843419`: darwin-launcher, the stub and gpud have them).
  In the shared cache (iOS 27.2's: 5 thousand 843419 sequences within a page and 15 thousand ADRPs at a page's end
  that may begin one; 49 thousand multiply-accumulates after an access, most in libLAPACK and libBNNS) the kernel
  moves each such ADRP or multiply-accumulate to a trampoline as it does the atomics (`gsi_lse_a53_site()`,
  `gsi_lse_moved()`: the ADRP's immediate made from the trampoline's page; two words), where the launcher says some
  processor is an A53 (`gsi_boot.errata`, of each processor's `MIDR_EL1`, else `/proc/cpuinfo`'s processors; boot-arg
  `gsi_a53`: 0 never, 1 the default, 2 whatever the processors are). What a page's fill cannot see -- an ADRP at its
  end, a multiply-accumulate at its start -- is taken as the worst. The kernel's own image, linked by ld64, which has
  no such fix, is fixed after the link (`gsi/host/a53fix.c`, with the same code: 14 ADRPs and 851
  multiply-accumulates moved into a section left for them, `__TEXT_EXEC,__a53fix`), for every phone.
  `tests/gsi_a53_test.c` checks which words are taken against cases labelled from the errata's descriptions, and
  that a moved instruction does what it did. Under QEMU's Cortex-A53s (whose MIDR turns them on) the boot is as
  without them -- six minutes in, the same daemons up, nothing ended by a signal; on redwood, turned on (`gsi_a53=2`),
  the lock screen and no process ended, and the script of doubles no slower within its spread (three boots each:
  164 to 628 ms without, 118 to 502 ms with). The errata themselves cannot be shown under QEMU, which has none.
- Objective-C's method cache is a table of buckets, each {IMP, SEL}: `cache_t::insert` writes one with one STP,
  objc_msgSend reads it with one LDP, compares the SEL and branches to the IMP. That the pair is read whole is
  LSE2's (ARMv8.4) and Apple's processors'; without it, another processor may see the new SEL with the IMP still 0,
  and objc_msgSend branches to 0. On redwood (`tests/gsi_objc_test.c torn`: one thread filling 4.2 million zeroed
  buckets, another reading each as it is filled) the SEL was seen with its IMP 0 102554 times from an A55 to an A55,
  133529 from an A55 to an A78, 6579 from an A78 to an A78 and once from an A78 to an A55, and never anything else.
  geod ended so at times (pc 0, x17 0, x9 the selector it was sent: NSURL's `relativeString`). Where the processors
  lack LSE2 (`AT_HWCAP`'s USCAT), the kernel makes each hit of the cache's `libobjcMsgSend` copies test its IMP as it
  fills their pages (`gsi_lse_objc_site()`): of the two EORs that make BRAB's discriminator, which pacstrip's BR does
  not use, the first becomes `cbz x17` to where the miss goes, the slow path that looks the method up under the
  runtime's lock -- objc_msgSend, objc_msgSendSuper2, objc_msgLookup and objc_msgLookupSuper2 (cache_getImp tests its
  IMP itself). Only stripped code is taken (a BR, or the NOP AUTIB became), and in place, as LDAPR: either word is
  right for a processor that fetches the old one. Boot-arg `gsi_objc`: 0 never, 1 (the default) without LSE2, 2
  always. `tests/gsi_objc_test.c` checks which words are taken against the cache's own layout, the CBZ worked out
  by hand from where its misses go, and runs the hit on a torn bucket as the cache has it and as the kernel makes it.
  On redwood, 24 hits made so by the 4096th page filled; `userland/darwin/userland/objc_race.c` (six threads calling a class's
  32 methods while one empties its cache, 90 s) with `gsi_objc=0` ended at pc 0 in six runs of eight, each within
  seconds (the other two were each boot's first, which the boot slowed); as the kernel is, six of six whole, 96
  billion calls, none answered wrong.

Under `qemu-system-aarch64 -cpu cortex-a53` (four of them, Linux 7.1, the panel a `bochs-display`, no GPU: `-N`) the
GSI starts: the kernel, launchd and its boot tasks, then SpringBoard, backboardd (past QuartzCore's half-precision
comparison, `fmov h1, #1.0; fcmp h0, h1`, where it used to end on SIGILL, and on to the framebuffer and IOSurface),
logd, wifid, lsd, accountsd and the rest, and none ends on SIGILL. A quarter of an hour in, the panel still has the
boot logo: QEMU's emulated processors draw slowly. The traps of LSE instructions, counted by a TCG plugin over the
system's code: 3.2 to 3.6 million in the first 240 s and 11.3 million by 540 s without the rewriting; with it 76
thousand in the first 240 s and 0.27 million by 570 s -- three quarters of them in code outside the cache (fseventsd's
own, the VirtualAudio HAL plug-in's, dyld's CASP), the rest in the first minute (before the images' headers are read)
and in corecrypto (which checks its own code). Against the instructions run: a trap in 12 to 20 thousand before, in
500 to 800 thousand after; at 3 us a trap (redwood's A55) against about half a nanosecond an instruction, an estimate
of a quarter to half again as much time before and about 1 % after.

Older Linux, as the Snapdragon 662, 665, 680 and 685 phones have it (their Kryo 260 and 265 are Cortex-A73 and A53;
their Adreno 610 is an A6XX), and older (the Snapdragon 835's 4.4, the 845's 4.9): what darwin-launcher, the stub and the
kernel ask of Linux is in 4.4. Before 4.14 the seccomp filter's kill (of a 32-bit system call) ends the thread, not
the process (`SECCOMP_RET_KILL_PROCESS`); `MAP_FIXED_NOREPLACE`, from 4.17, is checked: where an older kernel took
it for a hint, the address it gave is refused; the ID registers are made of `AT_HWCAP` before 4.11, and
`MIDR_EL1` read from `/proc/cpuinfo` before 4.7; the launcher's random numbers do not wait for Linux's pool
(`getrandom()`'s `GRND_NONBLOCK`, then `/dev/urandom`): before 5.4 nothing makes it ready but the devices' noise, and
under QEMU 4.4 kept darwin-launcher waiting minutes; pointer authentication's `prctl`s, from 5.13, only on processors that have
it. Under QEMU as above, with Linux 4.4.302, 4.9.337, 4.14.336 and 4.19.325 built from kernel.org (39-bit
addresses, as phones have them; 4.4's `proc.S` needs `"ax"` for today's assembler): the same boot as on 7.1,
nothing ended by a signal, launchd's early boot done 18, 21, 21 and 22 s in (7.1: 28 s). With
`ARM64_SW_TTBR0_PAN`, as Android's kernels have it on processors without PAN, 144 s: the kernel then switches TTBR0
at every entry and exit, most likely a cost of QEMU's emulated TLB rather than of a processor's. Not tried: the
GSI's Android 17 on such a kernel. Their kgsl takes memory as gpud asks it (`IOCTL_KGSL_GPUOBJ_IMPORT` of a user's
address, the properties it reads: msm-4.9, 4.14 and 4.19 have them, `SPEED_BIN` from 4.14); the A610 has no I/O
coherence, and the kernel cleans the caches for it ([A GPU that does not see the
caches](#a-gpu-that-does-not-see-the-caches)).

Not yet: code outside the cache, whose atomics stay the stub's traps (worth that 1 %: its pages would need
trampolines at the same place relative to the file in every process); BF16 and I8MM, if they turn out to run.

The first ARMv8.0 phone: a Galaxy M21 (Exynos 9611: four Cortex-A73s at 2314 MHz and four A53s at 1742; a Mali-G72;
Linux 4.14; 3.5 GB; a port of One UI 7, Android 15), darwin-launcher run as root on its own Android -- not the GSI, which it has
no DSU for. Its `/proc/cpuinfo` names features the processors do not have (`uscat`, `ilrcpc`, `sve`); `AT_HWCAP`,
0x8ff, has no atomics, and darwin-launcher goes by that. It took the four A73s, found the A53s (MIDR 0x410fd034) and kept the
system's code and the kernel's off their errata. By the lock screen 12.7 thousand instructions of the cache had become
trampolines in 4096 of its pages, 2.7 to 3.8 thousand RCpc loads were done in place and 140 Objective-C cache hits
made to test their IMP, none left as traps; no process ended on a signal. The lock screen came 34 minutes after the
start on the first boot (iOS's data volume made in a file of `/data`, `var_apfs=1`; no GPU, the processors drawing),
7 minutes 20 s after it on the next, the data kept. CoreAnimation draws 12 to 27 frames a second while the screen
changes on the processors, and about 20 on the Mali-G72 through OpenGL ES ([OpenGL ES](#opengl-es)); the home
screen's pages move at about 19 frames a second (17 with every system call a signal: [Processes and
threads](#processes-and-threads)), most of each frame CoreAnimation's own work in backboardd.
The picture is a layer of SurfaceFlinger's ([The display](#the-display)): the phone has no DRM device, and driving its
fbdev panicked it. The GPU is below metal2vulkan's floor under its vendor's driver ([Samsung's GPUs](#samsungs-gpus)),
and CoreAnimation draws on it with OpenGL ES; with Mesa's PanVK over kbase beside `darwin-gpud` and `metal=1`, through
Metal (the frame rate there not measured yet).

## What is not like the phone

- Not a boundary between the system's processes and the kernel: every process has the memory's file descriptor,
  and its code can branch to the stub's system calls.
- A code page read with `read()` shows the rewritten `mrs`, and its signature does not match it: the check of
  text pages after a crash (`revalidate_text_page`) is left out.
- No power management of its own: the host's.

## Pitfalls met

- `madvise_free_debug_sometimes` (DEVELOPMENT) zeroes freed pages at random: caulk's allocator in audiomxd took
  them back with their contents and crashed. It is 0 in the GSI, as on a RELEASE kernel.
- Apple's assembler takes `;` for a comment: `"isb; mrs x0, cntvct_el0"` in inline assembly lost the `mrs`.
  Separate instructions with `"\n\t"`.
- `DARWIN_GSI` is defined for the whole build (`MACHINE_FLAGS_ARM64_GSI`), not by `GSI.h`: the layout of
  `cpu_data_t` depends on it.
- The console: `serial_init` and the `serial` boot-arg are taken as on a board with a UART; without them the
  kernel's `printf` went nowhere.

## Status (2026-12-13)

What follows is what the images of hakios-gsi, the project this came from, did on phones. The kernel of this tree was
built and linked for GSI after the merge, and a whole image was made of this tree (2026-12-24, [gsi.md](gsi.md)); it has
not been booted yet.

On redwood (Snapdragon 778G, Android 17, Linux 5.4), 4 processors: the GSI boots through `dsuput` (its `/data` is not
encrypted, so DSU itself will not take it), iOS 27.2's lock screen and home screen are on the phone's panel and the
touch screen works. Metal draws on the phone's GPU through `darwin-gpud`: with Arcturus Engine through kgsl (the
lock screen about 60 s after a start; "The GPU"), or with reims-vgpu over Vulkan (its device made in under a second), the
vibration motor plays through Android's HAL, the Wi-Fi joins and gets its address (Settings' list of other networks
fills once `wifid` is up, minutes after a boot), and the battery's charge and charging are shown. iOS's data is kept from boot to boot in a file of
`/data`, and a boot after the first shows the lock screen in about a minute. A Dimensity 9300+ phone (Mali-G720)
starts it; its GPU path is being tested. On an Adreno whose own Vulkan driver is below metal2vulkan's floor (an
Adreno 740 under its Android 13 vendor's: no `shaderInt64`, `shaderOutputLayer`, `shaderOutputViewportIndex`,
`shaderTessellationAndGeometryPointSize`), `darwin-gpud` takes Mesa's Turnip from `/system/lib64/`
(`gsi/gpud/turnip.sh`, by no loader: reims-vgpu's `os/linux/rt_driver.rs`); on redwood, Turnip forced
(`$LOG/gpu-turnip`) draws the lock screen and home screen too. The first ARMv8.0 phone, a Galaxy M21 (Exynos 9611,
Linux 4.14), shows iOS's lock screen with darwin-launcher run as root on its own Android: 34 minutes after the start the first
time, 7 minutes 20 s on a boot with the data kept, the picture through a layer of SurfaceFlinger's, CoreAnimation on
its Mali-G72 through OpenGL ES (the Mali is below metal2vulkan's floor under its vendor's driver), the frames shown as the GPU drew them; with
Mesa's PanVK beside `darwin-gpud` and `metal=1`, through Metal ([Samsung's GPUs](#samsungs-gpus)). The fbdev path of the display has met one phone, that
M21, whose Exynos DECON it panicked; it leaves such a one alone now. It takes the framebuffer's format as its `fb_var_screeninfo` gives it -- 16, 24 or 32 bits a pixel, each channel
at its offset and of its length (`gsi/host/fbpixel.h`): MDSS's fbdev of the older Qualcomm phones (Linux 3.18 to
4.9) may be RGB565 or RGB888 -- XRGB copied, XBGR with red and blue swapped, the rest a pixel at a time; the text
screen of a boot without the kernel's display likewise (`screen.c`). Under QEMU (`cirrus-vga`, its fbdev at 800x600
RGB565, `launcheropt=-F,/dev/no-drm`) the boot logo is in its video memory as drawn.

<!-- end -->
