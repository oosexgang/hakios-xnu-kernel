# Writing a driver

How a driver for one more part is written here, with an example that is built and tested by
`make check`: [examples/example_led.c](examples/example_led.c), a light on one of the SoC's pins, and
its test [examples/example_led_test.c](examples/example_led_test.c). Read the two beside this page and
copy them. [drivers.md](drivers.md) lists the drivers that exist; [porting.md](../porting/porting.md), step 6, says
when a phone needs a new one.

## The rules, and why

Each is one place in the example, but the one about waiting.

| A driver | Why | In the example |
| --- | --- | --- |
| starts only with its boot argument | A driver nobody asked for must not touch hardware. `led=0` and no argument are the same: nothing read, nothing said. | `example_led_init()`, 1 |
| starts only on a board that has the part | The kernel is one for every board. A part's driver asks `darwin_board_has(DARWIN_HAS_…)`, and says which line of `board.dts` is missing when it is refused. | `example_led_init()`, 2 |
| takes addresses from the board | Where a block of the chip is comes from `darwin_board()`, never from a constant. A machine nobody described has no board (`darwin_board()` is NULL). | `ml_io_map(darwin_board()->pins.tlmm, …)` |
| has a level that only reads | The first run on a new phone should not write. Level 1 reads and logs; what it logs tells whether level 2 is safe. | `look()` |
| checks before it writes | What is there may not be what the driver expects: another part, a pin in use. Say so and leave it alone. | "is in use as function" |
| says what it does | `darwin_say()` puts a line in the loader's log at once, where it can be read while the phone runs, and in the kernel's. The lines are also what the test checks. | every `darwin_say()` |
| does not hold up the boot | Work that waits goes into a thread of the driver's own. | `kernel_thread_start()` |
| declares its wait, then looks again | A thread that sleeps until it is poked reads its state, then sleeps. A poke between the two wakes nobody. So: `assert_wait()`, look once more at what the poke would have changed, `clear_wait()` and go round if it did, and only then `thread_block()`. A wait with a time (`assert_wait_timeout()`) is late at worst; one without sleeps on. | not in the example; `bsd/dev/board/video/backlight.c` (`pokes`), `bsd/dev/board/net/lx.c` |
| leaves the hardware as it found it | On the way back to the loader each driver undoes what it did. Nothing there sleeps or takes a lock. Its function is a line of `endings[]` in `bsd/dev/board/core/drivers.c`. | `example_led_quiesce()` |

## What a driver has at hand

Headers in `bsd/dev/board/core/` (of every driver) and `bsd/dev/board/soc/` (of a Snapdragon's). Each says in its first lines what it is for; each that touches
hardware has a test of its own in `tests/`.

| Header | What it gives | Where the data is |
| --- | --- | --- |
| `board/board.h` | `darwin_board()`: the board's row, with every address. `darwin_board_has()`: whether the board lists a feature. | The device package and the SoC file |
| `board/log.h` | `darwin_say()`: a line to both logs; to the loader's only where the kernel's may not be written. `DARWIN_DEFINE_LOG()`: a driver's own rule of which lines go where. | - |
| `board/mmio.h` | `rd()`, `wr()`: 32-bit registers. `DARWIN_MMIO_SYNC` when a write must have arrived before the next line, `DARWIN_MMIO_EXACT` for what the hypervisor imitates. With `DARWIN_MMIO_TEST` they are the test's. | - |
| `board/time.h` | `sleep_ms()`, `sleep_us()`, `spin_us()` (where nothing may sleep), `now_us()`. | - |
| `board/kernel.h` | What of the kernel its headers do not offer to `bsd/dev`: `ml_io_map()`, `kvtophys()`, `thread_terminate()`, the loader's log, the RAM disk. | - |
| `board/cache.h` | Memory another master reads or writes past the caches: `darwin_cache_clean()`, `darwin_cache_flush()`, `darwin_cache_invalidate()`; `darwin_barrier()`. On a host, only the compiler is held. | - |
| `bsd/dev/board/soc/tlmm.h` | The SoC's pins: `gpio_configure()`, `gpio_output()`, `gpio_set()`, `gpio_get()`. | `pins { }` of the SoC file |
| `bsd/dev/board/soc/qcom_cc.h` | A clock controller's branches, votes, RCGs, power domains and resets, switched as Linux's clock drivers for Qualcomm do (drivers/clk/qcom), each change journaled: `darwin_cc_undo()` puts back what was there. | The SoC file (where the controller is); the driver (which register is which clock) |
| `bsd/dev/board/soc/rcg.h` | The rate a serial engine's clock generator gives, from its registers: `rcg_rate()`. | |
| `bsd/dev/board/soc/qcom_pll.h` | A clock controller's alpha PLLs of every kind (default, Fabia, Trion, Lucid, Lucid EVO and OLE, Zonda): configured, started and waited for until locked, stopped, their rate read back, as Linux's `clk-alpha-pll.c` does; journaled with `qcom_cc.h`. | The SoC file or the driver (where each PLL is, its kind and configuration) |
| `bsd/dev/board/soc/geni_se.h` | What every serial engine of the QUP has, whatever its protocol, as Linux's `qcom-geni-se.c`: its firmware's protocol and FIFOs checked, FIFO mode set up, the packing of words, the clock's preset rate and divider for a rate, a command cancelled or aborted; what it wrote put back. | The board (where the engine is, its clock's rates) |
| `bsd/dev/board/soc/geni_i2c.h` | I2C through a serial engine whose firmware speaks it, polled, as Linux's `i2c-qcom-geni.c` drives it: the bus at 100 kHz, 400 kHz or 1 MHz, messages written and read with the bus held between them, a register written or read; no device, a NACK of data, an error of the bus or a bus held each said apart; what it wrote put back on release. | The board (the engine, its clock's rate and preset) |
| `bsd/dev/board/soc/geni_uart.h` | A UART through a serial engine whose firmware speaks it, polled, as Linux's `qcom_geni_serial.c` sets it up: 8N1 with or without CTS/RFR, a read always running, bytes sent and read, the read started over; what it wrote put back on release. | The board (the engine, its clock's preset and the divider for the baud rate) |
| `bsd/dev/board/soc/i2c_gpio.h` | I2C by hand on two of those pins, for a part on a bus nobody here drives: the bus taken and given back, a start, a byte out, a byte in; registers read or written from one on in one call. | - |
| `bsd/dev/board/soc/spmi.h` | The PMICs, through the arbiter: a channel's lookup, one read, one write, what a status means. Under `darwin_spmi_lock()`. | `spmi { }` |
| `bsd/dev/board/soc/cmd_db.h` | RPMh's resources by name: a supply rail and its levels, a regulator, a bus clock manager. | `rpmh { }` |
| `bsd/dev/board/soc/rpmh.h` | `darwin_rpmh_send()`: a request to RPMh and the wait for it. Under `darwin_rpmh_lock()`; `darwin_rpmh_send_shared()` takes it, except on the way out. | `rpmh { }` |
| `bsd/dev/board/soc/qcom_icc.h` | A bandwidth vote on the buses' clock managers (BCMs) through RPMh: a manager's unit and width from the command database, what a part needs in kB/s counted into its units as Linux's interconnect drivers count it, the commands of one request with each domain's commit, given back. | `rpmh { }`; the driver (which manager, how much) |
| `bsd/dev/board/soc/qcom_vreg.h` | A supply through RPMh: a PMIC's regulator on at a voltage in a mode, a rail (CX, MX) at a level, given back; a value the regulator cannot have refused before anything is sent; whether a vote of ours is still in force. A PMIC's regulator over SPMI: read, set, on and ready, put back as found. | `rpmh { }`, `spmi { }`; the board (which supply, how many mV) |
| `bsd/dev/board/soc/smem.h` | The memory the SoC's processors share: the partition of two processors, and its items by number. | `ipc { }` |
| `bsd/dev/board/soc/smem_alloc.h` | `darwin_smem_make()`: an item made in that memory under the lock all processors take, so that none of them sees half of it. Under `darwin_smem_alloc_lock`. | `ipc { smem-lock }` |
| `bsd/dev/board/soc/ipc.h` | The registers of the always-on processor's mailbox and of the doorbells between the processors, and whether the mailbox it gives is one a message fits in. | `ipc { }` |
| `bsd/dev/board/soc/ipcc.h` | Being told when one of those processors rings, by the block's interrupt, instead of looking: one line for all of them, so `bsd/dev/board/soc/ipcc.c` has it and hands each ring to the driver that listens for that processor. With `ipcc_irq=1` and `ipcc-interrupt` in the SoC file; otherwise an error, and the driver looks as before. | `ipc { ipcc-interrupt }` |
| `bsd/dev/board/soc/aop_mailbox.h` | `aop_open()` and `aop_send()`: a message to the always-on processor, which has to hear that a processor of the SoC is loaded before it is started. Under `darwin_aop_mailbox_lock`. | `ipc { }` |
| `bsd/dev/board/soc/smp2p.h` | An SMP2P item's shape, and a word of it by name: how two processors tell each other their state. | - |
| `bsd/dev/board/soc/smp2p_side.h` | `smp2p_fill()`, `smp2p_listen()`, `smp2p_ask_to_stop()`: our half of the conversation with a processor that runs its own firmware. Our words written so that they are never seen half done, a restart of theirs answered, and the processor asked to stop before TrustZone takes it down. | `ipc { }` |
| `bsd/dev/board/soc/remoteproc.h` | A processor of the SoC with a firmware of its own (the audio DSP, the modem, the Wi-Fi DSP), as the kernel starts, hears and stops it: its items in the shared memory and its last words, its doorbells, SMP2P with it, its rails, the messages to the always-on processor, the calls to TrustZone. The file says which processor it is, and includes it. | `ipc { }`, `rpmh { }` |
| `bsd/dev/board/soc/remoteproc_link.h` | The link to such a processor once it runs: GLINK and the QRTR router on it, and the thread that listens to them. `link_take_up()`, `link_end()`; what comes on the file's other channels goes to `LINK_INPUT`. | `ipc { }` |
| `bsd/dev/board/soc/glink_queue.h` | The two queues GLINK runs over in that memory: the arithmetic of their marks, the messages' commands and how long each message is. | - |
| `bsd/dev/board/soc/glink.h` | Named channels of packets to a processor that runs its own firmware: one engine, `bsd/dev/board/soc/glink.c`, for the drivers of the audio DSP, the modem and the Wi-Fi DSP. A driver describes its link and its channels, and calls `darwin_glink_start()`, `_receive()`, `_send()`. | `ipc { }` |
| `bsd/dev/board/soc/mdt.h` | A processor's firmware image as Qualcomm splits it: the header file checked, its segments, which are loaded and whether each lies in the processor's memory. | The board's `adsp { }`, `wifi { }` (the memory) |
| `bsd/dev/board/soc/mdt_loader.h` | A processor's firmware from its files to its start: read and checked, its header to TrustZone, the segments put in their place and read back, started, stopped. | - |
| `board/firmware.h` | `darwin_firmware_read()`: a file of the phone's firmware, whole, from the small image, the loader's pack or the root file system; given back or not by whose memory it is. | - |
| `board/text.h` | `darwin_printable()`: text another processor or the network wrote, made fit for the log and a sysctl: what is not printable is a `?`. | - |
| `bsd/dev/board/soc/smmu.h` | The SMMU's registers (an MMU-500): stream matching, context banks, the translation settings. | `smmu { }` (where it is, and the parts' streams) |
| `bsd/dev/board/soc/smmu_space.h` | A device's own addresses behind the SoC's SMMU, `bsd/dev/board/soc/smmu_space.c`: page tables, a free context, match registers, all put back after. | `smmu { }` |
| `bsd/dev/board/soc/soc.h` | What the drivers of one SoC share, `bsd/dev/board/soc/soc.c`: the processors' shared memory and items made in it, a message to the always-on processor, the list of what RPMh can switch, a rail's levels, a regulator on and off, a request to RPMh. A driver asks here rather than through `bsd/dev/board/soc/rpmh.h` itself. Each is mapped once for all. | `ipc { }`, `rpmh { }` |
| `board/bringup.h` | A part started one step at a time and told to the log as it goes: a register read and said, one said and written, a step not seen to work before that waits for the loader to note it, the run of them all. | - |
| `bsd/dev/board/soc/scm.h` | `darwin_scm_call()`: a call to TrustZone, made again while it is preempted; the peripheral authentication service's calls. | - |
| `bsd/dev/board/soc/qrtr_frame.h` | QRTR's datagrams as they arrive over GLINK: the header in either version, and where the datagram's bytes are. | - |
| `bsd/dev/board/soc/qmi_message.h` | A QMI message read and written by hand: its header, its TLVs and the numbers in them, never past an end; for the few messages a driver exchanges itself (`bsd/dev/board/soc/qmi.c` has Linux's tables for the rest). | - |
| `bsd/dev/board/soc/qmi_client.h` | A client of one QMI service on a processor's router: looked up, told of when it comes and goes, requests numbered, answers from nobody else taken. | `bsd/dev/board/soc/qrtr_router.c` |
| `board/option.h` | `darwin_boot_option()`: a boot argument that is a switch; read so, it is in the reference (`tools/bootargs.py`). | - |
| `bsd/dev/board/soc/qrtr_router.h` | Qualcomm's IPC router on one link, `bsd/dev/board/soc/qrtr_router.c`: ports, the other side's services and ours. `&router->ops` is what the QMI clients take (`sys/board/qrtr.h`). | `ipc { }` |

What is not there yet is written in the driver first, and moves to a header when a second driver
needs it. What each header takes for granted of a chip, for a chip nobody has run, is in
[chipsets.md](../porting/chipsets.md#the-shared-helpers-on-a-new-chip).

## Steps

1. **Copy the example** to `bsd/dev/board/KIND/NAME.c`. A driver works on any board from its
   data; one of a single part is named after the part. `tools/new-driver.py NAME --in KIND` does this step and the
   mechanical half of step 4 -- the test copied, in `tests/run.sh`'s list, the part in `MAINTAINERS` -- and
   prints the rest.
2. **Data.** A part gets a feature: a `DARWIN_HAS_…` bit in `board/board.h`; in `tools/boards.py` the boot argument
   that starts it (`FEATURE_BOOTARGS`), the sections it needs (`FEATURE_NEEDS`, `FEATURE_NEEDS_OF_BOARD`) and, for
   one part's driver, its prefix in `PART_DRIVERS`; its name in the list of features at the top of
   `pexpert/boards/_template/board.dts` and its row in [drivers.md](drivers.md); then
   `tools/boards.py features > doc/features.md`. `make check` fails while one of them is missing. An
   address the driver needs that no section has yet becomes a key:
   [pexpert/boards/README.md](../../pexpert/boards/README.md), "Adding a kind of data", has the seven places.
3. **Compile it** against an assembled tree, in a second, without the kernel toolchain:

   ```sh
   makedefs/syntax-check.sh --tree ../xnu-12377-darwin bsd/dev/board/KIND/NAME.c
   ```

4. **Test it on the host.** Copy the example's test to `tests/NAME_driver_test.c` and add its name to
   the list in `tests/run.sh`. The test puts a model of the hardware behind `rd()` and `wr()`,
   includes the driver's own file, and runs one scenario a process. Models that exist:
   `tests/tlmm_model.h` (pins), `tests/spmi_model.h` (the PMIC arbiter, which can also drop
   transfers), `tests/i2c_device_model.h` (a chip on a bus of two pins), `tests/rsc_model.h` (RPMh's
   sequencer), `tests/cmd_db_image.h` (the command database). Write first the scenarios of what the
   driver must never do. Then break the driver on purpose, one line at a time, and see that a
   scenario fails each time (`tests/mutate.sh` does it in a copy and says which scenario caught the
   change; `tests/mutants.py TEST SOURCE` makes the simple changes itself and prints those nothing
   caught): a test that passes whatever the driver does tests nothing. On the host the tests run under
   the address and undefined-behaviour sanitizers: a read past a table, or an unaligned load, fails.
5. **Add it to the build**: its line in `bsd/conf/files` of an assembled tree; a `config` entry for it in
   `bsd/dev/board/core/Kconfig` ([kconfig.md](../building/kconfig.md), "Adding a driver"); and its start function as one more line of
   the list in `bsd/dev/board/core/drivers.c`, under `if (CONFIG_NAME)`, after what it needs (the list is
   where every driver is started, in order; a driver decides for itself whether it has anything
   to do), and the function that puts it away as a line of `endings[]` there; both are declared in
   `bsd/sys/board/drivers.h`. Then `makedefs/export.sh` ([makedefs/README.md](../../makedefs/README.md)). That it compiles and
   links in the whole kernel is a build away, on any Linux machine, without theos: with LLVM's tools
   ([building.md](../building/building.md)) a build from scratch takes minutes, and `XNU_WARNINGS=1` shows what the
   compiler says of the file (HackiOS' own files give no warning; keep it so). `make analyze-kernel`
   runs clang's static analyzer over them and lists what it finds in HackiOS' lines: a value used
   before it is set, a pointer that may be null, a division that may be by zero. It does not know
   that `uiomove()` fills what it is given, and says so of every read; the rest is worth a look.
6. **Document it**: a comment in the file that names each boot argument as `name=…` (`make docs` puts
   them in [boot-args.md](../boot/boot-args.md)), and a row in [drivers.md](drivers.md). A device node's
   interface in `bsd/sys/board/*.h` that the Darwin side compiles against has a copy in
   `userland/userland/src/board/`: change both (`make lint` holds what programs see of them to be the same).
7. **On the phone**: level 1 first. Send the log lines with the change, and say in the device
   package's README what was seen ([CONTRIBUTING.md](../../.github/CONTRIBUTING.md)).

## What the host test can and cannot show

It shows what the driver does with what it reads: which registers it touches, in which order, what it
refuses, that it cleans up. It runs the file the kernel compiles, on the host and as arm64 code.

It cannot show that the model is the hardware. A register layout taken from Linux's driver and a model
written from the same source agree with each other, not necessarily with the phone. That is what
level 1 on the phone is for.
