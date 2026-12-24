# 快速上手

> 俄文原文：[quickstart.ru.md](quickstart.ru.md)，译自提交 66a66fb2。译文如与原文不一致，以原文为准。

简短、按步骤：从一台干净的 Ubuntu 到为你自己的手机构建出一个镜像，并用一条命令启动它。每一步的细节在英文文档中，
链接就在旁边；已有中文译文的，链接指向译文。到达手机上 Darwin 27 的完整过程见
[darwin27-ubuntu.ru.md](../boot/darwin27-ubuntu.ru.md)（俄文）。

## 1. 机器

```sh
tools/setup-ubuntu.sh --check     # 缺少什么（分组：check、kernel、loader、qemu、phone）
tools/setup-ubuntu.sh             # 全部安装
make check                          # 所有不需要手机的检查：必须通过
```

`iPhoneOS16.5.sdk` 的头文件以及（可选的）theos 需要另外安装：[building.zh.md](building.zh.md)。

## 2. 自己的手机放在自己的仓库里

内核不与任何一部手机绑定：与设备有关的一切（地址、引脚、供电、开启哪些部件）都在设备包里，即 `board.dts` 和
`soc.dtsi`。设备包可以放在单独的仓库里：

```sh
adb shell su -c 'cat /sys/firmware/fdt' > fdt.dtb     # 从运行 Android 的手机取出设备树，需要 root
dtc -I dtb -O dts fdt.dtb > phone.dts
tools/device.py init ../mido --name mido --soc sm7325 --dts phone.dts --description "我的手机"
```

这样会得到一个仓库，其中有设备包、`BUILDING.md`、`.gitignore`（IPSW、固件和 Android 设备树不会进入仓库），以及
每次 push 时运行的检查。设备包从 `phone.dts` 中得到各个模块的地址、核心、面板和按键；设备树里没有的，按
[porting.zh.md](../porting/porting.zh.md) 填写：每个键在 `pexpert/boards/_template/board.dts` 中都有说明。要检查这个
设备包，先把它取进内核的工作副本：`tools/device.py add --from ../mido`。第一次启动前它还缺什么，由
`tools/boards.py doctor mido` 告诉你；手机接下来可以开启什么，由 `tools/boards.py status mido` 告诉你；在
`../mido` 中修改之后，`tools/device.py update mido` 会重新取入。然后提交仓库，并 push 到别人能够克隆的地方。

## 3. 一条命令构建内核和镜像

```sh
make phone FROM=https://github.com/你/mido.git
```

这条命令会取入设备包（`tools/device.py add --from`），构建内核和加载器，并在 `build/images/mido/` 中生成
**一个镜像**：

| 文件 | 内容 |
| --- | --- |
| `mido.payload` | 加载器、内核和启动参数，放在一个容器里 |
| `boot.img` | 同上，再加上手机的 UEFI（前提是 UEFI 的构建产物在 `firmware/mido/uefi/` 中，并且 `board.dts` 中有 `uefi { }` 节：[porting.zh.md](../porting/porting.zh.md)，第 2 步） |
| `manifest.json` | 镜像包含了什么：提交、设备包、参数、每个文件的 SHA-256 |
| `README.md` | 如何启动它 |

换一组参数：`make image DEVICE=mido DEFCONFIG=phone_look`（`tools/defconfig.py --list` 列出全部）。

## 4. 启动

在手机的 bootloader 中（`adb reboot bootloader`）：

```sh
fastboot boot build/images/mido/boot.img
```

不会向手机存储写入任何内容：一切都在 RAM 中运行，重启即回到 Android。在 QEMU 中，同一个镜像的启动方式与在手机上
相同：`tools/qemu-kernel.sh --image build/images/qemu-virt/qemu-virt.payload`（[images.md](images.md)）。

如果要运行并获得日志和按部件的汇总，可以用 `tools/bench`：它通过 USB 启动我们的加载器，同样不向手机存储写入任何
内容。

```sh
BENCH_BOARD=mido make ready     # 是否一切就绪：内核和加载器认识这部手机且不比源码旧，“身份”，小镜像
BENCH_BOARD=mido make day       # 按顺序运行；日志和 summary.md 在 logs/day-时间/ 中
```

一天的计划以及每次运行应当输出什么：[phone-test.ru.md](../boot/phone-test.ru.md)（俄文）。

## 5. 对 Darwin 来说这是哪一款 iPhone

Darwin 根据 iPhone 设备树中的属性判断自己运行在什么设备上：型号、屏幕、振动马达。这些是 Apple 的数据：仓库和
已发布的镜像中都没有。从你自己的 IPSW 中加入你自己的：

```sh
tools/image.py personalize build/images/mido/boot.img --identity DeviceTree.bin   # 得到 boot-mine.img
```

也可以不用 `DeviceTree.bin`，而是直接给出 IPSW：`--identity iPhone.ipsw --model n104ap`（n104ap 即 iPhone12,1）。
`userland/darwin/tools/unpack.sh` 会把 `DeviceTree.bin` 放在 IPSW 旁边。加载器会从镜像中取得这些属性，并在日志中写出
`identity: from the payload (...)`。

## 6. 把镜像放进手机的仓库

```sh
make publish DEVICE=mido REPO=../mido
cd ../mido && git add images && git commit -m "images: 第一个镜像" && git push
```

镜像会放在 `images/版本/` 中，`images/README.md` 列出所有版本。如果镜像中有 Apple 的数据、系统镜像，或者某个
文件与清单不符，发布会被拒绝。带有手机 UEFI（其中有厂商的驱动）的 `boot.img`，只有在你可以发布它时才用
`--with-uefi` 放进去。

## 7. 开发代码

| 需要 | 命令 |
| --- | --- |
| 修改某个文件后要运行哪些测试 | `tools/tests-for.py --changed`（依据 [MAINTAINERS](../MAINTAINERS)） |
| 单独运行一个驱动的测试 | `tests/mutate.sh 名称_test board/文件.c x x`（`tools/tests-for.py` 会给出确切的命令） |
| 新驱动的骨架 | `tools/new-driver.py 名称 --in 目录`（驱动、它的测试、`make check` 中的一行以及 MAINTAINERS） |
| 检查测试能否发现故障 | `tests/mutate.sh 名称_test board/文件.c '原来的' '改成的'` |
| 提交前的全部检查 | `make check` |
| 发布用的源码 | `tools/release.sh 1.0`（压缩包、SHA256SUMS 以及根据 CHANGELOG 生成的说明，放在 `build/release/`） |

哪类修改该放在哪里，见 [CONTRIBUTING.md](../../.github/CONTRIBUTING.md)。在手机上逐步检查的计划：
[phone-test.ru.md](../boot/phone-test.ru.md)（俄文）。
