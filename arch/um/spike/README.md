# arch/um: the first look

What it takes to run Darwin's code in a Linux process, before any of the kernel is there: a stub process whose only
system calls come from its own code (a seccomp filter keyed on the instruction's address), and a host that answers
what the guest traps on.

| File | What |
| --- | --- |
| `stub.c` | the stub: maps the shared state (fd 3), installs the handlers and the filter, hands the thread to the guest; each trap is written to the shared page, and the handler waits for the host's answer and its map operations |
| `host.c` | the host: guest "physical" memory in a memfd (fd 4), a stub started with `execve`, three Darwin system calls (getpid, write, exit) and the fault of a fresh stack page |
| `guest.S` | the guest: `svc #0x80` with the number in x16, its own TPIDR_EL0, d8 kept across the traps |
| `init.c`, `qemu-test.sh` | the run under QEMU on an arm64 Linux kernel |

```sh
arch/um/spike/build.sh                                   # with the NDK as arch/um/sdk.sh finds it
KERNEL=vmlinuz-virt arch/um/spike/qemu-test.sh           # any arm64 Linux kernel QEMU boots
adb push arch/um/spike/build/{um-host,stub,guest.bin} /data/local/tmp/um/
adb shell /data/local/tmp/um/um-host /data/local/tmp/um/stub /data/local/tmp/um/guest.bin 200000
```

`PASS` means: every `svc #0x80` reached the host and came back with its answer, the stack's first touch was a fault
the host answered with a page, TPIDR_EL0 (0x1234) and d8 (1.5) were the guest's after 200000 traps, and the guest's
`write` printed through the host. `tpidrro_el0` reads 0 in the guest: Linux keeps that register for itself, so
Darwin's reads of it are rewritten in the images (Documentation to follow).

The round trip it prints is only worth reading on a phone: under QEMU it measures the emulator. `um-host ... N fast`
has the stub answer getpid itself (the cost of the seccomp signal and sigreturn alone), `native` times a plain Linux
system call.

On redwood (Linux 5.4, Android 17), microseconds per call:

| Cores (taskset) | Linux system call | the signal alone | to the host's thread and back |
| --- | --- | --- | --- |
| 7 (A78, 2.4 GHz) | 0.13 | 0.85 | 4.9 |
| 4-6 (A78) | 0.12 | 0.86 | 6.8 |
| 0-3 (A55) | 0.19 | 3.0 | 30 |

So a trap answered on the thread that made it costs some 6 times less than one handed to another process: the
kernel will run in the trapping thread, mapped into every guest process, not in a process of its own.
