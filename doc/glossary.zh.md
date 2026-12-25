# 术语表

> 英文原文：[glossary.md](glossary.md)，译自提交 9ec68a75。译文如与原文不一致，以原文为准。

文档和板级文件使用来自三个领域的词：本项目自己的词，Android 设备树和 Linux 驱动对 Qualcomm 平台的叫法，以及
Apple 的内核和 Darwin 的词。每个条目说明该术语的一般含义，必要时说明它在本仓库中出现在哪里。术语保留英文原文，
因为文档、键名和日志中用的都是英文；括号中是本译文使用的中文说法。

## 本项目

| 术语 | 含义 |
| --- | --- |
| **Assembled tree**（组装好的目录树） | 被编译的 XNU 源码树：Apple 固定版本的发布，复制进我们的文件并应用 `makedefs/patches/`。`makedefs/assemble.sh` 在仓库旁边生成它（`../xnu-12377-darwin`，或 `XNU_SRC` 所指的位置）；常常简称 "the tree"（目录树）。 |
| **Board**（板子） | 内核可以运行的一台机器：一部手机，或者模拟器。它由板级文件和 SoC 文件描述，构建时成为内核表中的一行，启动时按名称找到。 |
| **Board file**（板级文件） | 设备包的 `board.dts`：一台设备有什么。它的 SoC、它的 `features`，以及 `backlight { }`、`buttons { }`、`gpu { }`、`loader { }` 和 `boot { }` 等节。每个键都在 `pexpert/boards/_template/board.dts` 中有说明。 |
| **`build/boards` tables**（板子表） | `tools/boards.py gen` 根据现有的设备包和 SoC 文件写出的三个头文件：`board_table.h`（内核的）、`platforms.h`（加载器的）、`user_boards.h`（插入库的）。从不提交；每次构建自己生成。 |
| **`darwin-board`** | 加载器交给内核的设备树中的属性 `/chosen/darwin-board`：板子的名称。内核据此查找自己的那一行（`bsd/dev/board/core/board.c` 中的 `darwin_board()`）。 |
| **`darwin-renoir`** | 团队的工作目录树，没有公开。`userland/darwin/` 中的脚本在仓库旁边寻找它；见 [architecture.md](architecture.zh.md) 中的 "What is not in this repository"。 |
| **Device package**（设备包） | 一个目录 `NAME/`，含有一部手机的 `board.dts`、README 和说明。设备包保存在 `devices` 分支上；`tools/device.py add NAME` 把一个设备包复制到检出的 `pexpert/boards/NAME/` 中。见 [pexpert/boards/README.md](../pexpert/boards/README.zh.md)。 |
| **Device repository**（设备仓库） | 一部手机自己的、独立于本仓库的 git 仓库：顶层是它的设备包，还有 `BUILDING.md`、`.gitignore` 和每次推送时的检查（`tools/device.py init` 根据 `tools/samples/device-repo/` 生成），以及发布在 `images/` 中的镜像。`tools/device.py add --from URL` 和 `make phone FROM=URL` 从它构建。 |
| **`devices` branch**（`devices` 分支） | 保存设备包的 git 分支，每部手机一个目录，不含任何代码。主分支不描述任何手机。 |
| **Export**（导出） | 两个互不相关的命令。`makedefs/export.sh` 把在组装好的目录树中所做的工作取回到仓库的文件和 `makedefs/patches/`。`tools/device.py export` 把在检出中制作的设备包复制到 `devices` 分支的检出中。 |
| **Fake kernel**（假内核） | `tests/fakekernel/`：XNU 接口中刚好够用的一部分，使驱动自己的源文件能够作为主机程序编译和运行，面对的是它寄存器的模型。见 [tests/README.md](../tests/README.md)。 |
| **Feature**（功能） | 板级文件 `features` 列表中的一个名称，允许某个驱动在这块板子上启动（`cpufreq-epss`、`gpu-a660`、`touch-goodix`）。在内核中，它是 `bsd/dev/board/core/board.h` 中的一个 `DARWIN_HAS_...` 位，用 `darwin_board_has()` 查询。 |
| **I/O window**（I/O 窗口） | 覆盖 SoC 外设的一段物理地址范围，由加载器告诉内核。SoC 文件 `platform { }` 中的 `io-base` 和 `io-size`；设备树中没有它。 |
| **Identity**（身份信息） | Darwin 被告知自己运行在哪一款 iPhone 上：型号、屏幕、振动和相机闪光灯，复制自某个 iPhone IPSW 中的设备树（`boot/loader/mkidentity.py`）。这是 Apple 的数据：构建进加载器，供构建者自己的手机使用（`identity.h`），或者放在 payload 中（`identity` 条目，`tools/image.py personalize`），从不出现在发布的内容中。不要与单台设备的序列号和 ECID 混淆（启动参数中的 `identity=`，`tools/identity.py`）。 |
| **Image**（镜像） | 一部手机的加载器、内核和启动参数组成的一个文件（`tools/image.py build`，[images.md](building/images.md)）：`NAME.payload`，以及包含手机 UEFI 的 `boot.img`，另有一个记录了内容的 `manifest.json`。 |
| **Inserted library**（插入库） | 本项目的一个小型库，内核在某个指定的 Darwin 进程启动时把它放进去（`kern.exec_inject`）；也叫 injected（注入）。源码在 `userland/darwin/userland/inject_*.c`；小镜像的 `etc/inject.conf` 说明哪个进程得到哪个库。 |
| **Loader**（加载器） | `boot/loader/`：一个扮演 iBoot 角色的 UEFI 应用程序。它在 RAM 中找到 payload，构建 Apple 格式的设备树和 `boot_args`，指明板子并跳转到内核；之后接收内核的日志。 |
| **Look-only level**（只读级别） | 驱动启动参数的一个取值，此时它读取并记录日志，但什么也不写，通常为 1（`backlight=1`、`ddr=1`、`thermal=1`）。文档中写作 "look only"、"reads only" 或 "only looks"。 |
| **Overlay** | HackiOS 加到 XNU 中的文件，作为普通源码保存在它们在 Apple 源码树中的路径上（`bsd/`、`osfmk/`、`iokit/` 等；列表在 `makedefs/lib.sh`）。不是设备树 overlay；[porting.zh.md](porting/porting.zh.md) 提到过一次后者。 |
| **`pacstrip`** | `tools/arm64/pacstrip.c`：把 Mach-O 或 dyld 共享缓存中的每条 PAC 指令改写为对应的普通指令，并重新计算代码签名的页哈希，使 arm64e 代码能在没有指针认证的核心上运行。 |
| **Part driver**（部件驱动） | 为某个部件按某部手机的接线方式编写的驱动，例如触摸控制器或功放。它只在列入了其功能的板子上运行；[drivers.md](drivers/drivers.md) 的 Portability 一栏中写作 "part"。 |
| **Payload** | 加载器启动的东西：内核、镜像和启动参数放在 RAM 的一个块中，格式在文档中称为 "XNUP"。由 `boot/loader/mkpayload.py` 打包。 |
| **`darwin_*`** | 本项目符号（函数、类型、`/dev` 节点）的前缀。本项目的文件则放在自己的目录中（`bsd/dev/board/`、`bsd/sys/board/`）。它与代码是为哪部手机写的无关：那由板子决定。 |
| **Resident loader**（常驻加载器） | 在内核运行期间留在内存中的加载器，内核返回时取得日志，并通过 USB 接收下一次运行。`boot/loader/` 就是这样工作的；文档也用这个名称指 `darwin-renoir` 中一个单独的 USB 加载器。 |
| **Small image**（小镜像） | 小型 APFS 根镜像（`/darwin`）：本项目自己的根目录树，含插入库、固件目录和 `etc/inject.conf`。由 `userland/darwin/userland/root26-darwin.sh` 构建；也叫 root image（根镜像，`userland/darwin/tools/boot26.py` 的 `--root`）。 |
| **SoC file**（SoC 文件） | 设备包的 `soc.dtsi`：其芯片的各个模块在哪里（中断控制器、核心、时钟控制器、DSI 控制器、传感器）。使用该芯片的每个设备包都有一份副本。每个键都在 `pexpert/boards/_template/soc.dtsi` 中有说明。 |
| **Stand-in**（替代品） | 代替某个闭源或缺失之物的代码。主要是 `iokit/Kernel/` 中 Apple 闭源内核扩展的替代品（名为 `Mini...` 的文件）；也包括测试中虚构的手机，以及 Apple `iig` 的替代品。 |
| **System image**（系统镜像） | 含有 Darwin 本身的大型 APFS 镜像：从 IPSW 中挑选的文件，其中每个 arm64e Mach-O 和共享缓存都经过 `pacstrip` 处理，还有 launchd 的任务。由 `userland/darwin/tools/mkimage26.py` 构建；[ram-budget.md](vm/ram-budget.md) 讨论它的大小。 |
| **Tests' phones**（替身手机） | `tests/devices` 中虚构的板子（`phone-cmd`、`phone-video`、`phone-keys`、`phone-scmi`、`phone-buses`、`phone-i2c`、`phone-spi`），主机测试针对它们运行，而不是针对真实的设备包。它们的名称不是真实的，所以真实的设备包永远不会与它们冲突。 |
| **Topic patch**（主题补丁） | `makedefs/patches/` 中的补丁之一，按主题分组保存对 Apple 自己文件的修改。`makedefs/patches/series` 说明哪个文件属于哪个补丁；`makedefs/export.sh` 重新生成它们，所以不要手工编辑。 |

## Qualcomm、Android 和 Linux

| 术语 | 含义 |
| --- | --- |
| **Adreno** | Qualcomm 的 GPU 系列。这里的驱动针对 A660 系列（642、642L、643、660）：功能 `gpu-a660`，SoC 文件中的 `adreno { }` 说明其模块的位置，板级文件中的 `gpu { }`，`bsd/dev/board/gpu/adreno.c`。 |
| **ADSP**（音频 DSP） | SoC 中一个独立的信号处理器，运行 Qualcomm 签名的音频固件；电池管理服务也在它后面。功能 `adsp`，板级文件中的 `adsp { }`，`bsd/dev/board/soc/adsp.c`。 |
| **BCM**（总线时钟管理器） | 代表某条总线或内存时钟的 RPMh 资源；各个系统为自己需要的带宽在它上面投票。功能 `ddr-rpmh` 为内存的 BCM 投票，按名称在命令数据库中查找。 |
| **CBCR**（时钟分支控制寄存器） | Qualcomm 时钟控制器中打开某个时钟分支并显示它是否在运行的寄存器。SoC 文件 `clocks { }` 中以 `_cbcr` 结尾的键；偏移来自 Linux 的时钟驱动。 |
| **cmd-db**（命令数据库） | 启动固件留在保留内存中的一张表，把 RPMh 资源的名称映射到它们的地址。SoC 文件 `rpmh { }` 中的 `cmd-db` 和 `cmd-db-size`。 |
| **Command mode and video mode**（命令模式和视频模式） | DSI 面板接收画面的两种方式。命令模式面板有自己的帧存储，有新帧时才发送给它；视频模式面板则持续接收像素。`backlight { }` 中的 `panel-mode`；功能 `display-scan` 用于命令模式。 |
| **DCS**（MIPI Display Command Set） | DSI 面板能理解的标准命令；命令 0x51 设置亮度。板级文件中背光的 `type = "dcs"`；[backlight.md](drivers/backlight.md)。 |
| **Device tree**（设备树） | 引导加载程序交给 Linux 的硬件描述：带有地址和属性的节点，源文件为 `.dts`。`tools/boards.py new --dts` 根据手机的设备树生成板级文件和 SoC 文件的初稿（`tools/devicetree.py`）。Apple 格式的设备树是另一回事：见 Apple 一节。 |
| **DISPCC**（显示时钟控制器） | 含有显示子系统的时钟和电源开关的 SoC 模块。SoC 文件 `clocks { }` 中的 `dispcc` 和 `dispcc_mdss_*` 键；偏移来自 Linux 的 `dispcc-*.c`。 |
| **DSI**（MIPI Display Serial Interface） | SoC 与面板之间的串行链路，以及 SoC 中驱动它的控制器。SoC 文件 `display { }` 中的 `dsi0`；`dcs` 背光通过它发送命令。 |
| **DSU**（Dynamic System Update） | Android 启动以文件形式保存在 userdata 中的系统镜像的方式。加载器通过 Android 的 `lp_metadata` 给出的区段在那里找到 Darwin 系统镜像（`boot/loader/src/dsu_*.c`），并且只通过这些区段写入。 |
| **EE**（执行环境） | PMIC 仲裁器用来识别共享它的各个系统（引导加载程序、基带、操作系统）的编号；它决定哪些通道和中断属于该系统。`spmi { }` 中的 `ee`，设备树的 `qcom,ee`。 |
| **EPSS** | Qualcomm 控制 CPU 频率的硬件模块：它为每个核心分组保存一张频率表，被告知需要哪一行时，自己切换时钟和电压。SoC 文件中的 `cpufreq { }`，功能 `cpufreq-epss`，`bsd/dev/board/cpufreq/cpufreq.c`。 |
| **fastboot** | Android 引导加载程序的 USB 协议，以及使用它的主机工具。`fastboot boot` 把一个镜像发送到 RAM 中并启动，而不写入存储：UEFI 就是这样启动的。加载器使用同样的协议接收下一次运行。 |
| **GCC**（全局时钟控制器） | SoC 的主时钟控制器，不是编译器。SoC 文件 `clocks { }` 中的 `gcc` 和 `gcc-disp-ahb-cbcr`；偏移来自 Linux 的 `gcc-*.c`。 |
| **GDSC**（globally distributed switch controller） | SoC 某个模块的电源开关，由时钟控制器中的一个寄存器（GDSCR）控制。`clocks { }` 中的 `dispcc-mdss-gdscr` 是显示模块的。 |
| **GICv3**（Arm 通用中断控制器第 3 版） | 中断控制器：一个分发器，每个核心一个重分发器。SoC 文件 `platform { }` 中的 `gic-dist` 和 `gic-redist`；`osfmk/arm64/gic_v3_irq.c`。 |
| **GMU**（图形管理单元） | Adreno 旁边的一个小处理器，运行自己的固件，管理 GPU 的电源和时钟频率。`adreno { }` 中的 `gmu`；它的固件是 `gpu { }` 所指目录中的 `a660_gmu.bin`。 |
| **GPUCC**（GPU 时钟控制器） | GPU 模块的时钟控制器。SoC 文件 `adreno { }` 中的 `gpucc`；`gpu { }` 中的 `gcc-debug-gpucc` 是它在 GCC 调试多路选择器中的位置。 |
| **INTF** | 显示处理器的接口模块：它为一个输出（例如一条 DSI 链路）产生时序，并对行和帧计数。`display { }` 中的 `intf1`，为功能 `display-scan` 而读取。 |
| **kgsl**（Kernel Graphics Support Layer） | Qualcomm 用于 Adreno 的 Android 驱动。它的设备树节点（`qcom,kgsl-3d0`、`qcom,gmu`）及其 reg-names 是 `adreno { }` 中地址的来源；见 `pexpert/boards/_template/soc.dtsi`。 |
| **KPDPWR_N, RESIN_N** | PMIC 开机模块的两个按键输入：KPDPWR_N 是电源键，RESIN_N（"reset in"）通常是音量减。为功能 `buttons-pmic` 而读取，经由 `buttons { }` 中的 `pon`。 |
| **liblp** | Android 用于 `super` 分区开头元数据的库，元数据说明各个逻辑分区（system、vendor 等）在其中的位置。 |
| **LPASS**（低功耗音频子系统） | 含有音频 DSP 接口的 SoC 模块：编解码器的宏、SoundWire 主控和音频引脚。其各模块的位置在 SoC 文件的 `lpass { }` 中。 |
| **MDSS, MDP**（Mobile Display Subsystem, Mobile Display Processor） | MDSS 是 SoC 的整个显示模块；MDP 是其中合成画面并向各接口送出数据的部分。它们出现在键名（`dispcc_mdss_*`）和 [backlight.md](drivers/backlight.md) 中。 |
| **Mesa, freedreno** | Mesa 是开源图形库；freedreno 是它的 Adreno 驱动，针对 Linux 的 msm 内核接口编写。`userland/darwin/userland/mesa26e.sh` 构建 Mesa，`iokit/Kernel/BoardGPU.cpp` 向它提供那个接口。 |
| **MI2S, TDM** | SoC 的串行音频端口：一个位时钟、一个帧同步（字选择）和一条或多条数据线。扬声器功放从其中一个端口接收声音；它使用哪四个引脚，见板子 `speaker { }` 的 `sound-pins`。 |
| **MPIDR** | 存放核心标识编号的 Arm 寄存器；设备树中 `cpu@` 节点的 `reg` 取自它。`platform { }` 中的 `core-shift` 说明核心编号在其中的位置。 |
| **Mu-Silicium** | 一个面向 Qualcomm 手机的开源 UEFI 固件项目，逐个设备移植。用 `fastboot boot` 启动的一个移植版本，就是加载器运行于其上的 UEFI；[porting.zh.md](porting/porting.zh.md)，第 2 步。 |
| **PDC**（电源域控制器） | SoC 常开部分中的一个定序器，在其余部分休眠时执行电源变化。这里只用到 GPU 的：SoC 文件 `adreno { }` 中的 `pdc`，由 GMU 使用。 |
| **PMIC**（电源管理芯片） | 产生各路供电电压的配套芯片，也带有按键、GPIO 和闪光灯模块。通过 SPMI 访问；板级模板中提到了 PM8350 和 PMK8350。 |
| **PMIC arbiter**（PMIC 仲裁器） | 拥有 SPMI 总线、并在 SoC 的各个系统之间共享它的 SoC 模块；一个系统通过观察者通道读取 PMIC 寄存器，通过自己的通道写入。SoC 文件中的 `spmi { }`；`tests/spmi_model.h` 对它建模。 |
| **PON**（power-on，开机模块） | 处理开机和复位、带有按键输入 KPDPWR_N 和 RESIN_N 的 PMIC 模块。板级文件 `buttons { }` 中的 `pon` 是它的 SPMI 地址。 |
| **PSCI**（Power State Coordination Interface） | Arm 用于启动和停止核心的标准固件调用，通过 SMC 或 HVC 发出。SoC 文件 `platform { }` 中的 `psci`；`osfmk/arm64/psci_smp.c` 用它启动其他核心。 |
| **QFPROM** | SoC 的熔丝：在工厂一次性写入、作为寄存器读取的位，其中包括速度分档。`adreno { }` 中的 `qfprom`；`gpu { }` 中的 `speed-fuse` 和 `gaming-fuse` 是其中的位置。 |
| **RPMh**（Resource Power Manager, hardened） | SoC 中拥有共享资源（例如稳压器、时钟和总线带宽）的部分。每个系统向它发送投票，它应用投票的总和。SoC 文件中的 `rpmh { }`，功能 `ddr-rpmh`。 |
| **RSC**（资源状态协调器） | 一个系统向 RPMh 发送投票所经过的模块；文档称之为 sequencer（定序器）。`rpmh { }` 中的 `rsc` 是应用处理器的，即设备树中的 `apps_rsc`。 |
| **shima, yupik** | Qualcomm 对 SM7350（Snapdragon 780G）和 SM7325（Snapdragon 778G）的代号，Android 设备树和 Linux 文件名中使用。即这两种芯片的设备包中的 `soc.dtsi`。 |
| **SMMU**（系统内存管理单元） | Arm 的 IOMMU：它转换设备使用的地址，使设备只能访问为它映射的内存。`adreno { }` 中的 `smmu` 是 GPU 自己的。 |
| **SoundWire** | MIPI 在 SoC 与编解码器之间的双线音频总线；麦克风的编解码器（WCD938x）就在一条 SoundWire 上。 |
| **Speed bin**（速度分档） | 芯片在工厂被分到的等级，记录在熔丝中，决定它可以运行的频率。板级文件 `gpu { }` 中的 `speed-fuse`、`speeds-khz`、`speed-bins` 和 `alt-bins`。 |
| **SPMI**（System Power Management Interface） | MIPI 在 SoC 与其 PMIC 之间的双线总线。`buttons { }` 用从设备号左移 8 位，加上寄存器地址的高字节，来指定一个外设。 |
| **TCS**（触发命令集） | RSC 中的一组命令槽；写入同一组的命令会一起发送给 RPMh。有 active、sleep 和 wake 三种。`rpmh { }` 中的 `tcs-offset`；文档称之为 slot sets（槽组）。 |
| **TrustZone** | Arm 的安全世界，SoC 的安全固件在其中运行，操作系统无法触及。它校验签名固件，例如 zap shader：`gpu { }` 中的 `zap-must-authenticate`。 |
| **TSENS** | Qualcomm 的温度传感器控制器：一个模块读取分布在芯片各处的许多传感器。SoC 文件 `thermal { }` 和 `adreno { }` 中的 `tsens`；`bsd/dev/board/power/thermal.c`，[thermal.md](drivers/thermal.md)。 |
| **UEFI** | 标准固件接口：提供帧缓冲和各种服务，并运行应用程序。在手机上，它是从 RAM 启动的一个 Mu-Silicium 移植版本；加载器是一个 UEFI 应用程序，根据 UEFI 报告的帧缓冲识别它的板子。 |
| **virtio** | 模拟器向客户机提供的设备的标准：网络、块设备、输入、声音。功能 `virtio`，用于模拟器的板子（`pexpert/boards/qemu-virt`），不用于手机。 |
| **WCD938x** | Qualcomm 用于耳机和麦克风的音频编解码芯片，位于 SoundWire 上。它与 SoC 相连的唯一引脚是复位：板子 `mic { }` 的 `codec-reset`。 |
| **WCN6750, WPSS** | 一款 Qualcomm Wi-Fi 和蓝牙射频芯片，以及 SoC 自己的 Wi-Fi 处理器（WPSS），后者的固件驱动前者。DSP 的内存、射频的引脚和供电的名称在板子的 `wifi { }` 中。 |
| **Zap shader** | 一个由 TrustZone 校验并加载的小型签名镜像，没有它，Adreno 的 3D 核心会一直锁定在安全模式。`gpu { }` 所指固件目录中的 `a660_zap.*`；它是为某一部手机签名的。 |

## Apple

| 术语 | 含义 |
| --- | --- |
| **AIR** | Apple 的着色器位码，Metal 着色器在 `.metallib` 中以这种形式保存。从它到 Adreno 的编译器在 `userland/` 中；[metal-glass.md](graphics/metal-glass.md)。 |
| **AMFI**（Apple Mobile File Integrity） | Apple 的闭源内核扩展，执行代码签名策略：程序可以带着哪些签名和权限运行。替代品在 `libkern/amfi/` 中。 |
| **APFS**（Apple File System） | Darwin 的文件系统。内核在 `bsd/miscfs/apfs/` 中有自己的实现，从 RAM 读取 Darwin 镜像；镜像是 `.apfs` 文件。 |
| **AppleKeyStore** | Apple 的闭源内核扩展，保存密钥包和由密码派生的密钥。它的替代品 `iokit/Kernel/MiniAppleKeyStore.cpp` 呈现一台没有设置密码的设备。 |
| **arm64e** | 使用指针认证的 Apple arm64 ABI 变体；Darwin 自己的代码为它编译。这里的内核是普通 arm64，在没有 PAC 的核心上，arm64e 程序要先经过 `pacstrip`。 |
| **backboardd** | 拥有显示和输入的 Darwin 守护进程：CoreAnimation 的渲染器在其中运行，它把触摸和按键传递出去。它在 launchd 之后、SpringBoard 之前启动。 |
| **boot-args**（启动参数） | 引导加载程序传给 XNU 的一行 `name=value` 词。这里的每个驱动都等待其中一个；[boot-args.md](boot/boot-args.md) 列出它们，由 `tools/bootargs.py` 生成。带下划线的 `boot_args` 是加载器为内核填写的结构。 |
| **cctools** | Apple 处理 Mach-O 文件的开源工具。由 theos 提供的、带链接器的移植版本，在 Linux 上按团队的构建方式链接内核；LLVM 的 `ld64.lld` 和 `llvm-libtool-darwin` 可以代替它们（`makedefs/host/llvm`）。 |
| **Code signature**（代码签名） | Mach-O 中含有每页代码哈希的部分（CodeDirectory），由内核校验。ad hoc 签名有哈希但没有证书。`pacstrip` 重新计算哈希；`ldid` 为本项目自己的程序做 ad hoc 签名。 |
| **CoreAnimation** | 在 backboardd 中把界面的各个图层合成为画面的 Darwin 框架（QuartzCore）。它用 Metal 或软件渲染器绘制；[metal-glass.md](graphics/metal-glass.md)。 |
| **corecrypto** | Apple 的密码学库，内核和用户空间中各有一份。内核的那份不在 XNU 的发布中：替代品在 `osfmk/minicrypto/` 中。`userland/darwin/tools/fips26.py` 处理用户空间那份的自检。 |
| **cryptex** | 一种密封的磁盘镜像，Darwin 用它在根文件系统之外发布系统的一部分：含有 dyld 共享缓存的 OS cryptex，以及 App cryptex。在解开的 IPSW 中，它们是 `cryptex/os` 和 `cryptex/app`。 |
| **Device tree (Apple format)**（Apple 格式的设备树） | XNU 自己对机器的描述，二进制格式与 Linux 的不同，通常由 iBoot 构建。这里由加载器构建；`/chosen/darwin-board` 是它的属性之一，`boot/loader/mkidentity.py` 生成的头文件（`identity.h`）保存着取自 iPhone 设备树的内容。 |
| **DriverKit** | Apple 用于在用户空间运行驱动的框架。XNU 的构建需要它的头文件（来自 macOS SDK）和生成器 `iig`：`makedefs/build.sh` 获取头文件，`makedefs/syntax-check.sh` 通过 `--driverkit DIR` 使用它们。 |
| **dyld shared cache**（dyld 共享缓存） | 一组大文件，Darwin 几乎所有的系统库都预先链接在其中；动态链接器 dyld 把它映射到每个进程中。`pacstrip` 改写它的一份副本；[ram-budget.md](vm/ram-budget.md) 测量它。 |
| **iBoot** | Apple 的引导加载程序：在 iPhone 上，它加载内核并构建其设备树和 `boot_args`。`boot/loader/` 中的加载器扮演它的角色。 |
| **iig** | Apple 的闭源接口生成器：在 XNU 的构建过程中，把 DriverKit 的 `.iig` 文件转换成头文件和代码。`makedefs/host/` 中有一个代替它的替代品，`makedefs/iig-impl/` 中是它本应生成的代码。 |
| **IOKit** | XNU 的 C++ 驱动框架：驱动是与设备注册表匹配的对象，用户空间以服务的形式访问它们。其源码在目录树的 `iokit/` 下；新增的部分在 `iokit/Kernel/` 中。 |
| **IOMobileFramebuffer** | Darwin 上 Apple 闭源的显示驱动系列：用户空间把要显示到面板上的 surface 交给它，并从它获得 vsync。替代品是 `iokit/Kernel/MiniIOMobileFramebuffer.cpp`。 |
| **IOSurface** | 由内核管理、在进程、显示和 GPU 之间共享的像素缓冲区。Apple 的驱动是闭源的；替代品是 `iokit/Kernel/MiniIOSurface.cpp`。 |
| **IPSW** | Apple 为某台设备发布的固件文件：一个包含根文件系统、cryptex 等内容的压缩包。Darwin 在你自己的机器上从中解出，永远不是仓库的内容；[userland/darwin/README.md](../userland/darwin/README.md)。 |
| **Kernel extension**（内核扩展） | 加载到 XNU 中的模块，也叫 "kext"。iPhone 的大多数驱动是不在 XNU 发布中的闭源内核扩展，因此需要替代品。 |
| **launchd** | Darwin 的第一个用户进程。它运行启动任务，并根据任务文件（plist）启动每个守护进程和代理。`userland/darwin/userland/root26-darwin.sh` 生成这些任务，系统镜像携带它们。 |
| **Liquid Glass** | 较新的 Darwin 界面中半透明的玻璃状材质。文档针对 Darwin 27 讨论它，在那里只有 CoreAnimation 的 Metal 渲染器会绘制它；[metal-glass.md](graphics/metal-glass.md)。 |
| **Mach-O** | Apple 系统上程序、库和内核的文件格式。由 cctools 的链接器（theos）或 LLVM 的链接器写出；`pacstrip` 和各个镜像构建工具读取它。 |
| **Metal** | Apple 访问 GPU 的编程接口。Darwin 通过一个 Metal 设备插件找到 GPU；启动参数 `metal=1` 允许指定一个，[metal-glass.md](graphics/metal-glass.md) 说明已有的内容。 |
| **mig**（Mach Interface Generator） | 根据 `.defs` 文件为 Mach 消息接口写出 C 代码的工具。内核构建所需的主机工具之一；由 `makedefs/deps/stage1.sh` 构建。 |
| **MobileGestalt** | 回答设备是什么、能做什么（例如相机是否有闪光灯）的 Darwin 库。它在 [boot-args.md](boot/boot-args.md) 的 `torch` 下出现过一次。 |
| **PAC**（指针认证） | ARMv8.3 的一项特性：把签名写进指针未使用的高位，使用前校验。arm64e 代码依赖它。对于没有它的核心，`tools/arm64/pacstrip.c` 改写指令，`osfmk/arm64/a64emu.c` 模拟剩下的少数几条。 |
| **Platform expert**（平台专家） | 代表机器本身的 IOKit 对象：它发布 CPU，并回答诸如当前时间之类的问题。这里是 `iokit/Kernel/GenericARMPE.cpp`。 |
| **Registry**（注册表） | IOKit 的设备、驱动及其属性组成的树，用户空间可以读取；设备树出现在其中。插入库从那里的 `/chosen/darwin-board` 读取板子的名称。 |
| **SDK** | Apple 为某个平台构建软件所用的头文件和库桩。构建使用 theos 附带的 iPhoneOS SDK，以及 macOS SDK 中的 DriverKit 头文件；[building.zh.md](building/building.zh.md)。 |
| **SpringBoard** | 作为主屏幕和锁屏、并管理其他应用窗口的 Darwin 应用。本项目的几个库被插入其中（`userland/darwin/userland/`）。 |
| **sysctl** | BSD 的具名内核变量，用同名工具按名称读写。这里的驱动发布 `hw.board`、`hw.backlight` 和 `hw.thermal`。 |
| **theos** | 在 Linux 上构建 Darwin 软件的第三方工具链，不是 Apple 的。它提供 Mach-O 链接器、iPhoneOS SDK 和 `ldid`；内核构建和 `userland/darwin/` 中的脚本通过 `THEOS` 找到它。内核构建可以不用它（[building.zh.md](building/building.zh.md)）。 |
| **XNU** | Apple 的内核：Mach、BSD 和 IOKit 合为一体。Apple 发布它的源码，但不含 iPhone 的驱动；`makedefs/UPSTREAM` 固定所用的发布版本，再在其上加入我们的文件和 `makedefs/patches/`。 |
