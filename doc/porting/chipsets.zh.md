# 芯片：所有骁龙通用的驱动

> 英文原文：[chipsets.md](chipsets.md)，译自提交 e3f2256a。译文如与原文不一致，以原文为准。

**Common to every Snapdragon**（所有骁龙通用）菜单中的驱动（`bsd/dev/board/core/Kconfig`，[kconfig.zh.md](../building/kconfig.zh.md)）
是为 SDM845 以来的每一颗高通芯片一次写成的：其中没有任何只属于某一颗芯片的内容。芯片给它们的是 SoC 文件（设备包
的 `soc.dtsi`：各个地址，由 `tools/boards.py new --dts` 从手机的设备树中读出）；一个模块的不同代际之间的差异，
由 SoC 文件或模块本身（它的版本寄存器）来区分，绝不依据芯片的名称。

如果某个模块属于驱动不认识的类型，驱动会说出它发现了什么，然后不去动这个模块：一部没人运行过的芯片的手机，
永远不会被盲目写入。片段 `bringup` 只用这些驱动构建内核，即一颗新芯片的第一个内核（[porting.zh.md](porting.zh.md)）。

## 每个驱动需要什么，认识模块的哪些类型

| 驱动 | SoC 文件给它什么 | 它认识的类型 | 遇到其他类型时怎么做 |
| --- | --- | --- | --- |
| 存储（`bsd/dev/board/storage/ufs.c`、`bsd/dev/board/storage/ufshc.c`） | `platform { ufs }`：UFS 主机控制器（`ufs_mem`，Linux 中 `qcom,ufshc` 的第一个 reg） | 经由加载器：任何驱动存储的 UEFI。内核自己的驱动（`ufs_native=1`）：按 JEDEC 布局的 UFS 2.x 或 3.x 主机 | 说出它的版本；eMMC（部分 4 系和 6 系手机）没有驱动 |
| 按键（`bsd/dev/board/input/buttons.c`） | `spmi { }`，以及板子的 `buttons { }`（PON 模块和音量加的 GPIO） | 版本 5、版本 7（`spmi { bus }` 指定的那条总线）以及带 `channel-map` 的版本 8 的 PMIC 仲裁器；Linux 的 `pm8941-pwrkey.c` 能读的每一代开机模块——第 1、2 代（PM8998、PM8150 的：按键在位 0 和位 1），第 3 代中给操作系统的那一半（PMK8350 及之后的：位 7 和位 6）——以及 PMIC 的 GPIO | 仲裁器版本 2 和 3：说出来，没有按键。没有按键的开机模块（次要的那个）：说出来，不去动它 |
| PMIC 的时钟（`bsd/dev/board/power/rtc.c`） | `spmi { }`，以及板子的 `rtc { }`（PMIC 的 RTC_RW 模块） | 按键驱动认识的仲裁器版本；Linux 的 `rtc-pm8xxx.c` 读取的 RTC_RW 模块，PM8941 的布局（PM8998、PM8150、PM8250：`rtc@6000`）和 PMK8350 的布局（`rtc@6100`）：计数在 0x48，控制在 0x46 | 其他子类型的模块，或已停止的时钟：说出来，不读取（启动它会是一次写入） |
| 电池（`bsd/dev/board/power/battery.c`） | 什么也不需要：加载器从 UEFI 读到的内容 | 任何带有高通充电协议的 UEFI | 没有可读的：说出来 |
| 温度（`bsd/dev/board/power/thermal.c`） | `thermal { tsens }`：每个 TSENS 控制器的读数（`tsens_tm_physical`，Linux 中 `qcom,tsens-v2` 的第一个 reg） | TSENS 版本 2：MSM8996 以来的每一颗芯片；调频模块两种布局中各分组的行 | 硬件不负责其时钟的分组：查看，但从不限制 |
| 核心频率（`bsd/dev/board/cpufreq/cpufreq.c`） | `cpufreq { }`：调频模块、它的布局以及每个分组的核心 | EPSS（SM8350、SM7325、SC7280 以及之后的每一颗芯片）和在它之前的 OSM 固件（SDM845、SM8150、SM8250、SC7180、SM6350、SM7225）：`bsd/dev/board/cpufreq/cpufreq_hw.h` | 硬件不负责其时钟的分组：说出来，不去动它 |
| 由固件设置的核心频率（`bsd/dev/board/cpufreq/scmi_perf.c`） | `scmi-perf { }`：共享内存、mailbox、doorbell | SCMI 的性能协议，用于固件自行设置核心频率的芯片 | — |
| 内存投票（`bsd/dev/board/cpufreq/ddr.c`） | `rpmh { }`：命令数据库和应用处理器的 RSC | RPMh 的总线投票，使用命令数据库给出的名称（`MC0`、`SH0`），经由 sequencer 的第一个槽位组：每一颗有 RPMh 的芯片，其设备树把 active 槽位列在最前（`qcom,tcs-config`） | 数据库中没有的名称：说出来，不投票。第一组槽位不是 active 的设备树：由 `tools/boards.py new --dts` 说出来 |
| 面板亮度（`bsd/dev/board/video/backlight.c`） | `display { dsi0 }`、`clocks { }`，以及板子的 `backlight { }` | 通过 MDSS DSI 2.2 及之后版本发送 DCS（任何接受 0x51 的面板），或者用软件实现 | DSI 控制器关闭：用软件调节亮度 |
| 闪光灯（`bsd/dev/board/video/torch.c`） | `spmi { }` 和板子的 `torch { }` | PM8350C 的闪光 LED 模块 | 说出来，不去动它 |

## 区分各种类型

**核心的调频模块。** 设备树会说明它是哪一种。Linux 的设备树把它命名为 `qcom,cpufreq-epss` 或
`qcom,cpufreq-hw`（前面常带芯片名：`qcom,sm8450-cpufreq-epss`），厂商的设备树则是 `qcom,cpufreq-hw-epss` 或
`qcom,cpufreq-hw`。`tools/boards.py new --dts` 读取它：对 `cpufreq-hw` 节点写出 `block = "osm";`，对 EPSS
（默认值）什么也不写。它的各个分组模块就是它的 `freq-domainN` reg：在大多数芯片上彼此相隔一个固定大小（`epss` 和
`epss-domain-size`），不是这样的芯片（如 SM8150）则逐个给出（`domains`）。两种布局（Linux 的
`qcom-cpufreq-hw.c`）：

| | EPSS | OSM |
| --- | --- | --- |
| 表的第一行 | 0x100 | 0x110 |
| 相邻两行的间隔 | 4 字节 | 32 字节 |
| 请求的行 | 0x320 | 0x920 |
| LMh 当前允许的值（× 19.2 MHz） | 0x20，[7:0] | 0x704，[9:0] |
| 由硬件负责（使能） | 0x0，[0] | 0x0，[0] |

固件自行设置核心频率的芯片没有这样的模块：它的 SoC 文件中改为 `scmi-perf { }`，板子使用功能 `cpufreq-scmi`，
温度驱动像限制表中的行那样限制固件的级别。

**PMIC 仲裁器。** 它的版本就是它的第一个寄存器，驱动在做任何事之前先读它。版本 5 把通道表放在 core 模块中；
版本 8 把它单独放置，SoC 文件用 `spmi { channel-map }` 说明（Linux 设备树中 core 节点的第二个模块）。
`tools/boards.py new --dts` 按 reg-names（`core`、`chnls`、`obsrvr`、`cnfg`）读取这些模块，Linux 和厂商的设备树
都有这些名称。

版本 7（SM8450、SM8550、SM8650 及其同类）在一个仲裁器后面有两条 SPMI 总线。它的 SoC 文件有版本 5 的那些模块，
名称相同，驱动通过版本寄存器区分它；新增的是 `spmi { bus }`，即节点的 `qcom,bus-id`（省略时为 0，即第一条总线；
`new --dts` 会读取它，见下文），因为此时 `cnfg` 是该总线自己的表，记录谁通过某个通道写入。仲裁器把两条总线的
通道排成一行编号，第一条总线的在前：驱动从 0 开始计算一条总线的通道，所以日志中第二条总线上的通道号，要在第一条
总线的通道数之后。**版本 7 还没有在手机上见过**：它的布局（通道表在 core 的 0x2000，各总线的通道数在 0x004 和
0x008，observer 每个系统 0x8000、每个通道 0x20，写通道每个 0x1000）是根据对 Linux 的 `spmi-pmic-arb.c` 中这些
位置的记忆写成的。在这样一颗芯片第一次启动时，请使用只读的驱动（`buttons=1`）：它会说出版本和该总线的通道数，
找到每个按键的通道，并在监视任何东西之前读取外设的类型，因此如果布局与这里写的不同，就会表现为某个按键找不到或
类型不符。只有在那之后，才去试写入的驱动（`torch=`、`cam=`、`bt=1`）。

设备树中这样的仲裁器有两种写法，`new --dts` 都能读。较旧的写法中，一条总线是一个节点，带有全部四个模块的名称和它
的 `qcom,bus-id`。较新的写法中（Linux 对两条总线的仲裁器的写法：compatible 中带芯片名，
`qcom,...-spmi-pmic-arb`），仲裁器节点有 `core`、`chnls` 和 `obsrvr`，其下每条总线一个节点，带有该总线的
`cnfg` 和 `intr` 以及它的 PMIC；总线按节点的顺序编号。SoC 文件只有一条总线，所以有两条时，`new --dts` 选择电源键
所在 PMIC 的那一条；如果设备树没有说明是哪一条（PMIC 在设备树之外的文件中），就选板子用到的 PMIC 其他东西
（音量加的 GPIO、时钟、闪光灯、蓝牙的使能）所在的那一条；否则选第一条。它的提示会说明选了哪条总线、为什么，以及
另一条总线的 `cnfg` 和编号，如果选择不对，可以手工填入 `spmi { }`。设备树中位于未选总线上的东西不写进板级文件，
而在提示中列出：在那里，它的地址会是另一颗芯片的。总线无法确定区分的设备树（多于两条、只有部分节点有编号、节点
顺序与其 `cnfg` 模块不同）不会得到 `spmi { }`，只有一条提示：请根据该总线的 `cnfg` 以及仲裁器的 `core`、`chnls`
和 `obsrvr` 手工填写。较新的写法是按对 Linux binding 的记忆读取的，而不是根据某部手机的设备树：请把写出的内容
与设备树对照（`tools/boards.py compare`）。

**开机模块。** 它的子类型（寄存器 0x05）说明它的代际：1 或 4 是之前的主开机模块（按键在其状态寄存器的位 0 和
位 1），9 是第 3 代中给操作系统的那一半（位 7 和位 6）；按键驱动在第 3 步读取它并说明是哪一种。板子的
`buttons { pon }` 是它的位置，`tools/boards.py new --dts` 从厂商的 `qcom,qpnp-power-on` 节点，或 Linux 的
`qcom,pm8998-pon`、`qcom,pmk8350-pon` 等节点读取（PMK8350 的在其给操作系统的那一半，`pon@1300`）。

**TSENS。** MSM8996 以来的每一颗芯片都是版本 2：读数模块的 0xa0 处每个传感器一个字，位 21 表示有效，[11:0] 是
以 0.1 度为单位的温度。厂商的设备树把这个模块命名为 `tsens_tm_physical`；Linux 的设备树把它作为
`qcom,tsens-v2` 节点的第一个 reg，`tools/boards.py new --dts` 也能读取。最多八个控制器。

**存储。** 厂商的设备树把主机的寄存器命名为 `ufs_mem`，Linux 的命名为 `std` 或不命名（`qcom,ufshc` 的第一个
reg）；两者都能读取。

## 新芯片上的共用辅助头文件

通用驱动和部件驱动都通过 `bsd/dev/board/soc/` 中的辅助头文件访问硬件（[writing-a-driver.zh.md](../drivers/writing-a-driver.zh.md)
中的表格说明每个头文件为驱动提供什么）。对于一颗没人运行过的芯片，下表说明每个头文件从 SoC 文件中取得什么、对芯片
默认了什么。如果默认的情况不成立，要修改的是这个辅助头文件，而不是每个使用它的驱动。

| 头文件 | 来自 SoC 文件 | 默认的情况 | 在新芯片上 |
| --- | --- | --- | --- |
| `board/mmio.h`、`time.h`、`cache.h`、`kernel.h`、`log.h`、`board.h` | — | 不涉及任何芯片：属于内核和 arm64 架构 | 无需处理 |
| `bsd/dev/board/soc/tlmm.h`，以及建立在它之上的 `bsd/dev/board/soc/i2c_gpio.h` | `pins { tlmm }` | 引脚在一个块中，GPIO n 的两个寄存器位于其中 0x1000 × n 处，配置字采用 Linux `pinctrl-msm.c` 的格式（上下拉 [1:0]、功能 [5:2]、驱动强度 [8:6]、输出 [9]）；最多 256 个引脚 | 节点只有一个 `reg` 的引脚控制器属于这种情况，`tools/boards.py new --dts` 会写出 `pins { }`。分成多个 tile 的（`reg-names` 为 "north"、"south" 等）则不是：`new` 会说明这一点，并且不写 `pins { }`；驱动引脚的部件驱动要等 `tlmm.h` 支持 tile |
| `bsd/dev/board/soc/qcom_cc.h` | 各个控制器的位置：`clocks { gcc, dispcc }`、`adreno { gpucc }`、`camera { camcc }` | Linux 的 drivers/clk/qcom 中的寄存器类型：branch 的 CBCR（bit 0 打开，bit 31 表示关闭）、投票寄存器、RCG 的命令和配置寄存器、GDSC（bit 0 关断，bit 31 表示有电）、模块复位 | 哪个寄存器是哪个时钟由芯片决定：偏移在它的 `gcc-CODENAME.c` 和 `dispcc-CODENAME.c` 中，写进 SoC 文件的键（`clocks { }`、`camera { }`）或部件驱动自己的数据 |
| `bsd/dev/board/soc/spmi.h` | `spmi { }` | 版本 5、7 或 8 的 PMIC 仲裁器，由其版本寄存器区分 | 不认识版本 2 和 3；版本 7 是凭记忆写的（见上文“PMIC 仲裁器”）。先用只读取的 `buttons=1` |
| `bsd/dev/board/soc/cmd_db.h` | `rpmh { cmd-db, cmd-db-size }` | 命令数据库的格式与 Linux `cmd-db.c` 读取的相同 | 无需处理；其中的名称属于芯片及其 PMIC（`ddr=1` 和 `speaker_probe=1` 会打印数据库中有的名称） |
| `bsd/dev/board/soc/rpmh.h` | `rpmh { rsc, tcs-offset }` | 定序器的第一个槽组是 active 槽组 | 如果设备树的 `qcom,tcs-config` 把别的类型列在前面，`new --dts` 会说明 |
| `bsd/dev/board/soc/ipc.h` | `ipc { aoss, ipcc }` | 常开处理器的 QMP 邮箱，以及各处理器互相通知所用的 IPCC 模块（`qcom,ipcc`） | 缺少其中之一的设备树不会得到 `ipc { }`（其余都找到时，会提示缺少什么）：与其他处理器通信的驱动（`adsp`、`wifi-wcn6750`）不能列入 |
| `bsd/dev/board/soc/smem.h`、`smp2p.h`、`glink.h`、`qrtr_frame.h`、`mdt.h`、`scm.h` | `ipc { smem, smem-size, smem-lock }`（用于 `smem.h`） | Linux 中高通的格式和协议：共享内存、SMP2P、GLINK、QRTR、拆分的固件镜像、TrustZone 调用。不涉及任何芯片的寄存器 | 无需处理；哪个处理器、哪个镜像、哪个 TrustZone 编号由各个驱动决定 |
| `bsd/dev/board/soc/smmu.h` | `smmu { apps }`，以及各部件的流 | Arm MMU-500（设备树中的 `qcom,qsmmu-v500`、`qcom,...-smmu-500`、`arm,mmu-500`） | 流由芯片决定：各部件节点的 `iommus` |
| `bsd/dev/board/cpufreq/cpufreq_hw.h` | `cpufreq { }` | EPSS 或 OSM 的布局 | 见上文“核心的调频模块” |
| `bsd/dev/board/soc/geni_spi.h` | 板子的 `touch { serial-engine }` | Linux `qcom-geni-se.c` 所驱动的 QUPv3 串行引擎（GENI），以及引擎时钟的来源：晶振、600 MHz 的 GPLL0 及其一半（`bsd/dev/board/soc/rcg.h` 中的 `rcg_rate()`） | 如果芯片的 GCC 用别的来源给引擎供时钟，需要把它们加进 `rcg_rate()`：`tools/qupclocks.py` 会显示芯片 `gcc-CODENAME.c` 中该引擎的时钟 |

## 点亮一颗芯片

1. `tools/boards.py new NAME --soc SOC --dts phone.dts`（手机的设备树，用 `dtc -I dtb -O dts` 从其 `dtbo` 或
   `dtb` 反编译得到）：板级文件和 SoC 文件，带有找到的内容，以及对没找到的内容的提示。
2. `tools/boards.py check`，然后 `tools/boards.py doctor NAME`（第一次启动前还缺什么）和
   `tools/boards.py status NAME`（每个功能还需要什么）。
3. `KCONFIG_FRAGMENTS=bringup makedefs/build.sh`：只含通用驱动的内核。启动时它会说
   `kconfig: made of bringup.config, without ...`。
4. 每次一个驱动，用它的启动参数（[porting.zh.md](porting.zh.md)，第 5 步）：每个驱动在写入任何东西之前，都会在
   日志中说出它发现了什么（仲裁器的版本、频率表、传感器的读数）。
5. 之后是手机的各个部件（触摸、GPU、射频、音频、摄像头）：它们的驱动针对特定部件（[drivers.md](../drivers/drivers.md)），
   用一个自己的片段开启手机所具有的那些。它们与通用驱动共用哪些东西、其中哪些是新芯片可能没有的，见上文
   “新芯片上的共用辅助头文件”。

## 尚未完成

- 版本 2 和 3 的 PMIC 仲裁器（较早的 8 系）：它们的寄存器在别处，没有手机可供观察时，不凭记忆实现。按键和
  闪光灯会说出版本，然后什么也不做。版本 8 仲裁器的第二条总线也还不认识（带 `channel-map` 的 `bus = <1>` 会被
  拒绝）。
- eMMC 存储，以及 UFS 4 主机在 JEDEC 布局之外的厂商寄存器。
- PM8350C 以外 PMIC 的闪光 LED。
- 调频模块表中的核心数字段和每核心 DCVS（[drivers.md](../drivers/drivers.md)）。
