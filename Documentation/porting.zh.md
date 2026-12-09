# 移植到另一款高通手机

> 英文原文：[porting.md](porting.md)，译自提交 04a482ef。译文如与原文不一致，以原文为准。

本文按顺序说明移植需要做的事。请先读 [architecture.md](architecture.md)：它说明了哪些部分是数据，哪些是驱动，
哪些对所有设备都相同。

现实可行的目标是：一款高通手机，bootloader 可以解锁，并且在
[Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 中有 UEFI 移植。如果手机所用的 SoC 已经有人描述过
（即已有一个带 `soc.dtsi` 的设备包：`devices` 分支上的 SM7325 和 SM7350，本分支
`arch/arm64/boot/dts/redmi-note-10-je` 中的 SM4350），工作量最小；新的 SoC 只是设备包里多一个文件。
`tools/device.py available` 会列出 `devices` 分支上的设备包及其 SoC。

整个过程不会向手机的存储写入任何内容。UEFI 通过 `fastboot boot` 启动，一切都在 RAM 中运行，重启即回到 Android。

第 1、3、8 步，以及第 4、5 步中与数据有关的部分，每次 push 都由 `workbench/porting_test.sh` 运行一遍：在仓库的
一份副本中，用一部虚构的手机和一颗虚构的 SoC 走完这些步骤，其中没有任何一个地址与两部真实手机相同。它无法证明
的是硬件确实有响应；为此，本指南在每一步都给出了应当在日志中看到的那一行。

## 需要从手机上取得的东西

| 内容 | 获取方法 | 用途 |
| --- | --- | --- |
| 设备树源码 | 在已 root 的 Android 上：`adb shell su -c 'cat /sys/firmware/fdt' > fdt.dtb`，然后 `dtc -I dtb -O dts fdt.dtb > phone.dts`。这是运行中的设备树，overlay（面板）已经应用。 | 板级文件和 SoC 文件。 |
| 面板名称 | `adb shell cat /proc/cmdline`，取 `msm_drm.dsi_display0=` 的值。 | 设备树中有多个面板节点时，选出正确的那个。 |
| 厂商针对该 SoC 的内核源码 | 厂商公开的开源代码。 | 时钟控制器的寄存器偏移（`dispcc-*.c`、`gcc-*.c`）。 |
| 固件文件 | 从同一部手机的 `/vendor/firmware*` 用 `adb pull` 取出。 | 后面才用到：GPU、各个 DSP 和触摸屏。永远不提交。 |

## 1. 描述这块板子

```sh
tools/boards.py new mido --soc sm7325 --dts phone.dts --description "Maker Model"
```

这条命令会写出板级文件（`arch/arm64/boot/dts/NAME/board.dts`，这里 NAME 为 `mido`）以及旁边的 SoC 文件
（`arch/arm64/boot/dts/NAME/soc.dtsi`）：如果已有的某个设备包用的是同一颗 SoC，就复制它的文件，否则根据设备树新写
一个。目录 `arch/arm64/boot/dts/NAME/` 就是你这部手机的设备包。在主分支的检出中 git 会忽略这个目录，因为设备包
保存在 `devices` 分支上（第 8 步）。它从设备树中读取：

- DSI 控制器、TSENS 控制器、CPU 调频模块、各个时钟控制器的地址；
- 中断控制器，各个核心及其 MPIDR 编号，哪些是小核，PSCI 调用方式；
- 面板：亮度范围、字节顺序、命令模式还是视频模式。如果它报告有多个面板，请用 `--panel NODE` 指定；
- PMIC 仲裁器（对于版本 7 仲裁器的两条总线，还有该节点是哪一条：`spmi { }` 中的 `bus`），以及电源键、
  音量键和闪光灯分别位于哪个 PMIC 外设上；
- 触摸控制器的复位和中断引脚（如果设备树把控制器放在其总线下，还有它的串行引擎），写成一个
  `touch { }` 节，由你补全；
- SoC 自己的引脚、SMMU、通往其他处理器的通道、UFS 主机控制器、音频 DSP 的保留内存；
- RPMh 的命令数据库和应用处理器的 sequencer；
- 麦克风通路上的各个模块（TX 和 VA 宏、SoundWire 主控及其硬件控制寄存器、音频子系统自己的引脚），写在一个
  注释掉的 `lpass { }` 中：SoundWire 引脚在设备树里的写法不是这个工具能读懂的，而且只有 `mic-wcd938x` 需要
  这一节。

它会打印出没能找到的内容。有两样东西从来不在设备树里，需要你自己填写：

- **时钟寄存器偏移**，在 SoC 文件的 `clocks { }` 中：`gcc-disp-ahb-cbcr`（Linux 的 `gcc-SOC.c`，
  `gcc_disp_ahb_clk`），`dispcc-mdss-gdscr`（MDSS 的 GDSC）和 `dispcc-mdss-ahb-cbcr`
  （`disp_cc_mdss_ahb_clk`），后两者都在 `dispcc-SOC.c` 中。凡是要访问显示模块寄存器的部分都需要它们：
  `backlight type = "dcs"`、`display-scan` 和 GPU。如果面板节点表明亮度通过 DCS 命令发送，`new` 会写出
  `type = "dcs"`，于是在这三个值填好之前，`check` 不会接受这块新板子。在拿到它们之前，请设置
  `type = "soft"`，它在任何手机上都能工作；其余所有功能只需要 `gcc` 一个值。
- **I/O 窗口**，在 `platform { }` 中：`io-base` 和 `io-size`，一段覆盖 SoC 外设、且不从 0 开始的地址范围。
  一旦板子有了 `loader { }` 节（第 3 步）就需要它。这里的 7 系列 SoC 用的是 `0x00400000` 和 `0x3FC00000`。

然后：

```sh
tools/boards.py check        # 说明是哪个文件、什么原因，直到一切都一致为止
tools/boards.py doctor mido  # 按步骤检查设备包：已有什么，第一次启动前还缺什么
make check
```

`doctor` 按本指南的步骤进行：`new` 留下待填的值（带文件中的行号），第 2、3 步还需要的东西（UEFI 节及其构建产物、
加载器节、I/O 窗口），以及接下来可以列入的功能。只要 `check` 还不接受这个设备包，它的退出码就不为 0。
`make check` 运行所有不需要手机的检查（脚本语法、板子、内核配置、文档和主机测试）：需要一个 C 编译器、
Python 3.12 或更新版本以及 git（[building.md](building.md)）。

手写的文件，或从别人的移植中拿来的文件，随时都可以和手机自己的设备树对照：

```sh
tools/boards.py compare mido --dts phone.dts     # 每个值：与设备树相同、不同，或不在任何设备树中
```

没有需要手工重新生成的表：每次构建都会根据现有的设备包自行生成（如果想看看它们，`make boards` 会校验并写入
`build/boards/`）。

暂时保留 `features = <>;`（不启用任何功能）。每个键都在 `arch/arm64/boot/dts/_template/board.dts` 和
`arch/arm64/boot/dts/_template/soc.dtsi` 中有说明。想看看已有的手机是怎么描述的，可以把它的设备包取进来：
`tools/device.py available` 列出它们，`tools/device.py add renoir` 把其中一个复制到 `arch/arm64/boot/dts/`。

## 2. UEFI

加载器运行在 UEFI 之下。为手机移植 Mu-Silicium：包含手机内存布局的平台包，从手机自己的固件中提取的 UEFI
驱动——第一部手机的设备仓库在其 uefi 目录里有一个完整的移植，附有 README——以及每个移植都需要的部分，它和
U-Boot 的移植一起放在组织的 `hakios-uefi` 仓库中，与本仓库并列（其 apply 脚本会把两者放进一个克隆里）。每个
Mu-Silicium 移植都带有这两处修改：

- boot shim 把紧跟在 UEFI 镜像后面的 payload 复制到一个保留地址；
- 启动管理器从那里启动加载器，而不是显示菜单。

保留地址是 shim 与加载器之间的约定：在最初的几部手机上是 0xF0000000，64 MB。它必须是你手机内存布局中、固件不作
他用的 RAM。如果不能放在那里，就在 shim 中修改，并让加载器的构建与之一致
（`LOADER_CFLAGS="-DPAYLOAD_BASE=... -DPAYLOAD_MAX_SIZE=..." arch/arm64/boot/build.sh`；
两者都在 `arch/arm64/boot/src/conventions.h` 中）。加载器会让内核的内存避开这段范围。

构建出的三个文件放进本检出的 `firmware/NAME/uefi/`（`SILICIUM_UEFI.fd`、`BootShim.bin`、`device-tree.dtb`：
[firmware/README.md](../firmware/README.md) 说明 Mu-Silicium 把它们分别放在哪里；git 忽略这个目录，它们永远不会
被发布），板级文件则写明这个 UEFI 在哪里运行：

```dts
	uefi {
		fd-base = <0x9FD00000>;      // FD_BASE of the port's memory map
		fd-size = <0x200000>;        // the size of SILICIUM_UEFI.fd
	};
```

有了这两样，`arch/arm64/boot/mkboot.py`、`./bench` 和 `tools/image.py` 就能打包出 `fastboot boot` 所需的镜像；
如果这块板子是这里唯一一个带 `uefi { }` 节的设备包，它们也就知道指的是哪部手机。

## 3. 加载器

构建它，并在没有内核的情况下启动一次（手机已连接，处于 Android 或其 bootloader 中）：

```sh
arch/arm64/boot/build.sh
BENCH_BOARD=mido ./bench log      # 只启动加载器（用 fastboot boot）；它的日志，也保存在 logs/loader.log
```

`./bench` 要求第 2 步已经完成：它只接受带 `uefi { }` 节的板子，并从 `firmware/mido/uefi/` 打包 UEFI。它会读取
这里的每一个设备包，所以 `tools/boards.py check` 必须对所有设备包都通过，而不只是你的那个。

启动时它会打印 `display W x H at ADDRESS`。把这个地址写进板级文件：

```dts
	loader {
		fb-base = <0xE1000000>;
	};
```

然后再运行一次 `arch/arm64/boot/build.sh`（它会自己生成板子的表）。从此加载器就能识别这部手机，打印
`platform mido`，并把 `darwin-board = "mido"` 传给内核。

## 4. 第一次启动：只有显示

构建内核（[building.md](building.md)），在不开启任何硬件功能的情况下启动。内核的日志经由加载器传回。按以下顺序
查找：

| 日志中的行 | 含义 |
| --- | --- |
| `board: mido (Maker Model, sm7325): no features listed` | 内核找到了自己的那一行。如果显示 `not one of the N this kernel knows`，说明加载器传了另一个名字，或者构建内核时这部手机的设备包不在。 |
| `MiniIOMobileFramebuffer: display … on a panel of …` | UEFI 的帧缓冲就是显示屏。 |
| launchd，然后是 SpringBoard | Darwin 已经起来，由软件绘制。 |

先用一个核心（`cpus=1`），再用全部核心。如果卡在第二个核心，问题在 PSCI：检查 SoC 文件中的 `psci` 和
`core-shift`。`BENCH_DEFCONFIG=phone_first ./bench run` 就是这样一次运行：一个核心，无论板级文件开启了什么，
手机的所有部件都关闭，控制台显示在屏幕上，并描述哪里失败了。

## 5. 逐个开启硬件

`tools/boards.py status NAME` 列出你这块板子的每个功能：已开启、可以列入，或者还缺哪一节。下表每一行彼此独立。
把功能加入 `features`，重新构建，并传入启动参数。大多数驱动都有一个“只读”级别，只读取并记录日志而不写入：
先用它。所有启动参数见 [boot-args.md](boot-args.md)；所有驱动见 [drivers.md](drivers.md)；每个功能在列入之前
需要写明什么，逐个键列在 [features.md](features.md) 中；各个骁龙通用驱动认识每个模块的哪些代际，以及只用这些
驱动为新芯片构建的内核，见 [chipsets.md](chipsets.md)。

| 步骤 | 板级或 SoC 文件中 | 启动参数 | 成功的标志 |
| --- | --- | --- | --- |
| 无撕裂的画面（命令模式面板） | `display-scan`，`display { }` 中的 intf1 | `fb_scan=1`（默认） | 出现 `panel scan:` 行，周期接近 16.7 ms。没有它时画面按定时器写入，也能工作。 |
| 亮度 | `backlight { }`、`clocks { }`、`display { }` | `backlight=1`（只读），然后 `backlight=2` | `backlight: dcs: DSI controller at …: version 2.x … (on, …)`，然后面板跟随滑块变化。`NOT SENT` 表示控制器或模式不对。[backlight.md](backlight.md) |
| 温度 | 两个文件中的 `thermal { }` | `thermal=1` | `thermal: hottest sensor NN.N C`，数值合理。与 Android 的对比。[thermal.md](thermal.md) |
| CPU 频率 | `cpufreq-epss`、`cpufreq { }` | `cpufreq=1` | 每个分组都有 `cpufreq: group N …: row A -> B …, NNNN MHz`。然后用 `thermal=2`。 |
| 内存带宽 | `ddr-rpmh`、`rpmh { }` | `ddr=1`（只看），`ddr=2` 配合 `cpufreq=1` | `ddr:` 行显示找到的 RPMh 资源，然后是投票。 |
| GPU（Adreno 642、642L、643） | `gpu-a660`、`gpu { }`、SoC 文件中的 `adreno { }` | `gpu=1` | `adreno: NAME: Adreno … (chip …)`，然后是编号的各个步骤，直到测得 GPU 时钟达到所要求的速度。显示画面不需要它：没有它 Darwin 用软件绘制。[metal-glass.md](metal-glass.md) |
| 按键 | `buttons-pmic`、`spmi { }`、`buttons { }` | `buttons=1` | `buttons: PMIC arbiter version 0x5…`（或 `0x7…`、`0x8…`：[chipsets.md](chipsets.md)），每个按键的外设都找到且类型符合预期，然后每次按下和松开都有日志。该驱动只读取。 |
| 电池 | `battery-uefi`，`loader { }` 中的 `uefi-charger` | `battery=1` | `battery: Qualcomm UEFI cache at …`，然后电量与 Android 显示的一致。没有 `uefi-charger` 时加载器从不询问固件。 |
| 音频 DSP | `adsp`、`adsp { }` | `adsp=1` | DSP 的各项服务起来。 |

`BENCH_DEFCONFIG=phone_look ./bench run` 对上表中每个有只读级别的部件都以该级别运行，使用全部核心，GPU、Wi-Fi、
声音和时钟保持关闭：它的日志与 Android 的对比，就是对所有部件的第一次整体检查。接着 `phone_metal` 打开 GPU、
Metal 和 Wi-Fi，`phone_perf` 打开时钟以及内核自己的 UFS 驱动：在它之前，`phone_ufs_check` 通过该驱动读一遍
各个分区，并与加载器读到的内容逐字节比较（`ufs: native check:` 行；出现 `DIFFERENT` 或 `STOP` 说明
phone_perf 还不适合这部手机），`phone_ufs_bench` 给出闪存在 1 到 31 个并发读取时的性能；两者完成后都回到加载器。
`phone_bt` 就是 `phone_metal` 再把蓝牙控制器交给 bluetoothd（`bt=2`）：设置里的开关就是测试。

在运行中的系统里，`hw.board.features` 显示内核为这块板子开启了什么。

> 第 6 节及之后的内容尚未翻译，请阅读英文原文 [porting.md](porting.md#6-parts-that-need-a-driver)。
