# 内核配置（Kconfig）

> 英文原文：[kconfig.md](kconfig.md)，译自提交 9ec68a75。译文如与原文不一致，以原文为准。

内核启动本仓库中的哪些驱动，按 Linux 选择自己驱动的方式来决定：每个驱动在一个 Kconfig 文件中描述，配置由若干
片段组成，代码在构建时使用结果生成的头文件。语言是 Linux 的（本树用到的那一部分），工具是 `tools/kconfig.py`，
头文件由 `tools/gen_headers.py` 生成。

配置决定的是哪些驱动会被**启动**（`drivers/board/drivers.c`）。不管怎样选择，每个驱动都会被编译，所以配置永远不会
导致构建失败；关闭的驱动永远不会启动，内核在启动时会说明它缺少哪些驱动：

```
kconfig: made of bringup.config, without TOUCH_GOODIX TOUCH_FTS TOUCH_SPI TOUCH_FT5X06 ADRENO_A6XX WIFI_WCN6750 ...
```

一个已启动的驱动是否真正做事，仍然和以前一样，由板子和启动参数决定：`board.dts` 中它的功能，SoC 文件中它的地址，
以及它的启动参数（[drivers.md](drivers.md)）。

## 文件

| 文件 | 描述的内容 |
| --- | --- |
| `Kconfig` | 顶层：读取其他文件。 |
| `arch/arm64/Kconfig` | 平台：PSCI、GIC、返回加载器的路径。它们不是选项：描述它们，是为了让其余部分可以依赖它们。 |
| `drivers/Kconfig` | 手机的驱动：它读取 `drivers/` 中每个目录的 `Kconfig`。共用的辅助模块（TLMM、时钟控制器、RPMh 和命令数据库、SPMI、GENI、SMEM、GLINK、QRTR、TrustZone 调用、SMMU）在 `drivers/soc/Kconfig` 中，没有人直接选择它们，用到它们的驱动打开时它们就打开。 |
| `drivers/iokit/Kconfig` | Apple 闭源内核扩展的替代品：不是选项，各自跟随它所配合的驱动（GPU 服务跟随 `ADRENO_A6XX`）。 |
| `fs/Kconfig`、`security/Kconfig` | APFS 和 RAM 文件系统，代码签名和 MAC 策略：不是选项。 |
| `arch/arm64/configs/kconfig/*.config` | 配置片段。 |

通用驱动适用于 SDM845 以来的所有 Snapdragon：它们对芯片的需求只是其 SoC 文件中的地址，一个模块的不同代际则通过
SoC 文件或模块本身来区分（[chipsets.zh.md](chipsets.zh.md)）。其他驱动针对的是某个芯片或某部手机可能没有的部件：
某一代 GPU、某种射频、某个编解码器、某个相机模块。

## 配置片段

| 片段 | 用途 |
| --- | --- |
| `darwin` | 所有驱动：内核一直以来的构建方式，也是默认值（`build.config.arm64` 中的 `KCONFIG_FRAGMENTS`）。 |
| `phone` | 手机的所有驱动，不含模拟器的。 |
| `qemu` | 只有模拟器的驱动：用于 `tools/qemu-kernel.sh` 的内核。 |
| `bringup` | 只有所有 Snapdragon 通用的驱动：用于本树还没有运行过的芯片或手机的第一个内核（[porting.zh.md](porting.zh.md)）。 |

片段的格式与 Linux 的相同：`CONFIG_NAME=y`、`CONFIG_NAME=n` 或 `# CONFIG_NAME is not set`，每行一个，注释以 `#`
开头。可以按顺序读取多个片段，后面的优先；一个片段要求的内容，在依赖关系允许时被采纳，不允许时会说明（与 Linux
一样，被 select 的符号不管自己的依赖如何都会开启，这一点也会说明）。

## 生成配置

```sh
tools/kconfig.py list bringup                    # every symbol, on or off, with its prompt
KCONFIG_FRAGMENTS=bringup kernel/build.sh        # a kernel of it (kconfig.h is made and put in the tree)
KCONFIG_FRAGMENTS="phone my.config" kernel/build.sh
tools/kconfig.py savedefconfig phone my.config   # what differs from the defaults, as one fragment
make kconfig FRAGMENTS=qemu                      # check every file, then list
```

`tools/kconfig.py config` 把完整的配置写成 `.config`（`build/kconfig/.config`），`header` 只写 `kconfig.h`；
`tools/gen_headers.py` 连同板子表一起生成它，各种构建和测试运行的就是它。

## 添加驱动

1. 在驱动所在目录的 `Kconfig`（`drivers/input/Kconfig` 等）中加一个 `config` 条目：`bool "what it is"`、`default y`，把它使用的
   辅助模块写成 `select`，把它需要的写成 `depends on`，再写一段 `help`，说明它做什么、是哪个文件
   （没有 `help` 的选项会被 `tools/kconfig.py check` 拒绝）。
2. 在 `drivers/board/drivers.c` 中，把它的启动放在 `if (CONFIG_NAME) { ... }` 之下：用的是 C 自己的 `if`，这样
   代码无论如何都会被编译。如果那里用到的某个 `CONFIG_` 没有任何 Kconfig 描述，`tools/kconfig.py check` 会拒绝。
3. 在它无法使用的地方，用一个片段把它去掉（手机部件用 `qemu`，特定部件用 `bringup`）。

`make check` 运行 `tools/kconfig.py check` 和 `workbench/kconfig_test.py`（语言、片段、头文件），
`workbench/drivers_kconfig_test.c` 则在关闭若干驱动的情况下构建 `drivers.c`。

## 用户空间共用的头文件

它们不是生成的，而是像 Linux 的 `include/uapi` 那样单独存放：`include/uapi/board/`（内核树中的
`bsd/sys/board/uapi/`）是内核对程序说的内容，即其设备和 sysctl 的记录；`include/board/`（`sys/board/`）是内核各部分
之间说的内容。有一半属于程序的内核头文件会包含前者。程序用 `-I include/uapi` 构建，并包含 `board/input.h`。
`workbench/uapi_test.py` 用 C 和 C++ 分别单独编译每个头文件，并记录每条记录的大小。
