# 设备

> 英文原文：[README.md](README.md)，译自提交 d8848433。译文如与原文不一致，以原文为准。

一台设备由数据描述，写在它的设备包中的两个文件里：

| 什么 | 在哪里 | 说明什么 |
| --- | --- | --- |
| **板级文件** | `NAME/board.dts`，旁边是手机的 README 和笔记 | 设备有什么：它的 SoC、可以启动的驱动（`features`）、面板亮度的控制（`backlight { }`）、温度下限（`thermal { }`）、存储中唯一允许写入的分区（`storage { }`）、按键、PMIC 的时钟、触摸控制器、手电筒、振动马达、运动传感器、功放、麦克风的编解码器、摄像头、音频 DSP、GPU、Wi-Fi 无线电和蓝牙（`buttons { }`、`rtc { }`、`touch { }`、`touch-i2c { }`、`torch { }`、`haptic { }`、`imu { }`、`speaker { }`、`mic { }`、每个带一张 `sensor@N { }` 表的 `camera { }`、`adsp { }`、`modem { }`、`gpu { }`、`wifi { }`、`bluetooth { }`、`bt-wcn6750 { }`），告诉 Darwin 界面的屏幕信息（`screen { }`），加载器如何识别它（`loader { }`），它的 UEFI 在哪里运行（`uefi { }`），它的默认启动参数（`boot { }`）。 |
| **SoC 文件** | `NAME/soc.dtsi` | 芯片的各个模块在哪里：中断控制器和核心（`platform { }`）、时钟控制器（`clocks { }`）、DSI 控制器（`display { }`）、它自己的引脚（`pins { }`）、PMIC 仲裁器（`spmi { }`）、SMMU（`smmu { }`）、摄像头子系统的模块（`camera { }`）、麦克风通路上的音频子系统模块（`lpass { }`）、通往其他处理器的途径（`ipc { }`）、调制解调器数据通往内存的途径（`ipa { }`）、RPMh（`rpmh { }`）、GPU 的模块（`adreno { }`）、温度传感器（`thermal { }`）、CPU 调频模块及其核心分组（`cpufreq { }`）、SCMI 性能 mailbox（`scmi-perf { }`），以及模拟器的 virtio 传输（`virtio { }`）。 |

`arch/arm64/boot/dts/_template/board.dts` 和 `arch/arm64/boot/dts/_template/soc.dtsi` 解释了每一个键；
`arch/arm64/boot/dts/_template/README.md` 是设备包 README 的格式，`tools/boards.py new` 把它复制到新的设备包中。

## 格式

两个文件都按设备树源码的写法书写：即手机的 Android 设备树的语法，也就是移植者每天读的那种，所以一个值可以照着
那里的写法搬过来。只采用其中一小部分语法（由 `tools/boardfile.py` 严格读取，并指出哪一行有问题）：

```dts
/dts-v1/;

// A comment to the end of the line; /* ... */ as well.
/ {
	name = "mido";                          // a string
	soc = "sm7350";
	features = "cpufreq-epss", "buttons-pmic";      // several strings

	backlight {                             // a section is a node
		type = "dcs";
		min = <1>;                      // a number, in <>: decimal or 0x...
		max = <2047>;
	};
	thermal {
		floor-mhz = <1000 1100 1100>;   // several numbers
	};
	loader {
		fb-base = <0xE1000000>;
		uefi-charger;                   // a flag: written, it is on; left out, off
	};
	camera {
		pmic-pins = <4 5>;
		sensor@0 {                      // several tables of one kind: NAME@0, NAME@1, ...
			name = "wide";
		};
	};
};
```

示例中的注释依次说明：`//` 注释到行尾，`/* ... */` 也可以；字符串；多个字符串；一个 section 就是一个节点；数字写在
`<>` 中，十进制或 `0x...`；多个数字；标志：写出来就是开，省略就是关；同一种表可以有多张：`NAME@0`、`NAME@1`……

- 名字用短横线连接（`floor-mhz`、`dsp-memory`）；32 位放不下的地址写成 `/bits/ 64 <0x1c0000000>`。
- 设备树中的其他东西（标签、`&引用`、`#include`、删除）不被接受：这些文件由工具读取，而不是编译，其中的每个值都
  明确写出。
- 根节点可以在文件中靠后的地方再次打开（两次 `/ { ... };`），与 `dtc` 允许的一样。
- 以前的 `board.toml` 或 `SOC.toml` 用 `tools/boards.py convert FILE` 转换，注释会保留。

## 设备包放在哪里

本分支上有模拟器的设备包（`arch/arm64/boot/dts/qemu-virt`）、模板，以及一台由其维护者放在这里的手机的设备包：
`arch/arm64/boot/dts/redmi-note-10-je`（小米 Redmi Note 10 JE，SM4350）。其他手机是仓库
[`devices` 分支](https://github.com/oosexgang/xnu-kernel-qcom/tree/devices)上的设备包：每台一个目录，不含任何代码。
它们按自己的节奏变化，在那里添加一台手机不需要碰内核。

```sh
tools/device.py available               # the packages the devices branch has
tools/device.py add renoir              # bring one into this checkout: arch/arm64/boot/dts/renoir
tools/device.py list                    # what is here, and where each is from
tools/device.py remove renoir           # take it out again
tools/device.py add mido --from ../my-packages      # from a directory, or another branch or commit
tools/device.py export mido ../darwin-devices       # a package made here, to a checkout of the devices branch
```

即：`available` 列出 `devices` 分支上的设备包；`add` 把一个带进当前检出目录；`list` 列出这里有哪些以及各自的来源；
`remove` 再把它移除；`--from` 从某个目录、另一个分支或提交中取；`export` 把这里做好的设备包导出到 `devices` 分支的
检出目录中。

带进来的设备包位于 `arch/arm64/boot/dts/NAME/`，git 在这里忽略它：设备包在保存它的地方修改，而不是在代码的检出
目录中。`tools/boards.py --devices DIR` 或环境变量 `DARWIN_DEVICES`（写法同 `PATH`）指定的任何目录中的设备包也会被
找到，所以把 `devices` 分支检出在本目录旁边，不用复制任何东西就能工作：

```sh
git worktree add ../darwin-devices devices
export DARWIN_DEVICES=$PWD/../darwin-devices
```

## 由它们生成什么

![设备包和 SoC 文件在构建时变成三张表；启动时加载器给出板子的名字，内核找到它那一行](../../../../Documentation/assets/device-data.svg)

```sh
tools/boards.py list                    # the boards that are here
tools/boards.py show renoir             # one board with its SoC's values
tools/boards.py status renoir           # what it has on, what it could turn on, what the rest waits for
tools/boards.py doctor mido             # a package being started: step by step, what is there and what is left
tools/boards.py check                   # validate everything; says which file and why
tools/boards.py new NAME --soc SOC --dts device-tree.dts    # start a new board from an Android device tree
tools/boards.py compare renoir --dts device-tree.dts        # a board and its SoC file against a device tree
```

即：`list` 列出这里的板子；`show` 显示一块板子及其 SoC 的值；`status` 说明它打开了什么、还可以打开什么、其余的在
等什么；`doctor` 逐步检查一个正在起步的设备包，有什么、还缺什么；`check` 验证一切，指出哪个文件、为什么；`new`
根据 Android 设备树开始一块新板子；`compare` 把板子及其 SoC 文件与设备树对照。

`tools/boards.py gen` 为在场的板子把三张表写入 `build/boards/`：

- `board_table.h`，内核的表。启动时内核查找加载器在 `/chosen/darwin-board` 中传来的名字。驱动通过 `darwin_board()`
  取得地址，并在启动前询问 `darwin_board_has(DARWIN_HAS_...)`（`board/board.h` 列出了各个功能）。不在表中的板子
  没有任何功能：在没有人描述过的机器上，不会碰任何手机的东西。
- `platforms.h`，加载器的表，包含有 `loader { }` section 的板子。加载器根据它们的 UEFI 报告的帧缓冲地址区分它们。
- `user_boards.h`，注入 Darwin 进程的库对板子的了解（`screen { }`）。它们从注册表中的 `/chosen/darwin-board` 读取
  板子的名字。

这三张表都不保存在仓库中。由各个构建生成（`kernel/build.sh`、`arch/arm64/boot/build.sh`、
`darwin/userland/inj26.sh`），所以构建出来的东西认识的，正好是构建时在场的那些设备包中的板子：先把设备包带进来，
再构建。测试用 `workbench/devices` 中的替身手机生成自己的表。

`sysctl hw.board` 显示正在运行的内核找到了什么：`name`、`soc`、`description`、`features`。

蓝牙 H4 的接线写在 `bluetooth { }` 中：UART 的 SE 和 wrapper 页面、明确的 GCC halt/RCG/vote 偏移、CTS/RTS/TX/RX
引脚及其功能、PMIC 使能的 PPID、sw-ctrl 输入、按顺序排列的 VRM 电源及其毫伏值，以及射频 VRM 时钟的名字。先用
`bt=-1` 观察；`bt=1` 只上电和识别。在没有歧义时，`tools/boards.py new --dts` 会提取蓝牙子节点的 UART 以及 PMIC/TLMM
GPIO 引用。没有 UART 关联的厂商电源节点需要手工对应；时钟投票和资源名仍需对照时钟和电源驱动检查。每个键见模板。

像 redwood 那样接线的 WCN6750 有自己的驱动（功能 `bluetooth-wcn6750`，`drivers/bluetooth/bt_wcn6750.c`）：它的引脚、
时钟投票和电源是那台手机的，所以板子只需说明它的 UART 在哪里，即带串口引擎及其 QUP wrapper 的 `bt-wcn6750 { }`；
时钟控制器、引脚和 RPMh 由 SoC 文件提供。

## SoC 文件

设备包带有它的芯片的 `soc.dtsi`，板子的 `soc = "..."` 指明它。同一颗芯片的两台手机各有一份：
`tools/boards.py new NAME --soc SOC` 从已有该 SoC 的设备包中复制一份，否则就根据手机的设备树写一份新的，每个值都
附有模板对该键的说明。有两样东西从不在设备树中，需要手工填写：显示时钟的寄存器偏移（来自该芯片的 Linux 时钟驱动）
和覆盖外设的窗口（[Documentation/porting.zh.md](../../../../Documentation/porting.zh.md)，第 1 步）。`camera { }` 和
`lpass { }` 目前还不从设备树读取；模板说明了它们的值在厂商设备树的什么地方。

板子只需要它所打开的东西对应的 section：`features = <>;`（无）并使用软件背光的板子一个也不需要。
`tools/boards.py status NAME` 说明某个功能还在等哪个 section，`tools/boards.py compare NAME --dts phone.dts` 随时
可以把 SoC 文件与设备树对照。SoC 文件在注释中写明每个值的来源：设备树节点、Linux 文件。

## 添加一台手机

完整的过程，包括从设备树中取什么、按什么顺序试驱动，见
[Documentation/porting.zh.md](../../../../Documentation/porting.zh.md)。简要地说：

1. `tools/boards.py new NAME --soc SOC --dts your.dts`，并填写它读不到的东西。
2. `tools/boards.py check`，然后 `tools/boards.py status NAME`。
3. 让加载器传递 `darwin-board = "NAME"`。
4. 关闭所有功能启动，然后一个一个地打开。
5. 把设备包（`arch/arm64/boot/dts/NAME/`，带一个说明哪些能用的 README）提交到 `devices` 分支：
   `git worktree add ../darwin-devices devices`，然后 `tools/device.py export NAME ../darwin-devices`，在那里提交，
   连同它的 `soc.dtsi`。

某台设备特有部件的驱动（触摸控制器、功放）是代码，不是数据：它们在 `drivers/board/` 中，为拥有该部件的板子启动。

## 添加一种数据

当驱动需要设备的某样东西，而还没有任何 section 提供它时（一个地址、一个引脚、一个固件目录），它应当成为一个键，
而不是驱动中的常量。`spmi { }` 和 `buttons { }` section 是一个可以照抄的小例子；每一步只改一个地方：

1. **内核的结构体。** 在 `struct darwin_board`（`drivers/board/board.h`）中加一个字段，注释说明它来自哪个文件、
   哪个 section。
2. **schema。** 在 `tools/boards.py` 的 `SOC_SCHEMA` 或 `BOARD_SCHEMA` 中加入这个键及其类型：芯片有的东西放进 SoC
   文件，某一台手机有的东西放进板级文件。如果某个功能没有这个 section 就不能工作，在 `FEATURE_NEEDS` 或
   `FEATURE_NEEDS_OF_BOARD` 中写明；值有可能以值得发现的方式出错的，在 `load()` 中加一项检查。
3. **表。** 在 `table_text()` 中加一行写出这个字段。
4. **文件。** 在 `arch/arm64/boot/dts/_template/` 中解释这个键；在测试需要的地方，把值写进测试用的手机
   （`workbench/devices`）；在拥有它的设备包中（在 `devices` 分支上）写入值，每个值都附注释说明它在设备树或 Linux
   中的出处。
5. **设备树**，如果值在设备树中：写进 `tools/devicetree.py` 的 `from_dts()`，让 `tools/boards.py new --dts` 为下一台
   手机填好它。
6. **驱动**读取 `darwin_board()->…`，数据缺失时在日志中说明，而不是退回到某一台手机的值。
7. **测试。** `workbench/boards_test.py` 测试工具接受什么、拒绝什么，`workbench/board_test.c` 测试内核看到什么。
   模板没有解释 schema 中的某个键时，`make check` 也会失败。

某个功能需要的键是设备包必须跟进的改动：在 pull request 中写明，让 `devices` 分支同时得到它。
