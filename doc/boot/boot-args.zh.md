# 启动参数

> 英文原文：[boot-args.md](boot-args.md)，译自提交 465efb99。译文如与原文不一致，以原文为准。

英文原文列出内核读取的每一个启动参数（三百多个），按读取它们的文件分组。它由 `tools/bootargs.py` 根据
内核源码和 `makedefs/patches` 生成（`make docs`），每个参数的说明就是代码旁边的注释原文。因此那张表没有
翻译：它随源码变化，注释也以英文写成。本文翻译它的说明部分，并列出移植一部新手机时最先用到的参数。

- 参数用 `--boot-arg NAME=VALUE` 传给启动工具，或者写在加载器的命令行中。板级文件 `boot { }` 节的 `bootargs`
  是一次普通运行使用的参数，`--boot-arg NAME=VALUE` 会添加到其中或替换其中的一个
  （`pexpert/boards/_template/board.dts`）。
- 没有给出的参数会让它的功能保持关闭，除非说明中另有说法：手机硬件的驱动在被要求之前什么也不做。
- 还没有注释提到的参数，在原文中显示为“—”（原文写出了个数）。
- 要为一个参数写说明，在读取它的地方旁边写一条含有 `name=` 的注释，然后运行 `make docs`。
- Apple 自己的启动参数（`debug=`、`serial=`、`-v` 等）与任何 XNU 中一样有效，不在列表中。

## 原文的分组

英文原文按以下六组排列，每组下面是读取参数的源文件，每个文件一张表：

| 原文标题 | 内容 |
| --- | --- |
| Display, graphics and input | 显示、GPU、触摸、按键、传感器 |
| Power, CPU and temperature | 电池、CPU 频率、温度、内存带宽、核心 |
| Sound, camera, haptics, flashlight | 音频 DSP、声音、麦克风、扬声器功放、相机、振动、闪光灯 |
| Wi-Fi, Bluetooth and network | Wi-Fi、蓝牙、基带、网络 |
| Storage and file systems | UFS、稀疏镜像、APFS、ramfs |
| Kernel core, processes and diagnostics | 系统调用、进程、返回加载器、诊断 |

要查某个参数的完整说明，在原文中搜索它的名称，再看表格所在标题中的源文件。

## 移植时最先用到的参数

这些是 [porting.zh.md](../porting/porting.zh.md) 第 4、5 步使用的参数，按尝试的顺序排列。每个驱动还要求板子列入它的功能，
否则日志中是 `...: disabled: this board's board.dts lists no "FEATURE"`（[troubleshooting.zh.md](../debugging/troubleshooting.zh.md)）。

| 参数 | 作用 | 读取它的文件 |
| --- | --- | --- |
| `cpus=1` | 只用一个核心启动。这是 XNU 自己的参数；第一次启动用它，之后再用全部核心。 | XNU |
| `fb_scan=1` | 命令模式面板按面板自己的刷新写入画面，默认开启。 | `iokit/Kernel/MiniIOMobileFramebuffer.cpp` |
| `backlight=1`、`backlight=2` | 1 只读取 DSI 控制器的版本和状态并记录日志；2 通过 DCS 设置亮度。 | `bsd/dev/board/video/backlight.c` |
| `thermal=1`、`thermal=2` | 1（默认）只查看，每十秒记录一次最高温度，什么也不写；2 在过热时限制 CPU 频率。 | `bsd/dev/board/power/thermal.c` |
| `cpufreq=1` | 让每个核心分组运行在频率表中的一行上。没有它，所有核心都在 300 MHz。之后加上 `thermal=2`。 | `bsd/dev/board/cpufreq/cpufreq.c` |
| `cpuload=MS` | 每 MS 毫秒把每个核心的繁忙程度写进加载器的日志。 | `bsd/dev/board/core/bench.c` |
| `ddr=1`、`ddr=2` | 1 只读取命令数据库中内存总线的时钟管理器；2（与 `cpufreq=1` 一起）为带宽投票。 | `bsd/dev/board/cpufreq/ddr.c` |
| `buttons=1` | 读取 PMIC 上的按键并记录每次按下和松开。这个驱动只读取。 | `bsd/dev/board/input/buttons.c` |
| `battery=1` | 读取手机常驻 UEFI 报告的电池状态（功能 `battery-uefi`）。 | `bsd/dev/board/power/battery.c` |
| `touchscreen=-1`、`touchscreen=1` | -1 只查看引脚和芯片的身份，什么也不改；1 给触摸控制器上电、复位并读取触摸。 | `bsd/dev/board/input/goodix.c`、`fts.c`、`touch_spi.c`、`ft5x06.c` |
| `ft5x06_steps=N` | FT5x06 系列的启动在第 N 步之后停止，并关闭为这几步打开的电源。 | `bsd/dev/board/input/ft5x06.c` |
| `touch_maker=NAME` | `synaptics` 或 `novatek`：`touch-spi` 先问哪一个（加载器按手机的设备树给出）。 | `bsd/dev/board/input/touch_spi.c` |
| `touch_fw=NAME` | 发送给 Novatek 控制器的固件文件，从加载器由手机读出的文件中选取。 | `bsd/dev/board/input/touch_spi.c` |
| `adsp=1` | 启动音频 DSP；声音（`sound=N`）、麦克风（`mic=N`）和传感器（`sensors=N`）都需要它。 | `bsd/dev/board/soc/adsp.c` |
| `gpu=1` | 启动 GPU，交给窗口服务器绘制；需要小镜像中有 GPU 的固件。显示画面不需要它。 | `bsd/dev/board/gpu/adreno.c` |
| `bt=-1`、`bt=1`、`bt=2` | -1 只读取并记录；1 上电并读取控制器的版本，运行结束时断电；2 把控制器交给 Darwin（bluetoothd）。 | `bsd/dev/board/bluetooth/bt_uart.c`、`bt_wcn6750.c` |
| `wifi=1` | 启动 Wi-Fi 的全部所需步骤，把站点交给 Darwin。 | `bsd/dev/board/net/wifi.c` |
| `ufs_write=1` | 只有移植自己的分区（`/dev/rufs_darwin`）接受写入，且只接受整块；需要板级文件中的 `storage { }`。 | `bsd/dev/board/storage/ufs.c` |
| `memfloor=MB` | 几个系统守护进程内存限制的下限；`memfloor=0` 关闭它。 | `bsd/kern/kern_exec.c` |

各个级别的确切含义以原文表格中的注释为准。
