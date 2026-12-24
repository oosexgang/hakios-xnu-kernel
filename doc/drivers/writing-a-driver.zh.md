# 编写驱动

> 英文原文：[writing-a-driver.md](writing-a-driver.md)，译自提交 e3f2256a。译文如与原文不一致，以原文为准。

本文说明在这里如何为又一个部件编写驱动，并附有一个由 `make check` 构建和测试的示例：
[examples/example_led.c](examples/example_led.c)，SoC 某个引脚上的一盏灯，以及它的测试
[examples/example_led_test.c](examples/example_led_test.c)。请对照本页阅读这两个文件，然后复制它们。
[drivers.md](drivers.md) 列出了已有的驱动；[porting.zh.md](../porting/porting.zh.md) 第 6 步说明一部手机什么时候需要新驱动。

## 规则及其原因

除了关于等待的那一条，每条规则在示例中都有对应的位置。

| 驱动 | 原因 | 在示例中 |
| --- | --- | --- |
| 只在有它的启动参数时才启动 | 没人要求的驱动不得接触硬件。`led=0` 和不给参数是一样的：什么都不读，什么都不说。 | `example_led_init()`，1 |
| 只在有该部件的板子上启动 | 内核对所有板子是同一个。部件的驱动会询问 `darwin_board_has(DARWIN_HAS_…)`，被拒绝时说明 `board.dts` 缺少哪一行。 | `example_led_init()`，2 |
| 从板子获取地址 | 芯片某个模块的位置来自 `darwin_board()`，绝不来自常量。没人描述过的机器没有板子（`darwin_board()` 为 NULL）。 | `ml_io_map(darwin_board()->pins.tlmm, …)` |
| 有一个只读级别 | 在新手机上的第一次运行不应写入。级别 1 只读取并记录日志；它记录的内容说明级别 2 是否安全。 | `look()` |
| 写之前先检查 | 那里的东西可能不是驱动所预期的：另一个部件，一个正在使用的引脚。说出来，然后不要动它。 | "is in use as function" |
| 说出它在做什么 | `darwin_say()` 立即在加载器的日志中写一行（手机运行时就能读到），也写入内核的日志。这些行也是测试所检查的内容。 | 每一处 `darwin_say()` |
| 不拖住启动 | 需要等待的工作放进驱动自己的线程。 | `kernel_thread_start()` |
| 先声明等待，再看一次 | 一个睡到被唤醒为止的线程，会先读取自己的状态，然后睡眠。在这两者之间到来的唤醒不会唤醒任何人。所以：`assert_wait()`，再看一次唤醒可能改变的东西，如果确实变了就 `clear_wait()` 并重新来过，然后才 `thread_block()`。带超时的等待（`assert_wait_timeout()`）最坏只是迟到；不带超时的则会一直睡下去。 | 示例中没有；见 `bsd/dev/board/video/backlight.c`（`pokes`）、`bsd/dev/board/net/lx.c` |
| 让硬件恢复原状 | 返回加载器时，每个驱动都要撤销它做过的事。这一过程中不能睡眠，也不能获取锁。它的函数是 `bsd/dev/board/core/drivers.c` 中 `endings[]` 的一行。 | `example_led_quiesce()` |

## 驱动可以使用什么

`bsd/dev/board/core/`（所有驱动）和 `bsd/dev/board/soc/`（Snapdragon 的驱动）中的头文件。每个头文件在开头几行说明它的用途；凡是接触硬件的，在 `tests/` 中都有自己的
测试。

| 头文件 | 提供什么 | 数据在哪里 |
| --- | --- | --- |
| `board/board.h` | `darwin_board()`：板子的那一行，带有每个地址。`darwin_board_has()`：板子是否列入了某个功能。 | 设备包和 SoC 文件 |
| `board/log.h` | `darwin_say()`：向两个日志各写一行；在内核日志不能写的地方，只写加载器的日志。 | — |
| `board/mmio.h` | `rd()`、`wr()`：32 位寄存器。写操作必须在下一行之前到达时用 `DARWIN_MMIO_SYNC`，对 hypervisor 模拟的部分用 `DARWIN_MMIO_EXACT`。定义了 `DARWIN_MMIO_TEST` 时，它们由测试提供。 | — |
| `board/time.h` | `sleep_ms()`、`sleep_us()`、`spin_us()`（用于不能睡眠的地方）、`now_us()`。 | — |
| `board/kernel.h` | 内核的头文件没有向 `bsd/dev` 提供的内核功能：`ml_io_map()`、`kvtophys()`、`thread_terminate()`、加载器的日志、内存盘。 | — |
| `board/cache.h` | 另一个总线主设备绕过缓存读写的内存：`darwin_cache_clean()`、`darwin_cache_flush()`、`darwin_cache_invalidate()`；`darwin_barrier()`。在主机上只约束编译器。 | — |
| `bsd/dev/board/soc/tlmm.h` | SoC 的引脚：`gpio_configure()`、`gpio_output()`、`gpio_set()`、`gpio_get()`。 | SoC 文件的 `pins { }` |
| `bsd/dev/board/soc/qcom_cc.h` | 时钟控制器的 branch、投票、RCG、电源域和复位，按 Linux 中高通的时钟驱动（drivers/clk/qcom）的方式切换，每次修改都记入日志：`darwin_cc_undo()` 把原来的状态恢复回去。 | SoC 文件（控制器在哪里）；驱动（哪个寄存器是哪个时钟） |
| `bsd/dev/board/soc/rcg.h` | 由寄存器算出串行引擎时钟发生器给出的频率：`rcg_rate()`。 | |
| `bsd/dev/board/soc/i2c_gpio.h` | 在其中两个引脚上手工实现的 I2C，用于这里没有人驱动的总线上的部件：获取和释放总线、起始条件、发送一个字节、接收一个字节。 | — |
| `bsd/dev/board/soc/spmi.h` | 通过仲裁器访问 PMIC：查找通道、一次读、一次写、状态的含义。在 `darwin_spmi_lock()` 之下进行。 | `spmi { }` |
| `bsd/dev/board/soc/cmd_db.h` | 按名称查找 RPMh 的资源：供电轨及其电平、稳压器、总线时钟管理器。 | `rpmh { }` |
| `bsd/dev/board/soc/rpmh.h` | `darwin_rpmh_send()`：向 RPMh 发送请求并等待完成。在 `darwin_rpmh_lock()` 之下进行。 | `rpmh { }` |
| `bsd/dev/board/soc/smem.h` | SoC 各处理器共享的内存：两个处理器之间的分区，以及按编号查找其中的条目。 | `ipc { }` |
| `bsd/dev/board/soc/smem_alloc.h` | `darwin_smem_make()`：在所有处理器共用的锁之下，在该内存中创建一个条目，任何处理器都不会看到它的一半。在 `darwin_smem_alloc_lock` 下使用。 | `ipc { smem-lock }` |
| `bsd/dev/board/soc/ipc.h` | 常开处理器的 mailbox 寄存器，以及处理器之间的 doorbell 寄存器；它所给出的 mailbox 能否放下一条消息。 | `ipc { }` |
| `bsd/dev/board/soc/ipcc.h` | 由该模块的中断得知某个处理器何时按了门铃，而不必轮询：所有处理器共用一条中断线，因此由 `bsd/dev/board/soc/ipcc.c` 掌管，并把每次门铃交给监听该处理器的驱动。需要 `ipcc_irq=1` 以及 SoC 文件中的 `ipcc-interrupt`；否则返回错误，驱动照旧轮询。 | `ipc { ipcc-interrupt }` |
| `bsd/dev/board/soc/aop_mailbox.h` | `aop_open()` 和 `aop_send()`：发给常开处理器的消息；启动 SoC 的某个处理器之前，必须先告诉它镜像已加载。在 `darwin_aop_mailbox_lock` 下使用。 | `ipc { }` |
| `bsd/dev/board/soc/smp2p.h` | SMP2P 条目的结构，以及按名称取其中的一个字：两个处理器如何互相告知状态。 | — |
| `bsd/dev/board/soc/smp2p_side.h` | `smp2p_fill()`、`smp2p_listen()`、`smp2p_ask_to_stop()`：与运行自有固件的处理器对话时我方的一半。写入我方的字而不会被看到半成品，应答对方的重启，并在 TrustZone 关闭处理器之前请它停止。 | `ipc { }` |
| `bsd/dev/board/soc/remoteproc.h` | SoC 中运行自有固件的处理器（音频 DSP、调制解调器、Wi-Fi DSP）的启动、监听与停止：它在共享内存中的条目与最后的话、门铃、与它的 SMP2P 对话、供电轨、发给常开处理器的消息、对 TrustZone 的调用。文件先说明是哪个处理器，再包含它。 | `ipc { }`、`rpmh { }` |
| `bsd/dev/board/soc/remoteproc_link.h` | 这种处理器运行之后与它的链路：GLINK、其上的 QRTR 路由器，以及监听它们的线程。`link_take_up()`、`link_end()`；文件其他通道上到来的内容交给 `LINK_INPUT`。 | `ipc { }` |
| `bsd/dev/board/soc/glink_queue.h` | GLINK 在这块内存中所用的两个队列：标记的算术、消息的命令以及每条消息的长度。 | — |
| `bsd/dev/board/soc/glink.h` | 通往运行自有固件的处理器的命名数据包通道：音频 DSP、调制解调器和 Wi-Fi DSP 的驱动共用一个引擎 `bsd/dev/board/soc/glink.c`。驱动描述自己的链路和通道，然后调用 `darwin_glink_start()`、`_receive()`、`_send()`。 | `ipc { }` |
| `bsd/dev/board/soc/mdt.h` | 高通拆分处理器固件镜像的方式：检查头文件、它的各个段、哪些要加载，以及每个段是否位于该处理器的内存中。 | 板子的 `adsp { }`、`wifi { }`（内存） |
| `bsd/dev/board/soc/mdt_loader.h` | 处理器固件从文件到启动：读取并检查，把头部交给 TrustZone，把各段放到位并回读，启动，停止。 | — |
| `board/firmware.h` | `darwin_firmware_read()`：完整读取手机固件的一个文件，来源为小镜像、加载器的固件包或根文件系统；是否归还取决于内存属于谁。 | — |
| `board/text.h` | `darwin_printable()`：把其他处理器或网络写来的文本变得适合写入日志和 sysctl：不可打印的字节显示为 `?`。 | — |
| `bsd/dev/board/soc/smmu.h` | SMMU（MMU-500）的寄存器：流匹配、上下文 bank、转换设置。 | `smmu { }`（它在哪里，以及各部件的流） |
| `bsd/dev/board/soc/smmu_space.h` | 设备在 SoC 的 SMMU 之后拥有的地址空间 `bsd/dev/board/soc/smmu_space.c`：页表、空闲上下文、流匹配寄存器，用完后全部还原。 | `smmu { }` |
| `bsd/dev/board/soc/soc.h` | 同一 SoC 的各驱动共用的部分 `bsd/dev/board/soc/soc.c`：处理器间的共享内存及在其中创建的条目、发给常开处理器的消息、RPMh 可切换资源的列表、电源轨的级别、稳压器的开与关、对 RPMh 的请求。驱动应从这里请求，而不是自己使用 `bsd/dev/board/soc/rpmh.h`。每项只映射一次。 | `ipc { }`、`rpmh { }` |
| `board/bringup.h` | 逐步启动一个部件，并随时写入日志：读取寄存器并报告、报告后写入，未验证过的步骤会等待加载器记录，以及全部步骤的运行。 | — |
| `bsd/dev/board/soc/scm.h` | `darwin_scm_call()`：对 TrustZone 的调用，被抢占时重新发起；外设认证服务的调用。 | — |
| `bsd/dev/board/soc/qrtr_frame.h` | 经由 GLINK 到达的 QRTR 数据报：两种版本的头部，以及数据报的字节在哪里。 | — |
| `bsd/dev/board/soc/qmi_message.h` | 手工读写 QMI 消息：头部、TLV 及其中的数值，绝不越界；用于驱动自己收发的少量消息（其余由 `bsd/dev/board/soc/qmi.c` 的 Linux 式表处理）。 | — |
| `bsd/dev/board/soc/qmi_client.h` | 某处理器路由器上一个 QMI 服务的客户端：查找服务、获知其出现与消失、为请求编号，只接受该服务本身的应答。 | `bsd/dev/board/soc/qrtr_router.c` |
| `board/option.h` | `darwin_boot_option()`：开关型启动参数；这样读取的参数会出现在参考文档中（`tools/bootargs.py`）。 | — |
| `bsd/dev/board/soc/qrtr_router.h` | 一条链路上的高通 IPC 路由器 `bsd/dev/board/soc/qrtr_router.c`：端口、对方的服务和我方的服务。QMI 客户端使用 `&router->ops`（`sys/board/qrtr.h`）。 | `ipc { }` |

还没有的东西先写在驱动里，等到第二个驱动也需要它时，再移到头文件中。对于一颗没人运行过的芯片，每个头文件对芯片默认了什么，见 [chipsets.zh.md](../porting/chipsets.zh.md)。

## 步骤

1. **复制示例**到 `bsd/dev/board/KIND/NAME.c`。驱动根据数据可以在任何板子上工作；针对单一部件的驱动以该部件命名。
   `tools/new-driver.py NAME --in KIND` 完成这一步以及第 4 步中机械性的那一半——复制测试、加入 `tests/run.sh` 的
   列表、在 `MAINTAINERS` 中加入这一部分——并打印其余要做的事。
2. **数据。** 一个部件对应一个功能：`board/board.h` 中的一个 `DARWIN_HAS_…` 位；`tools/boards.py` 中启动它的
   启动参数（`FEATURE_BOOTARGS`）、它需要的节（`FEATURE_NEEDS`、`FEATURE_NEEDS_OF_BOARD`），如果是针对单一部件
   的驱动，还有它在 `PART_DRIVERS` 中的前缀；它在 `pexpert/boards/_template/board.dts` 顶部功能列表中的
   名称，以及它在 [drivers.md](drivers.md) 中的那一行；然后运行
   `tools/boards.py features > doc/features.md`。缺少其中任何一处，`make check` 都会失败。驱动需要的
   地址如果还没有哪一节提供，就成为一个新键：[pexpert/boards/README.md](../../pexpert/boards/README.zh.md)
   的“Adding a kind of data”列出了需要改动的七个地方。
3. **编译它**：针对组装好的目录树，一秒钟即可完成，不需要内核工具链：

   ```sh
   makedefs/syntax-check.sh --tree ../xnu-12377-darwin bsd/dev/board/KIND/NAME.c
   ```

4. **在主机上测试它。** 把示例的测试复制为 `tests/NAME_driver_test.c`，并把它的名字加入
   `tests/run.sh` 中的列表。测试在 `rd()` 和 `wr()` 后面放一个硬件模型，包含驱动自己的文件，每个进程运行
   一个场景。已有的模型：`tests/tlmm_model.h`（引脚）、`tests/spmi_model.h`（PMIC 仲裁器，也可以丢弃
   传输）、`tests/i2c_device_model.h`（两个引脚组成的总线上的一颗芯片）、`tests/rsc_model.h`（RPMh 的
   sequencer）、`tests/cmd_db_image.h`（命令数据库）。先写驱动绝对不能做的事的场景。然后故意破坏驱动，一次
   一行，确认每次都有一个场景失败（`tests/mutate.sh` 在副本中完成这件事，并说明是哪个场景发现了这处修改；
   `tests/mutants.py TEST SOURCE` 自己做简单的修改，并打印出没有被任何场景发现的那些）：无论驱动做什么都能
   通过的测试，什么也没有测试。在主机上，测试在地址和未定义行为 sanitizer 下运行：越过表的读取或未对齐的加载都会
   失败。
5. **加入构建**：在组装好的目录树的 `bsd/conf/files` 中加一行；在 `bsd/dev/board/core/Kconfig` 中为它加一个
   `config` 条目（[kconfig.zh.md](../building/kconfig.zh.md) 的“添加驱动”）；把它的启动函数作为 `bsd/dev/board/core/drivers.c`
   列表中的又一行，放在 `if (CONFIG_NAME)` 之下、它所依赖的驱动之后（这个列表是启动每个驱动的地方，按顺序进行；
   驱动自己决定是否有事要做），把收尾函数作为那里 `endings[]` 的一行；两者都在 `bsd/sys/board/drivers.h` 中声明。然后运行 `makedefs/export.sh`（[makedefs/README.md](../../makedefs/README.md)）。它能否在
   整个内核中编译和链接，只需一次构建即可知道，在任何 Linux 机器上都可以，不需要 theos：用 LLVM 的工具
   （[building.zh.md](../building/building.zh.md)）从头构建只需几分钟，`XNU_WARNINGS=1` 会显示编译器对这个文件的意见
   （HackiOS 自己的文件没有警告；请保持这样）。`make analyze-kernel` 对它们运行 clang 的静态分析器，并列出在
   HackiOS 代码行中发现的问题：赋值之前就使用的值、可能为空的指针、可能除以零的除法。它不知道 `uiomove()` 会填满
   给它的缓冲区，因此对每次读取都会报告；其余的都值得看一看。
6. **为它写文档**：在文件中用注释写出每个启动参数，形式为 `name=…`（`make docs` 把它们放进
   [boot-args.md](../boot/boot-args.md)），并在 [drivers.md](drivers.md) 中加一行。设备节点在 `bsd/sys/board/*.h` 中的
   接口如果被 Darwin 一侧编译使用，在 `userland/userland/src/board/` 中有一份副本：两处都要修改（`make lint` 会
   检查程序看到的两者是否相同）。
7. **在手机上**：先用级别 1。随修改一起附上日志行，并在设备包的 README 中写明看到了什么
   （[CONTRIBUTING.md](../../.github/CONTRIBUTING.md)）。

## 主机测试能说明什么，不能说明什么

它能说明驱动如何处理它读到的内容：接触了哪些寄存器、按什么顺序、拒绝了什么、是否做了清理。它运行的是内核所
编译的那个文件，既在主机上运行，也作为 arm64 代码运行。

它无法说明模型就是硬件。从 Linux 驱动中得到的寄存器布局，与根据同一来源写出的模型彼此一致，但不一定与手机一致。
手机上的级别 1 正是为此而设。
