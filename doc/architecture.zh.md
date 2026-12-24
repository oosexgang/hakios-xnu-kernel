# 架构

> 英文原文：[architecture.md](architecture.md)，译自提交 50f8b5a9。译文如与原文不一致，以原文为准。

各个部分如何组合在一起，以及每一部分在仓库中的位置。改动任何东西之前请先读本文；
[porting.zh.md](porting/porting.zh.md) 是移植新设备的分步指南。

## 启动链

![启动链：原厂 fastboot、UEFI、加载器、内核、Darwin 用户空间](assets/boot-chain.svg)

更详细地：

```
stock fastboot ──"fastboot boot"──► UEFI
                                      ├─ Mu-Silicium (existing path)
                                      └─ Redwood U-Boot (menu, EFI services, USB shell; RAM-only)
                                      │
                                      ▼
                         loader (boot/loader/, a UEFI application)
                           - finds its board by the framebuffer the UEFI reports
                           - builds the Apple-format device tree and boot_args
                           - passes the board's name in /chosen/darwin-board
                           - stays resident: receives the kernel's log, takes the next run over USB
                                      │
                                      ▼
                         kernel (makedefs/: Apple's XNU + overlay + patches)
                           - looks its board up in the generated table (darwin_board())
                           - starts only the drivers the board lists and the boot-args ask for
                           - the root file system and /var live in RAM
                                      │
                                      ▼
                         Darwin user space, unmodified apart from pointer authentication
                           - launchd → backboardd → SpringBoard → apps
                           - small libraries of ours are inserted into a few processes (userland/darwin/userland/)
```

图中各层：

- 原厂 fastboot 用 `fastboot boot` 启动 UEFI：Mu-Silicium（现有的途径），或者 Redwood 的 U-Boot（菜单、EFI 服务、
  USB shell；只在内存中）。
- 加载器（`boot/loader/`，一个 UEFI 应用）：根据 UEFI 报告的帧缓冲找到自己的板子；构建 Apple 格式的设备树和
  boot_args；在 `/chosen/darwin-board` 中传递板子的名字；常驻：接收内核的日志，通过 USB 接收下一次运行。
- 内核（`makedefs/`：Apple 的 XNU 加上 overlay 和补丁）：在生成的表中查找自己的板子（`darwin_board()`）；只启动板子
  列出的、并且启动参数要求的驱动；根文件系统和 `/var` 都在内存中。
- Darwin 用户空间，除指针认证之外未经修改：launchd → backboardd → SpringBoard → 应用；我们的一些小库被注入到
  少数几个进程中（`userland/darwin/userland/`）。

内核结束或 panic 时，它返回到加载器，加载器仍然保持着手机的 USB 连接。重启后回到 Android。

POCO X5 Pro 的 U-Boot 途径，见组织的 `hakios-uefi` 仓库（其中的 U-Boot 指南），它和该板子的其余固件一起从本仓库
移了出去。U-Boot 提供 EFI 环境和命令行 shell；`loader.efi` 仍然负责交接给 XNU。

## 三层，三类改动

| 层 | 位置 | 何时改动 |
| --- | --- | --- |
| **设备数据** | 每台手机一个设备包（`NAME/board.dts` 和 `NAME/soc.dtsi`，保存在 `devices` 分支上） | 新手机，或新 SoC。没有代码。 |
| **部件的驱动** | `bsd/dev/board/` | 手机上有一个还没有人写驱动的部件（触摸控制器、功放）。 |
| **移植本身** | `makedefs/patches/`、我们在内核中的其他文件、`boot/loader/`、`userland/darwin/` | Apple 的内核或 Darwin 变了，或者移植有了新的认识。对所有设备都相同。 |

目标是：一台新手机，无论 SoC 已知还是全新，都只需改动第一行。还做不到的地方，[drivers.md](drivers/drivers.md) 逐个驱动
说明。

## 设备数据

![设备包和 SoC 文件在构建时变成三张表；启动时加载器给出板子的名字，内核找到它那一行](assets/device-data.svg)

```
device packages                     tools/boards.py gen        build/boards/board_table.h  (the kernel's table)
  (NAME/board.dts, NAME/soc.dtsi) ──────────────────────►      build/boards/platforms.h           (the loader's)
  from the devices branch, or any    (run by the builds)        build/boards/user_boards.h       (the injected libraries')
  directory on the search path
```

即：设备包（`NAME/board.dts`、`NAME/soc.dtsi`，来自 `devices` 分支或搜索路径上的任何目录）经 `tools/boards.py gen`
（由各个构建自动运行）生成三个文件：`board_table.h`（内核的表）、`platforms.h`（加载器的）和 `user_boards.h`
（注入库的）。

- 仓库本身不描述任何手机。主分支上的 `pexpert/boards/` 中有模拟器的板子（`pexpert/boards/qemu-virt/`）
  和一个模板（`pexpert/boards/_template/`）。
- 一台手机就是一个**设备包**：一个目录 `NAME/`，其中有它的 `board.dts`、`soc.dtsi`、README 和笔记。
  设备包保存在 `devices` 分支上，每台手机一个目录。
  `tools/device.py add renoir`（或 `make device DEVICE=renoir`）把一个设备包复制到检出目录的
  `pexpert/boards/NAME/`，git 在那里忽略它：设备包在保存它的地方修改。`tools/device.py available` 列出分支上
  有哪些，`list` 列出这里有哪些，`remove` 移除一个，`--from SOURCE` 从某个目录、另一个分支或提交中取设备包。
- `tools/boards.py` 在 `pexpert/boards/`、`--devices DIR` 以及环境变量 `DARWIN_DEVICES`（写法同 `PATH`）的
  各个目录中查找设备包。
- **板级文件**说明设备有什么：它的 SoC、可以启动的驱动（`features`）、面板亮度如何设置、温度下限、加载器如何
  识别它、它的默认启动参数。
- **SoC 文件**说明芯片的各个模块在哪里：中断控制器、核心、时钟控制器、DSI 控制器、温度传感器、CPU 调频模块、
  SoC 自己的引脚、PMIC 仲裁器、RPMh、SMMU、通往其他处理器的途径、存储控制器、摄像头和音频子系统的模块。每个设备包
  带有自己的一份：同一颗芯片的两台手机有相同的文件，`tools/boards.py new` 从已有该文件的设备包中复制。驱动从这里
  取得这些地址；驱动代码中仍然写着的唯一地址，是触摸控制器所接的串口，那是该部件的接线。
- `tools/boards.py new` 根据手机的 Android 设备树生成这两个文件，之后可以用 `tools/boards.py compare` 把它们与
  设备树对照。
- 生成的文件不提交。`tools/boards.py gen` 把它们写入 `build/boards/`（git 忽略）或 `--out` 给出的目录，每个构建
  都会自己运行它，有些写入自己的目录：`makedefs/build.sh`（它把内核的表放进组装好的源码树，作为
  `bsd/dev/board/board_table.h`，只在有变化时）、`boot/loader/build.sh`、`userland/darwin/userland/inj26.sh`、
  `makedefs/syntax-check.sh` 和 `tests/run.sh`。因此内核、加载器和库认识的，是构建时在场的那些设备包中的板子，
  数据和代码不会脱节。没有任何设备包时构建，它们只认识模拟器的板子。
- 主机上的测试不使用真实的手机。它们针对 `tests/devices/` 中的七个替身运行：`phone-cmd`（sm7350 上的命令模式
  面板）、`phone-video`（sm7325 上的视频模式面板，列出了所有部件驱动）、`phone-keys`（在一颗虚构的芯片上，部件
  接在与前两台不同的引脚和总线上：部件驱动的测试也在这里运行，所以代码中遗留的某台手机的值会暴露出来）、
  `phone-scmi`（一颗虚构的芯片，核心的频率由固件通过 SCMI 管理）、`phone-buses`（一颗虚构的芯片，PMIC 仲裁器为
  第 7 版，手机的 PMIC 在它的第二条总线上）、`phone-i2c`（一颗只有引脚和 RPMh 的虚构芯片，手机的触摸控制器接在
  I2C 上）以及 `phone-spi`（一颗虚构的芯片，SPI 上的触摸控制器没有自己的复位和供电）。
- 启动时内核按 `/chosen/darwin-board` 找到自己那一行。驱动在启动前询问 `darwin_board_has(DARWIN_HAS_…)`，并从
  `darwin_board()` 读取地址。不在表中的板子没有任何功能：在没有人描述过的机器上，不会碰任何手机的东西。

细节和每一个键：[pexpert/boards/README.md](../pexpert/boards/README.zh.md)、
`pexpert/boards/_template/board.dts` 和 `pexpert/boards/_template/soc.dtsi`。

## 内核

| 路径 | 内容 |
| --- | --- |
| `makedefs/UPSTREAM` | Apple 的发布版本，按提交固定。 |
| `bsd/`、`osfmk/`、`iokit/`、`libkern/`、`pexpert/`、`config/` | HackiOS 添加的文件，作为普通源文件放在 XNU 源码树中各自的位置。 |
| `makedefs/patches/` | 对 Apple 自己文件的改动，按主题分为 7 个补丁（`makedefs/verify.sh` 打印每一侧有多少文件）。 |
| `makedefs/assemble.sh`、`export.sh`、`verify.sh` | 生成要编译的源码树；把改动取回来；检查往返一致。 |
| `makedefs/syntax-check.sh` | 用任意 clang 编译 HackiOS 添加的代码，检查语法、类型以及打印内容的格式。 |
| `makedefs/build.sh`、`deps/`、`host/`、`iig-impl/` | 在 Linux 上的构建。 |

overlay 提供的内容，按启动时遇到的顺序：

1. **平台**（`osfmk/arm64/`）：GICv3 中断，用 PSCI 启动其他核心，带着日志返回加载器，模拟 ARMv8.2 核心所缺的
   少数几条 arm64e 指令。
2. **Apple 闭源内核扩展的替代品**（`iokit/Kernel/`、`libkern/amfi/`、`osfmk/minicrypto/`）：平台专家
   （platform expert）、IOSurface、IOMobileFramebuffer、AppleKeyStore、网络栈的注册表一侧、代码签名策略、加密。
3. **文件系统**（`bsd/miscfs/apfs/`、`ramfs/`）：一个从内存中读取 Darwin 镜像的 APFS 实现，以及用于
   `/private/var` 的内存文件系统。
4. **驱动**（`bsd/dev/`）：显示和 GPU、触摸、按键、电池、声音、摄像头、Wi-Fi、存储、CPU 调频、背光、温控。每个
   驱动在其启动参数要求之前什么也不做。它们都从一个列表 `bsd/dev/board/core/drivers.c` 启动，`bsd_init()` 调用它一次：
   这个列表不了解任何板子，由驱动自己决定是否有事可做。
5. **驱动共用的部分**（`bsd/dev/board/core/` 和 `bsd/dev/board/soc/` 的头文件）：板子的数据、日志、寄存器、等待、SoC 的引脚、PMIC 仲裁器的
   协议、RPMh 的命令数据库和对它的请求、通往其他处理器的途径（共享内存、SMP2P、GLINK 的队列和消息、QRTR 的帧格式、
   DSP 的固件镜像、mailbox）。其他处理器发来的内容在这里统一检查一次，而不是在每个与它通信的驱动中各查一次。每一项
   只写一次，有逻辑的部分在主机上测试；[writing-a-driver.zh.md](drivers/writing-a-driver.zh.md) 列出了它们。

命名：移植添加到内核的东西放在自己的目录中（`bsd/dev/board/`、`bsd/sys/board/`，在内核树中是 `board/`），或者以自己的名字放在 Apple
文件旁边（`iokit/Kernel/BoardGPU.cpp`、`osfmk/arm64/psci_smp.c`）；符号名为 `darwin_*`（`/dev/darwin-touch`、
`DarwinGPU` 服务）。文件按其功能命名；某个部件的驱动以该部件命名。代码中没有任何名字说明它是为哪台手机写的：
那是板子要说的。

更多：[makedefs/README.md](../makedefs/README.md)、[makedefs/patches/README.md](../makedefs/patches/README.md)。

## 加载器

加载器是一个编译单元 `boot/loader/loader.c`，由 `boot/loader/src/` 中按主题划分的部分组成：UEFI 胶水代码、
payload 格式（“XNUP”：内核加镜像加启动参数）、它为 XNU 构建的设备树、内核的内存、USB 连接、手机的存储。构建它不需要
EDK2 的任何东西。它对机器的了解就是 `platforms.h`，由 `boot/loader/build.sh` 根据在场的设备包生成。它的代码中
没有提到任何手机：板子之间的差异，包括电池是否通过固件的高通充电协议读取（`uefi-charger`），都写在板级文件的
`loader { }` section 中。
更多：[boot/loader/README.md](../boot/loader/README.md)。

## Darwin 用户空间

Darwin 自己的程序和框架按 Apple 发布的样子使用，只做一种变换：在没有指针认证的 CPU 上，
`tools/arm64/pacstrip.c` 把 PAC 指令改写为等价的普通指令，并重新签名页面。

| 路径 | 内容 |
| --- | --- |
| `userland/darwin/userland/inject_*.c` | 由内核注入到单个进程中的库（`kern.exec_inject`）：补全显示模式和面板电源、亮度、第一张壁纸、状态栏的时钟。每个库都检查它要替换的方法，如果不是它预期的样子就不动它。 |
| `userland/darwin/userland/*.sh` | 构建这些库和小的根镜像。 |
| `userland/darwin/tools/` | `pacstrip`、系统镜像构建工具（`mkimage26.py`）、FIPS 自检的修正、内存预算工具、启动工具（`boot26.py`）。 |
| `userland/` | 上一代用户空间源码中仍在使用或仍在移植的部分：`init`、音频插件、Metal 设备、给 Mesa 用的 AIR 到 NIR 着色器编译器、APFS 镜像工具。 |

Darwin 26 和 27 是如何一步步到达主屏幕的：[darwin26-boot.md](boot/darwin26-boot.md)。

## 本仓库中没有的东西

如实说明这一点也是架构的一部分：下面是构建或启动需要从别处获得的输入。所有需要下载的东西都固定到确切的版本，
集中列在一个地方：`userland/components/upstream.dts`（`tools/components.py` 打印它，lint 检查它与负责下载的脚本是否一致）。

| 什么 | 为什么不在这里 | 从哪里来 |
| --- | --- | --- |
| Apple 的 XNU 发布版本 | 它属于 Apple；这里只保存固定的版本。 | `makedefs/assemble.sh` 下载它。 |
| Darwin 本身（IPSW 的内容） | Apple 的文件从不再分发。 | 在你自己的机器上从 Apple 的 IPSW 中提取。 |
| 手机的固件（GPU、DSP、触摸） | 属于厂商；从运行它的同一台手机上取得。 | 从手机的 Android 中 `adb pull`。 |
| theos（cctools 链接器、iPhoneOS SDK） | 第三方工具链。内核也可以只用 SDK 的头文件，由 LLVM 自己的 Mach-O 工具链接（[building.zh.md](building/building.zh.md)）；`userland/darwin/` 的脚本需要 theos。 | [theos.dev](https://theos.dev/docs/installation-linux) |
| 手机的 UEFI | 每台设备一个 Mu-Silicium（或 U-Boot）的移植。 | `hakios-uefi` 仓库中有所有移植共用的部分；手机自己的平台在它的设备仓库中。 |
| **Renoir 的常驻加载器、它的恢复 payload 工具和用户空间根目录树** | 它们在团队的工作树（`darwin-renoir`）中，尚未发布。 | 暂时无法获得。`userland/darwin/tools/boot26.py` 和 `userland/darwin/userland/*.sh` 脚本需要它。 |

最后一行就是本仓库与从干净的检出启动 Renoir 之间的差距。`make check` 下的所有内容以及内核构建本身都不依赖它。

手机的设备包在仓库中，但不在主分支上：`tools/device.py add NAME` 从 `devices` 分支把它带进检出目录（见上文
“设备数据”）。
