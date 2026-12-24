# 移植检查清单

> 英文原文：[porting-checklist.md](porting-checklist.md)，译自提交 ee3bf0a1。译文如与原文不一致，以原文为准。

从手机的设备树到第一次启动，写在一页上。每一步给出它的命令，以及“完成”是什么样子；每一步的详细说明见
[porting.zh.md](porting.zh.md)，括号中的数字就是那里的步骤编号。MIDO 代表你的手机的设备包名，SOC 代表它的 SoC。

这里没有任何操作会写入手机的存储：`tools/bench` 从内存启动一切，重启后就回到 Android。

## 1. 设备树（porting.zh.md，“需要从手机上取得的东西”）

```sh
adb shell su -c 'cat /sys/firmware/fdt' > fdt.dtb
dtc -I dtb -O dts fdt.dtb > phone.dts
```

完成：`phone.dts` 是运行中的设备树的源码形式，并且你已经有了面板的名字（`adb shell cat /proc/cmdline` 中的
`msm_drm.dsi_display0=`）和厂商为该 SoC 发布的内核源码。

## 2. 设备包（1）

```sh
tools/boards.py new MIDO --soc SOC --dts phone.dts --description "Maker Model"
```

完成：`pexpert/boards/MIDO/` 中有 `board.dts`、`soc.dtsi` 和 `README.md`。`new` 会打印它在设备树中找不到的
东西：记下来，下一步要用。

## 3. 设备树里没有的值（1）

在 `soc.dtsi` 中填入时钟寄存器偏移（在拿到之前，也可以在板级文件的 `backlight { }` 中设置 `type = "soft"`），以及
`new` 打印出的其他内容。然后：

```sh
tools/boards.py check
tools/boards.py doctor MIDO
```

完成：`check` 输出 `N boards, N SoCs: ok`，`doctor` 的第 1 步中没有待填的值，注释中也没有遗留的模板词。

## 4. UEFI（2）

把 Mu-Silicium 移植到这台手机，把它的三个文件放进 `firmware/MIDO/uefi/`（`SILICIUM_UEFI.fd`、`BootShim.bin`、
`device-tree.dtb`：见 [firmware/README.md](../../firmware/README.zh.md)），把它的地址写进板级文件
（`uefi { fd-base; fd-size; }`）。然后：

```sh
boot/loader/mkboot.py --board MIDO -o boot.img
```

完成：它输出 `boot.img: N bytes for MIDO`，并且 `tools/boards.py doctor MIDO` 的第 2 步中没有剩下要做的事。

## 5. 加载器（3）

手机连上电脑，处于 Android 或它自己的 bootloader 中：

```sh
boot/loader/build.sh
BENCH_BOARD=MIDO tools/bench log
```

日志中有 `display W x H at ADDRESS`。把这个地址写进板级文件（`loader { fb-base = <ADDRESS>; };`），把 I/O 窗口
写进 `soc.dtsi`（`platform { io-base; io-size; }`），然后重新构建、再运行一次。

完成：加载器的日志中有 `platform MIDO`，`doctor` 的最后一行是 `MIDO: nothing left to do before the first boot`。

## 6. 内核，不用手机（[building.zh.md](../building/building.zh.md)，[qemu.zh.md](../boot/qemu.zh.md)）

```sh
makedefs/build.sh             # or make kernel-check, with LLVM's tools
make qemu
```

构建出的内核的板子表中包含你的设备包。`make qemu` 在 QEMU 的 `virt` 机器中通过同一个加载器启动它，进入由本仓库
的程序组成的根文件系统中的 shell，并在那里测试它。

完成：构建生成 `BUILD/obj/mach.development.bcm2837`，`make qemu` 的输出中没有 `FAIL` 行。想自己使用这个 shell：
`tools/qemu-kernel.sh --interactive --ramdisk root.img --boot-args rd=md0 KERNEL`（`root.img` 由
`tools/qemu-root.sh root.img` 生成）。

## 7. 第一次启动（4）

由 `userland/darwin/tools/` 构建的系统镜像（[darwin26-boot.md](../boot/darwin26-boot.md)），发送一次：

```sh
tools/bench ramdisk
BENCH_DEFCONFIG=phone_first tools/bench run
```

`phone_first` 是单核、关闭手机的所有部件、控制台显示在屏幕上。

完成：运行的日志（`logs/last.log`）中依次出现：

- `board: MIDO (Maker Model, SOC): no features listed`：内核找到了它那一行；
- `MiniIOMobileFramebuffer: display ... on a panel of ...`：UEFI 的帧缓冲就是显示屏；
- launchd，然后是 SpringBoard：Darwin 已经起来，由软件绘制。

然后用全部核心再来一次：`tools/bench run`，它从板级文件的 `boot { }` 中取 `cpus`。卡在第二个核心说明是 PSCI 的问题：
检查 `soc.dtsi` 中的 `psci` 和 `core-shift`。

## 之后

[porting.zh.md](porting.zh.md) 第 5 步：`tools/boards.py status MIDO` 列出每个功能以及它还需要什么；一次打开一个。
出了问题时，在 [troubleshooting.zh.md](../debugging/troubleshooting.zh.md) 中查找对应的消息。
