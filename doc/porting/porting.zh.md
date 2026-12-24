# 移植到另一款高通手机

> 英文原文：[porting.md](porting.md)，译自提交 ee3bf0a1。译文如与原文不一致，以原文为准。

本文按顺序说明移植需要做的事。请先读 [architecture.md](../architecture.zh.md)：它说明了哪些部分是数据，哪些是驱动，
哪些对所有设备都相同。到第一次启动为止的各个步骤，连同每一步的命令和“完成”是什么样子，
也写在一页上：[porting-checklist.zh.md](porting-checklist.zh.md)。

现实可行的目标是：一款高通手机，bootloader 可以解锁，并且在
[Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 中有 UEFI 移植。如果手机所用的 SoC 已经有人描述过
（即已有一个带 `soc.dtsi` 的设备包：`devices` 分支上的 SM7325 和 SM7350，本分支
`pexpert/boards/redmi-note-10-je` 中的 SM4350），工作量最小；新的 SoC 只是设备包里多一个文件。
`tools/device.py available` 会列出 `devices` 分支上的设备包及其 SoC。

整个过程不会向手机的存储写入任何内容。UEFI 通过 `fastboot boot` 启动，一切都在 RAM 中运行，重启即回到 Android。

第 1、3、8 步，以及第 4、5 步中与数据有关的部分，每次 push 都由 `tests/porting_test.sh` 运行一遍：在仓库的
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

这条命令会写出板级文件（`pexpert/boards/NAME/board.dts`，这里 NAME 为 `mido`）以及旁边的 SoC 文件
（`pexpert/boards/NAME/soc.dtsi`）：如果已有的某个设备包用的是同一颗 SoC，就复制它的文件，否则根据设备树新写
一个。目录 `pexpert/boards/NAME/` 就是你这部手机的设备包。在主分支的检出中 git 会忽略这个目录，因为设备包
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

`doctor` 按本指南的步骤进行：`new` 留下待填的值（带文件中的行号），注释中仍留着的模板用语（`CODENAME`，或者在另一个地址旁边的示例节点，例如 `clock-controller@100000`：`new` 会在这些位置写上设备树自己的 compatible 和地址），第 2、3 步还需要的东西（UEFI 节及其构建产物、
加载器节、I/O 窗口），以及接下来可以列入的功能。只要 `check` 还不接受这个设备包，它的退出码就不为 0。
`make check` 运行所有不需要手机的检查（脚本语法、板子、内核配置、文档和主机测试）：需要一个 C 编译器、
Python 3.12 或更新版本以及 git（[building.zh.md](../building/building.zh.md)）。

手写的文件，或从别人的移植中拿来的文件，随时都可以和手机自己的设备树对照：

```sh
tools/boards.py compare mido --dts phone.dts     # 每个值：与设备树相同、不同，或不在任何设备树中
```

没有需要手工重新生成的表：每次构建都会根据现有的设备包自行生成（如果想看看它们，`make boards` 会校验并写入
`build/boards/`）。

暂时保留 `features = <>;`（不启用任何功能）。每个键都在 `pexpert/boards/_template/board.dts` 和
`pexpert/boards/_template/soc.dtsi` 中有说明。想看看已有的手机是怎么描述的，可以把它的设备包取进来：
`tools/device.py available` 列出它们，`tools/device.py add renoir` 把其中一个复制到 `pexpert/boards/`。

## 2. UEFI

加载器运行在 UEFI 之下。为手机移植 Mu-Silicium：包含手机内存布局的平台包，从手机自己的固件中提取的 UEFI
驱动——第一部手机的设备仓库在其 uefi 目录里有一个完整的移植，附有 README——以及每个移植都需要的部分，它和
U-Boot 的移植一起放在组织的 `hakios-uefi` 仓库中，与本仓库并列（其 apply 脚本会把两者放进一个克隆里）。每个
Mu-Silicium 移植都带有这两处修改：

- boot shim 把紧跟在 UEFI 镜像后面的 payload 复制到一个保留地址；
- 启动管理器从那里启动加载器，而不是显示菜单。

保留地址是 shim 与加载器之间的约定：在最初的几部手机上是 0xF0000000，64 MB。它必须是你手机内存布局中、固件不作
他用的 RAM。如果不能放在那里，就在 shim 中修改，并让加载器的构建与之一致
（`LOADER_CFLAGS="-DPAYLOAD_BASE=... -DPAYLOAD_MAX_SIZE=..." boot/loader/build.sh`；
两者都在 `boot/loader/src/conventions.h` 中）。加载器会让内核的内存避开这段范围。

构建出的三个文件放进本检出的 `firmware/NAME/uefi/`（`SILICIUM_UEFI.fd`、`BootShim.bin`、`device-tree.dtb`：
[firmware/README.md](../../firmware/README.zh.md) 说明 Mu-Silicium 把它们分别放在哪里；git 忽略这个目录，它们永远不会
被发布），板级文件则写明这个 UEFI 在哪里运行：

```dts
	uefi {
		fd-base = <0x9FD00000>;      // FD_BASE of the port's memory map
		fd-size = <0x200000>;        // the size of SILICIUM_UEFI.fd
	};
```

有了这两样，`boot/loader/mkboot.py`、`tools/bench` 和 `tools/image.py` 就能打包出 `fastboot boot` 所需的镜像；
如果这块板子是这里唯一一个带 `uefi { }` 节的设备包，它们也就知道指的是哪部手机。

## 3. 加载器

构建它，并在没有内核的情况下启动一次（手机已连接，处于 Android 或其 bootloader 中）：

```sh
boot/loader/build.sh
BENCH_BOARD=mido tools/bench log      # 只启动加载器（用 fastboot boot）；它的日志，也保存在 logs/loader.log
```

`tools/bench` 要求第 2 步已经完成：它只接受带 `uefi { }` 节的板子，并从 `firmware/mido/uefi/` 打包 UEFI。你的设备包
必须通过 `tools/boards.py check`；这里其他没有通过检查的设备包会被略过，并给出一条说明
（`bench: note: NAME is left out ...`），`tools/image.py`、`mkboot.py` 和 `tools/phone-ready.py` 也是这样。
构建则更严格：加载器和内核的表会读取这里的每一个设备包，遇到没有通过检查的就停止（`tools/device.py remove NAME`
可以把它拿掉）。

启动时它会打印 `display W x H at ADDRESS`。把这个地址写进板级文件：

```dts
	loader {
		fb-base = <0xE1000000>;
	};
```

然后再运行一次 `boot/loader/build.sh`（它会自己生成板子的表）。从此加载器就能识别这部手机，打印
`platform mido`，并把 `darwin-board = "mido"` 传给内核。

## 4. 第一次启动：只有显示

构建内核（[building.zh.md](../building/building.zh.md)），在不开启任何硬件功能的情况下启动。内核的日志经由加载器传回。按以下顺序
查找：

| 日志中的行 | 含义 |
| --- | --- |
| `board: mido (Maker Model, sm7325): no features listed` | 内核找到了自己的那一行。如果显示 `not one of the N this kernel knows`，说明加载器传了另一个名字，或者构建内核时这部手机的设备包不在。 |
| `MiniIOMobileFramebuffer: display … on a panel of …` | UEFI 的帧缓冲就是显示屏。 |
| launchd，然后是 SpringBoard | Darwin 已经起来，由软件绘制。 |

先用一个核心（`cpus=1`），再用全部核心。如果卡在第二个核心，问题在 PSCI：检查 SoC 文件中的 `psci` 和
`core-shift`。`BENCH_DEFCONFIG=phone_first tools/bench run` 就是这样一次运行：一个核心，无论板级文件开启了什么，
手机的所有部件都关闭，控制台显示在屏幕上，并描述哪里失败了。

## 5. 逐个开启硬件

`tools/boards.py status NAME` 列出你这块板子的每个功能：已开启、可以列入，或者还缺哪一节。下表每一行彼此独立。
把功能加入 `features`，重新构建，并传入启动参数。大多数驱动都有一个“只读”级别，只读取并记录日志而不写入：
先用它。所有启动参数见 [boot-args.md](../boot/boot-args.md)；所有驱动见 [drivers.md](../drivers/drivers.md)；每个功能在列入之前
需要写明什么，逐个键列在 [features.md](../features.zh.md) 中；各个骁龙通用驱动认识每个模块的哪些代际，以及只用这些
驱动为新芯片构建的内核，见 [chipsets.zh.md](chipsets.zh.md)。

| 步骤 | 板级或 SoC 文件中 | 启动参数 | 成功的标志 |
| --- | --- | --- | --- |
| 无撕裂的画面（命令模式面板） | `display-scan`，`display { }` 中的 intf1 | `fb_scan=1`（默认） | 出现 `panel scan:` 行，周期接近 16.7 ms。没有它时画面按定时器写入，也能工作。 |
| 亮度 | `backlight { }`、`clocks { }`、`display { }` | `backlight=1`（只读），然后 `backlight=2` | `backlight: dcs: DSI controller at …: version 2.x … (on, …)`，然后面板跟随滑块变化。`NOT SENT` 表示控制器或模式不对。[backlight.md](../drivers/backlight.md) |
| 温度 | 两个文件中的 `thermal { }` | `thermal=1` | `thermal: hottest sensor NN.N C`，数值合理。与 Android 的对比。[thermal.md](../drivers/thermal.md) |
| CPU 频率 | `cpufreq-epss`、`cpufreq { }` | `cpufreq=1` | 每个分组都有 `cpufreq: group N …: row A -> B …, NNNN MHz`。然后用 `thermal=2`。 |
| 内存带宽 | `ddr-rpmh`、`rpmh { }` | `ddr=1`（只看），`ddr=2` 配合 `cpufreq=1` | `ddr:` 行显示找到的 RPMh 资源，然后是投票。 |
| GPU（Adreno 642、642L、643） | `gpu-a660`、`gpu { }`、SoC 文件中的 `adreno { }` | `gpu=1` | `adreno: NAME: Adreno … (chip …)`，然后是编号的各个步骤，直到测得 GPU 时钟达到所要求的速度。显示画面不需要它：没有它 Darwin 用软件绘制。[metal-glass.md](../graphics/metal-glass.md) |
| 按键 | `buttons-pmic`、`spmi { }`、`buttons { }` | `buttons=1` | `buttons: PMIC arbiter version 0x5…`（或 `0x7…`、`0x8…`：[chipsets.zh.md](chipsets.zh.md)），每个按键的外设都找到且类型符合预期，然后每次按下和松开都有日志。该驱动只读取。 |
| 电池 | `battery-uefi`，`loader { }` 中的 `uefi-charger` | `battery=1` | `battery: Qualcomm UEFI cache at …`，然后电量与 Android 显示的一致。没有 `uefi-charger` 时加载器从不询问固件。 |
| 音频 DSP | `adsp`、`adsp { }` | `adsp=1` | DSP 的各项服务起来。 |

`BENCH_DEFCONFIG=phone_look tools/bench run` 对上表中每个有只读级别的部件都以该级别运行，使用全部核心，GPU、Wi-Fi、
声音和时钟保持关闭：它的日志与 Android 的对比，就是对所有部件的第一次整体检查。接着 `phone_metal` 打开 GPU、
Metal 和 Wi-Fi，`phone_perf` 打开时钟以及内核自己的 UFS 驱动：在它之前，`phone_ufs_check` 通过该驱动读一遍
各个分区，并与加载器读到的内容逐字节比较（`ufs: native check:` 行；出现 `DIFFERENT` 或 `STOP` 说明
phone_perf 还不适合这部手机），`phone_ufs_bench` 给出闪存在 1 到 31 个并发读取时的性能；两者完成后都回到加载器。
`phone_bt` 就是 `phone_metal` 再把蓝牙控制器交给 bluetoothd（`bt=2`）：设置里的开关就是测试。

在运行中的系统里，`hw.board.features` 显示内核为这块板子开启了什么。

## 6. 需要驱动的部件

有些部件不只是地址的问题：触摸控制器在自己的总线上说自己的协议，功放有自己的寄存器。这些是驱动，位于
`bsd/dev/board/`，每个驱动都有一个以部件及其接线方式命名的功能（`touch-goodix`、`haptic-aw86927`……）。

- 如果你的手机有**同样的部件、同样的接线**，列入该功能试一试。
- 如果它用的是**某款 SPI 触摸控制器**（`touch-goodix`、`touch-ft3658u`、`touch-spi`），但在另一个串行引擎或另外的引脚上：
  填写板级文件的 `touch { }`。`pexpert/boards/_template/board.dts` 说明了每个值在设备树和 SoC 时钟驱动中
  的位置；`tools/qupclocks.py gcc-SOC.c WRAPPER ENGINE` 会替你从该驱动中读出这个引擎的时钟及其投票。
- `tools/boards.py new --dts` 会把手机设备树中的接线（引擎、总线引脚、中断、复位、供电、坐标）以注释形式写入
  `touch { }`，并指出先用哪个功能，以及用来取得其余值的 `qupclocks.py` 命令。
- 如果不知道**装的是哪一种**，或者同一型号有多种：列入三者中的任意一个。找不到控制器的驱动会关闭自己打开的供电，
  然后尝试由同一个 `touch { }` 接线的下一个驱动，每个一次；日志会说明是谁应答。缺少某个驱动专用的键时
  （`touch-goodix` 的 `vendor-pins`、`touch-ft3658u` 的 `analog-supply`）就跳过它。`touch-spi` 用于 Synaptics 和
  Novatek，只在模型上运行过，还没有在手机上运行过。
- 如果它的触摸控制器是 **I2C 上的 FocalTech 芯片**（设备树中某条 `i2c@` 总线下的 `focaltech,...` 节点：
  FT5x06、FT5x46、FT6x36 及其同类，在骁龙手机上很常见）：列入 `touch-ft5x06` 并填写 `touch-i2c { }`——总线的
  两个引脚、地址、中断和复位、手指数量和最大坐标，以及它的供电（如果是没有别的部件保持开启的 RPMh 稳压器）。
  先用 `touchscreen=-1`，它只读取芯片的身份，不做任何改变；`touchscreen=1` 给芯片上电、复位并读取触摸，
  `ft5x06_steps=N` 让初始化在第 N 步后停下。这个驱动不上传固件：自带闪存的芯片在复位后就能运行，不带闪存的
  （显示触控一体芯片，FT8719 之类）则不能。它只在模型上运行过，还没有在手机上运行过。
- 如果它有**同样的部件，但在别的引脚或别的总线上**，而驱动把这些写死在代码里，那就需要把它们改成数据。把这些
  常量移到板级文件和 `board/board.h` 中，就像按键驱动把它的外设放在 `buttons { }`、闪光灯放在 `torch { }`、
  振动马达的引脚放在 `haptic { }`、扬声器功放的总线和地址放在 `speaker { }` 中那样：
  [pexpert/boards/README.md](../../pexpert/boards/README.md#adding-a-kind-of-data) 逐步说明了做法。
  这些驱动也示范了如何保证这样做是安全的：每个驱动的测试都会在部件位于别处的第二部手机上运行它
  （`tests/torch_driver_test.c`、`haptic_driver_test.c`、`speaker_driver_test.c`），于是代码中残留的第一部
  手机的值，会表现为一个没有响应的部件。
- 如果它有**别的部件**，就在现有驱动旁边写一个驱动，并在 `board/board.h` 中为它添加一个功能。
  [writing-a-driver.zh.md](../drivers/writing-a-driver.zh.md) 是指南，附有一个可以作为起点的示例驱动及其测试，以及驱动可以使用的
  头文件：SoC 的引脚、在其中两个引脚上手工实现的 I2C、PMIC、RPMh。对于一颗没人运行过的芯片，
  [chipsets.zh.md](chipsets.zh.md) 说明这些头文件各自对它默认了什么（引脚在一个块中、PMIC 仲裁器的版本等）。`bsd/dev/board/input/goodix.c` 旁边的 `bsd/dev/board/input/fts.c`、`bsd/dev/board/input/touch_spi.c` 和
  `bsd/dev/board/input/ft5x06.c` 展示了同类部件的做法：四个触摸驱动，一个面向 Darwin 的接口（`/dev/darwin-touch`，
  `bsd/sys/board/uapi/input.h`）。

[drivers.md](../drivers/drivers.md) 列出了每个驱动、它所针对的部件，以及它与某一部手机绑定的程度。先做触摸：没有触摸，
手机只是一张图片。

如果一块板子没有列入某个驱动的功能却要求启动它，该驱动会打印缺少哪一行，然后什么也不做。这是有意的：这些驱动
会写引脚和 PMIC 寄存器。

## 7. Darwin 用户空间

用户空间对每部手机都相同：`userland/darwin/userland/` 中的库和 `userland/darwin/tools/` 构建的镜像。与设备有关的部分很少：

- Darwin 被告知自己是哪一款 iPhone（`identity.h`，由 `boot/loader/build.sh` 根据 IPSW 的设备树生成），并由此
  决定屏幕布局；
- 左上角挖孔摄像头时状态栏时钟的偏移：板级文件中 `screen { }` 的 `statusbar-leading-shift`，单位为点
  （由 `userland/components/statusbar/inject_statusbar.c` 应用）；
- 启动默认值，在板级文件的 `boot { }` 节中：`fastboot-product`（这部手机上 `fastboot getvar product` 的回答：
  对于回答其他名字的手机，`tools/bench` 和 `userland/darwin/tools/boot26.py` 什么也不启动）、`cpus` 和 `bootargs`
  （一次普通运行的参数）。这一节是可选的；有这一节时，三个键都要有。

镜像如何构建，以及 Darwin 在到达主屏幕的路上需要什么：[darwin26-boot.md](../boot/darwin26-boot.md)。

## 8. 提交回来

```sh
make check
```

一个移植会去两个地方：

| 内容 | 去处 |
| --- | --- |
| 设备包：`pexpert/boards/NAME/` 目录，含 `board.dts` 和 `soc.dtsi`，如有 README 和笔记也一并带上 | `devices` 分支，作为其顶层的 `NAME/` 目录。 |
| 新驱动及其功能、板级或 SoC 文件的新键 | 主分支。 |

不提交任何生成的表：仓库里一张也没有。设备包这样提交：

```sh
git worktree add ../darwin-devices devices          # devices 分支的一个检出，与本检出并列
tools/device.py export NAME ../darwin-devices       # 校验设备包，然后复制过去
```

在那里写它的 `README.md`（哪些能用，哪些在手机上验证过、何时验证，各个值从哪里来；已有的设备包展示了格式），
然后提交并发送。其他人之后用 `tools/device.py add NAME` 获取它，这条命令会把它复制到他们的检出中，并用他们手中的
代码校验。如果一个设备包需要主分支还没有的键或功能，这两处修改应当一起提交：在两边都说明这一点。其余内容见
[CONTRIBUTING.md](../../.github/CONTRIBUTING.md)。

### 或者放在自己的仓库里

一部手机不必等待 `devices` 分支：它的设备包可以放在一个独立的仓库里，任何人都可以从那里构建。
`tools/device.py init ../mido --name mido --soc sm7325 [--dts phone.dts]` 会创建这样一个仓库：其中有
`tools/boards.py new` 生成的初始设备包，以及 `tools/samples/device-repo/` 中的内容。下面是它的全部内容，包括以后才
出现的部分（`_template/` 指 `pexpert/boards/_template/`）：

```
my-phone/                        任意 git 托管上的仓库，名字随意                          由谁写出              进入 git
  board.dts                      手机有什么、在哪里；name = "mido" 给设备包命名           device.py init       是
                                 （_template/board.dts 解释每个键）                      (boards.py new)
  soc.dtsi                       它的芯片的各个模块在哪里（_template/soc.dtsi）；如果       device.py init       是
                                 这里有设备包用同一颗 SoC，就是它的副本
  README.md                      哪些能用，哪些在手机上验证过、何时验证                    device.py init 给出   是
                                                                                         格式，之后由你写
  BUILDING.md                    如何从这个仓库构建和启动                                 device.py init       是
  .gitignore                     永远不提交的内容（最后几行）                             device.py init       是
  .github/workflows/check.yml    每次 push 都用内核对设备包的检查来检验                    device.py init       是
  notes/, ...                    这部手机的其他任何东西：你自己的，随包一起取入            你                   是
  images/                        供他人启动的镜像（images.md）                            make publish         是
    README.md                    各版本的索引，最新的在前                                 每次发布重写          是
    VERSION/                     DATE-COMMIT，除非 VERSION=v1（--version v1）
      mido.payload               加载器、内核和启动参数                                   make publish         是
      manifest.json              包含了什么，以及每个文件的 SHA-256                        make publish         是
      README.md                  如何启动它                                               make publish         是
      boot.img                   手机的 UEFI 加 payload：只由                             image.py publish     是
                                 tools/image.py publish --with-uefi 生成                  --with-uefi
  .git/                          git init，除非指定 --no-git                              device.py init       --
  firmware/, build/, *.payload   厂商的固件；在这里运行内核工具时生成的东西                你，各工具            永不
                                 （images/ 之外的 payload）
  phone.dts, *.dtb, *.dtbo,      设备包起步时依据的 Android 设备树                        你                   永不
  dts-android/
  *.ipsw, *.im4p, *.apfs, *.dmg, Apple 的文件，以及由它们生成的 identity                  你                   永不
  DeviceTree*.bin, identity.bin
```

只有顶层的 `board.dts` 和 `soc.dtsi` 是必需的：构建只读这两个文件。设备包就是 `board.dts`、`soc.dtsi`、
`README.md` 和你的笔记；这也是 `tools/device.py add` 取进检出的内容，以及 `export` 发送到 `devices` 分支的内容，
在那里一个设备包就是 `NAME/` 目录中的同样这些文件。标为“永不”的那几行，即使位于取入设备包的那个目录中，也会
留在原处。（一个包含多部手机的仓库，每部手机一个目录，`NAME/board.dts`，与 `devices` 分支相同。）

手机的仓库里，除了 `init`、你自己和 `make publish` 之外，什么都不会写入。构建产生的东西都在本仓库的检出中，
git 在那里全部忽略：

```
pexpert/boards/mido/        取入的设备包（tools/device.py add、make device、make phone），附带
                                 .from：它从哪里来。在它自己的仓库中修改，而不是这里：update 会重新获取
build/device-sources/            以 URL 给出的仓库的克隆
build/boards/                    内核和加载器构建时所用的表，针对这里现有的设备包
build/images/mido/               mido.payload、manifest.json、README.md，以及在有 firmware/mido/uefi/ 时的
                                 boot.img（make phone、make image）；make images 时每次运行一个目录
firmware/mido/uefi/              手机的 UEFI 构建产物，你自己的（第 2 步）
```

然后，在本仓库的一个检出中：

```sh
make phone FROM=https://git.example/you/my-phone.git DEVICE=mido   # 取入设备包，并为它构建内核
tools/device.py add --from https://git.example/you/my-phone.git#v1   # 或者只取入它，指定标签或提交
tools/device.py add --from ../mido                                   # 或者从你工作的目录取入
```

（一旦这块板子有了 `uefi { }` 节，并且是这里唯一有这一节的板子，`DEVICE=mido` 就可以省略：镜像工具正是据此
知道指的是哪部手机。）

仓库会被克隆到 `build/device-sources/`，其中的设备包复制到 `pexpert/boards/`，并用这里的代码校验；
`tools/device.py list` 说明每个设备包从哪里来，再次运行同一条命令或 `tools/device.py update mido` 会获取仓库
当前的内容。`make phone` 最后生成一个包含加载器、内核和启动参数的镜像（`build/images/NAME/`），
`make publish DEVICE=NAME REPO=DIR` 把它放进那个仓库的 `images/` 中，供他人启动（[images.md](../building/images.md)）。
内核的每个驱动和功能对你的手机都和对其他手机一样可用：一块板子开启什么由它的 `features` 决定，每个功能需要
什么见 [features.md](../features.zh.md)（`tools/boards.py status NAME` 会告诉你你的板子接下来可以开启什么）。

## 仍然与最初两部手机绑定的部分

直说出来，免得有人踩坑才发现：

- **GPU。** `bsd/dev/board/gpu/adreno.c` 启动 A660 系列的 Adreno。两部手机之间的差异是数据（板级文件中的 `gpu { }`，功能
  `gpu-a660`），GPU 各模块的位置也是数据（SoC 文件中的 `adreno { }`），所以第三部 642 或 642L 只需填写两节。
  启动序列本身（GMU 的寄存器、时钟控制器的布局、zap shader 的交接）只在这两颗芯片上运行过：其他代际的 Adreno
  需要修改驱动。zap shader 在交给 TrustZone 之前写入的内存（`bsd/dev/board/gpu/adreno_firmware.c` 中的 `ZAP_MEMORY`，0x8b71a000）
  是这两部手机的 `qcom,gpu-zap` 保留区；如果你的手机内存布局把它保留在别处，就必须在 `gpu=1` 走到第 19 步之前
  改掉它，否则 shader 会写进内核正在使用的 RAM。
- **内存带宽投票**（`ddr-rpmh`）的地址在 SoC 文件中（`rpmh { }`），但它假定了两部手机都具备的条件：sequencer
  的第一个槽位组是 active 的，内存的总线时钟管理器名为 MC0、SH0 和 ACV。`ddr=1` 只查看并打印你的 SoC 有什么。
- **声音、麦克风、摄像头和 Wi-Fi** 是特定部件的驱动：SoundWire 上的 WCD938x 编解码器，SoC 的 Wi-Fi DSP 上的
  WCN6750 射频，SM7325 摄像头模块上的四种摄像头传感器芯片（`bsd/dev/board/media/camera.c` 中的 `chips[]`）。它们是新手机上
  工作量最大的部分。拥有这些部件的手机之间的所有差异都是数据：
  - 在 SoC 文件中：各模块的位置（`pins { }`、`clocks { }`、`rpmh { }`、`ipc { }`、`lpass { }`、
    `camera { }`），麦克风 SoundWire 的 LPASS 引脚（`lpass { }` 的 `swr-tx-pins`），以及这些部件的 DMA 所用的
    SMMU 流（`smmu { }` 的 `audio-stream`、`wifi-stream`、`camera-stream`，传感器中枢和移动数据则是
    `sensors-stream`、`ipa-stream`、`ipa-uc-stream`）；
  - 在板级文件中：扬声器的总线、地址、声音引脚和 TDM 接口（`speaker { }`），编解码器的复位（`mic { }`），射频的
    引脚、供电和固件文件（`wifi { }`），以及摄像头（`camera { }`：给它们供电的 PMIC，以及每个传感器一个
    `sensor@N` 节点，含芯片型号、引脚、MCLK、CSI 接收器、供电和对焦马达的供电）。

  留在代码里的是与每个部件通信的方式，以及对摄像头而言时钟控制器所用 PLL 的种类（Lucid PLL0 和 Zonda PLL2，
  与 SM7325 相同）和其时钟的运行频率；每个时钟在哪里、PLL 如何配置、每个输出取自哪个时钟源，都在 SoC 文件的
  `camera { }` 中，驱动据此算出分频。对于触摸控制器、按键、闪光灯、振动马达和扬声器功放，这就是全部：一部这些
  部件接线不同的手机，只需填写板级文件中对应的节，不必修改驱动。[features.md](../features.zh.md) 列出了每个功能需要
  什么。
- **调制解调器**（`modem-sm7325`，`bsd/dev/board/modem/mpss.c`）的地址取自两个文件：SoC 文件的 `ipc { }`、`rpmh { }`、
  `smmu { }` 和 `ipa { }` 说明各模块的位置，板级文件的 `modem { }` 说明手机为调制解调器镜像、IPA 镜像和调制解调器的
  文件系统保留了哪些内存。`tools/boards.py new` 会在手机的设备树中找到它们。留在代码里的是 SM7325 的调制解调器及其
  IPA（4.11）的启动顺序：其他芯片尚未试过。
- **Darwin 的摄像头**（`userland/components/camera/src/camera_device.c`，Darwin 16.5 那一代）按 iPhone X 的方式呈现两个
  摄像头（光学参数和格式，Darwin 的拍摄栈按它们匹配预设）。手机的哪个传感器是后置、哪个是前置，以及某个传感器
  的画面是否上下颠倒，由板子决定（`camera { }` 的 `darwin-sensor`、`darwin-front`，传感器的 `upside-down`）；
  传感器的色彩调校按芯片查找（`fw/camera-CHIP.isp`，由 `userland/components/camera/tools/camtuning.py` 根据手机的调校
  文件生成）。
- **写入手机存储**需要移植自己的一个分区，名为 `darwin`，以及它在板级文件 `storage { }` 中的 GPT 条目：两个
  GUID、首块和末块，以及允许写入的起始块。加载器只对每个字段都与该条目一致的分区执行写入
  （`boot/loader/src/own_partition.c`），内核也只在那里请求写入（`bsd/dev/board/storage/ufs.c`），固件则把写入限制在
  该分区内。没有 `storage { }` 的板子永远不会写入；读取照常工作，数据卷放在 RAM 中。
- **Renoir 自己的启动路径**使用的加载器和工具还不在本仓库中（见 [architecture.md](../architecture.zh.md) 中的
  “What is not in this repository”）。
