# 构建

> 英文原文：[building.md](building.md)，译自提交 1b8fc635。译文如与原文不一致，以原文为准。

可以构建什么，从准备工作最少的到最多的。

| 内容 | 命令 | 需要 |
| --- | --- | --- |
| 各项检查 | `make check` | 一个 C 编译器、Python 3.12+、git。可选：`gcc-aarch64-linux-gnu` 和 `qemu-user`（以 arm64 代码运行驱动测试）、`shellcheck`、`clang` 和 `lld`（加载器）。 |
| 加载器 | `boot/loader/build.sh` | `clang`、`lld`。 |
| 内核 | `makedefs/build.sh` | Linux 或 macOS，下面列出的主机软件包，iPhoneOS SDK，以及目标手机的设备包。 |
| Darwin 镜像与启动 | [darwin26-boot.md](../boot/darwin26-boot.md) | Apple 的 IPSW、手机，以及团队工作树中尚未发布的部分。 |

## 各项检查

```sh
make check
```

运行 lint，校验现有的设备包，检查 `doc/boot/boot-args.md` 是否为最新，并运行主机测试。这里的一切都不需要
手机、手机的设备包或 Darwin：测试针对 `tests/devices/` 中的替身手机运行。CI 在每次 push 时运行同样的内容，
另外还针对 Apple 的发布版本运行 `makedefs/verify.sh` 和 `makedefs/syntax-check.sh`。在发布压缩包解开后的目录树中
（没有 git）也同样可以运行：检查的是发布版本列出的文件（`.tracked-files`，`tools/files.py`）。所有可选软件的
Debian/Ubuntu 软件包：

```sh
sudo apt-get install gcc-aarch64-linux-gnu qemu-user shellcheck clang lld zlib1g-dev libssl-dev
```

## 加载器

```sh
boot/loader/build.sh             # boot/loader/loader.efi
```

它包含 `platforms.h`，即它认识的板子；脚本会先根据现有的设备包把它生成到 `build/boards/` 中。修改板级或 SoC
文件之后，不需要手工运行任何东西。加载器认识的是构建它时存在的那些板子；没有任何设备包时，只认识模拟器的板子。
链接是可复现的：同样的源码和同样的设备包得到同样的文件。

## 构建配置

一次构建由仓库顶层的文件描述，就像 Android 内核保存它们的那样：`build.config.common`（Apple 的内核配置
`DEVELOPMENT`，警告不当作错误，不做链接时优化，SDK 的版本），由各个目标自己的文件读取：

| 文件 | 由谁读取 | 设置什么 |
|---|---|---|
| `build.config.arm64` | `makedefs/env.sh`（`makedefs/build.sh` 及所有内核工具） | `ARCH_CONFIG=ARM64`、`MACHINE_CONFIG=BCM2837`、`XNU_ARCH=arm64`（无指针认证）：内核为 `BUILD/obj/mach.development.bcm2837` |
| `build.config.darwin27` | `userland/darwin/userland/env.sh`（镜像脚本） | `IOS`（解开的 IPSW，`../ios27`）、`WALLPAPER=yellow`、`METAL` |
| `build.config.arm64.llvm` | 设置 `BUILD_CONFIG=build.config.arm64.llvm` 时的 `makedefs/env.sh`（`make kernel-check`） | 与 `build.config.arm64` 相同的内核，但 Mach-O 工具用 LLVM 的：`TOOLCHAIN=llvm`，`XNU_CLANG_DIR` 为带有 `ld64.lld` 的最新 `/usr/lib/llvm-N/bin` |
| `build.config.loader` | `boot/loader/build.sh`（`make loader`） | `LOADER_CC=clang`、`LOADER_TARGET`、`LOADER_LINK=lld-link`、`LOADER_BASE=0xA1000000`、`LOADER_CFLAGS`（payload 保留在别处时：`-DPAYLOAD_BASE=`、`-DPAYLOAD_MAX_SIZE=`） |
| `build.config.qemu` | `tools/qemu-kernel.sh`、`tests/loader_boot_test.sh` | `QEMU`、`QEMU_CPU=cortex-a76`、`QEMU_MEMORY=6G`、`QEMU_ACCEL`、`QEMU_GIC=3`、`QEMU_FIRMWARE`（否则取 `QEMU_FIRMWARE_PLACES` 中的第一个） |
| `build.config.bench` | `tools/bench` | `BENCH_BOARD`、`BENCH_SECS=180`、`BENCH_FOLLOW=10` |
| `build.config.release` | `tools/release.sh` | `RELEASE_NAME=darwin-kernel`、`RELEASE_DIR=build/release`、`RELEASE_GZIP_LEVEL=9` |

环境变量中给出的值会被保留（`KERNEL_CONFIG=RELEASE makedefs/build.sh`、`WALLPAPER=blue
userland/darwin/userland/root26-darwin.sh`、`QEMU_MEMORY=8G tools/qemu-kernel.sh ...`）；`BUILD_CONFIG=FILE`、
`DARWIN_BUILD_CONFIG=FILE`、`LOADER_BUILD_CONFIG=FILE`、`QEMU_BUILD_CONFIG=FILE` 或 `RELEASE_BUILD_CONFIG=FILE`
指定读取顶层的另一个文件：你自己的配置就是放在那里的一个文件，它先读取它要修改的那个文件
（或 `build.config.common`）。

## 内核

### macOS

使用安装了 iPhoneOS SDK 的 Xcode 以及 Homebrew。环境检查会列出缺少什么；加上 `--install` 会安装所需的
Homebrew 软件包：

```sh
tools/setup-macos.sh --check
tools/setup-macos.sh --install       # gawk、LLVM、Python 3.12 和 xz
```

用 Xcode 的 clang、iPhoneOS SDK 和 Mach-O 工具构建。XNU 源码及其依赖放在检出旁边，而不是检出里面：

```sh
makedefs/build.sh
```

在 macOS 上，构建默认选择 `TOOLCHAIN=apple`，即用 Xcode 的链接器链接手机内核。如果要改用 Homebrew 的 LLVM
编译和链接（这是构建检查，不是用来在手机上启动的镜像）：

```sh
BUILD_CONFIG=build.config.arm64.llvm makedefs/build.sh
```

`DARWIN_SDK` 可以指向另一个 iPhoneOS SDK，`XNU_CLANG_DIR` 可以选择另一个 clang/工具链目录。构建时 Python 3.12
排在最前面，因为项目的一些工具使用了该版本才加入的语法。

### Linux

要求：

- 软件包：`base-devel git curl clang lld python perl xz
  flex bison m4 autoconf automake gawk`。即使默认的 awk 是别的实现（Debian 和 Ubuntu 的 mawk），也需要 GNU awk：
  系统调用表的生成器会写出一个转义序列，mawk 会原样保留它。在 Ubuntu 上：`apt-get install build-essential git
  curl clang lld python3 perl xz-utils flex bison m4 autoconf automake gawk`。
- 内核本身需要 clang 19 或更新版本：xnu-12377 的头文件使用了 `__builtin_clzg` 和 `__builtin_ctzg`，clang 18
  没有它们（`kern/bits.h`：“use of undeclared identifier”）。如果系统的 `clang` 较旧，就在旁边安装一个较新的，
  并把 `XNU_CLANG_DIR` 指向它；在 Ubuntu 24.04 上：`apt-get install clang-20 lld-20` 以及
  `XNU_CLANG_DIR=/usr/lib/llvm-20/bin`。主机工具继续使用系统的。
- `iPhoneOS16.5.sdk` 的头文件，以及 Mach-O 工具（链接器、`libtool`、`nm`、`strip`……）。二选一：
  - [theos](https://theos.dev/docs/installation-linux)，带它的 Linux 工具链和该 SDK，放在 `~/theos` 或 `THEOS`
    指向的地方：cctools 的 `ld64`，与团队的构建方式相同；或者
  - LLVM 自己的 Mach-O 工具，与上面的 clang 来自同一个 LLVM（`ld64.lld`、`llvm-libtool-darwin`、
    `llvm-nm`……：在 Ubuntu 上是 `lld-20` 和 `llvm-20`），只需 SDK 的目录：theos 把它保存在 `sdks` 仓库中，
    `git clone --depth 1 --filter=blob:none --sparse
    https://github.com/theos/sdks && git -C sdks sparse-checkout set iPhoneOS16.5.sdk` 只取那一个目录
    （233 MB）。`DARWIN_SDK` 指明它的位置。`makedefs/host/llvm` 弥补了 LLVM 的链接器和 libtool 在参数上的不同。
    `ld64.lld` 没有实现 `-image_base`、`-segment_order` 和 `-static`，而 XNU 用它们来安排内核的布局：链接时给
    各个段命名，使 lld 按 XNU 断言的顺序放置它们，再由 `makedefs/host/llvm/place-kernel.py` 把镜像移到内核的地址，
    并给它内核的 load command。这样生成的内核**可以在 QEMU 中启动**（`tools/qemu-kernel.sh`，见下文）；还没有在
    手机上试过，团队的内核是用 theos 的 `ld64` 链接的。

  如果有 theos，`makedefs/build.sh` 就用它，否则用 LLVM 的；`TOOLCHAIN=cctools` 或 `TOOLCHAIN=llvm` 可以指定。
  `make kernel-check` 是用 LLVM 工具并显示编译器警告的检查，与安装了什么无关。在 Ubuntu 24.04 上用 LLVM 工具、
  不用 theos 完整构建一次（用来检查修改能否编译和链接；用于手机的内核由 theos 的 `ld64` 链接）：

  ```sh
  sudo apt-get install build-essential git curl clang lld python3 perl xz-utils flex bison m4 autoconf \
      automake gawk clang-20 lld-20 llvm-20
  XNU_CLANG_DIR=/usr/lib/llvm-20/bin DARWIN_SDK=$PWD/../sdks/iPhoneOS16.5.sdk makedefs/build.sh
  ```

内核构建时带有一张表，其中是设备包在场的那些板子。除了模拟器（以及本分支上的
`pexpert/boards/redmi-note-10-je`），仓库不描述任何手机，所以先把手机的设备包取进来：

```sh
tools/device.py available   # devices 分支上有哪些设备包
tools/device.py add renoir  # 复制到 pexpert/boards/renoir/；或者：make device DEVICE=renoir
tools/device.py add --from https://git.example/you/my-phone.git   # 放在自己仓库里的手机
```

其他位置的设备包通过环境变量 `DARWIN_DEVICES` 找到（若干目录，写法与 `PATH` 相同）。没有任何设备包时构建出的
内核只认识模拟器的板子（`qemu-virt`）：在手机上它找不到自己的那一行，也不会启动任何手机驱动。

```sh
makedefs/build.sh             # 或：makedefs/build.sh -j12
```

第一次运行会完成所有步骤，某一步的结果已经存在时就跳过：

1. **目录树。** `makedefs/assemble.sh` 获取 Apple 固定版本的发布，并据此以及我们的文件（`bsd/`、`osfmk/`、`iokit/` 等）和
   `makedefs/patches/` 生成 `../xnu-12377-darwin`（在仓库旁边）。
2. **依赖**，在 `../xnu-12377-darwin-deps` 中：固定提交的 Apple 开源代码，以及三个主机工具（`mig`、`tcsh`、
   `unifdef`），由 `makedefs/deps/stage1.sh` 获取并构建；与该发布版本相匹配的 macOS SDK 中的 DriverKit 头文件；
   一个由指向 theos 中文件的链接组成的 SDK。
3. 内核的**两个静态库**（firehose、pthread），根据目录树导出的头文件构建。
4. **内核**：`../xnu-12377-darwin/BUILD/obj/mach.development.bcm2837`。

每次运行都会重新生成板子的表（`tools/boards.py gen`），并且只在内容不同时，才把它作为
`bsd/dev/board/board_table.h` 放进目录树，所以板子不变的构建不会因此重新编译任何东西。

之后的运行会使目录树与仓库保持一致，只改动有变化的文件，并重新构建依赖它们的部分。在目录树中所做的工作永远
不会被覆盖（[makedefs/README.md](../../makedefs/README.md)）。

| 变量 | 默认值 | |
| --- | --- | --- |
| `XNU_SRC` | `../xnu-12377-darwin` | 组装好的目录树。 |
| `XNUDEPS` | `$XNU_SRC-deps` | 获取的源码、主机工具、SDK 副本。 |
| `THEOS` | `~/theos` | theos。 |
| `TOOLCHAIN` | 有 theos 时用它的，否则用 LLVM 的 | `cctools`（theos）或 `llvm`（`XNU_CLANG_DIR` 中 clang 旁边的 `ld64.lld` 等）。 |
| `DARWIN_SDK` | `$THEOS/sdks/iPhoneOS16.5.sdk` | 构建所用头文件的 SDK。 |
| `XNU_WARNINGS` | `0` | `1`：显示编译器的警告，并在最后列出 HackiOS 自己文件中的警告（`$XNUDEPS/warnings-ours.txt`），仅限这次构建编译过的文件。 |
| `XNU_CLANG_DIR` | `/usr/bin` | 编译内核所用 clang 的目录（`makedefs/host/xnu-clang`）：19 或更新。 |
| `DARWIN_RENOIR` | `../darwin-renoir` | 可选。如果这个检出存在并且已经构建了其中的 `xnu-deps`，就使用它的主机工具，第 2 步需要获取的内容会少一些。 |

一个内核可以服务于构建它时的所有板子。它按 `MACHINE=BCM2837` 构建，即本移植沿用的公开板级配置，
`DEVELOPMENT`，普通 arm64。

如果 `makedefs/build.sh` 说目录树“is not a tree made by makedefs/assemble.sh”，说明它找到的是早先的 `apply.sh` 生成的
目录树。把它移开，或者让 `XNU_SRC` 指向别处。

## QEMU 中的内核

```sh
make qemu        # 用 QEMU 启动上面构建的内核，直到它自己的第一个进程，并进行检查
```

QEMU 的 `virt` 机器在真正的 UEFI 下启动加载器，加载器像手机固件那样把模拟器的板子交给内核；内核运行一个不含
任何 Apple 内容的根文件系统，它的第一个进程是一个小 shell。[qemu.md](../boot/qemu.md) 说明如何手工运行它、这台机器有
什么，以及检查了什么。

## Darwin 的库

`userland/darwin/userland/inj26.sh` 用内核的交叉编译器（`xnu-clang`，它运行构建内核所用的 clang）把我们的库构建为
iOS 26/27 版本，放到 `$OBJ` 中，然后去掉其中的 PAC 指令（`pacstrip`）并签名（`ldid`）。

| 变量 | 默认值 | |
| --- | --- | --- |
| `DARWIN_SDK` | `$THEOS/sdks/iPhoneOS16.5.sdk` | 构建它们所依据的 SDK，与内核相同。 |
| `DARWIN_LD` | `$THEOS/toolchain/linux/iphone/bin/ld` | cctools 的 ld64，把它们链接为 arm64e。没有它时，由 LLVM 的 `ld64.lld` 链接为带 chained fixups 的 arm64，再把它们的头部标为 arm64e：dyld 不接受 `ld64.lld` 由 arm64e 代码生成的结果（[darwin26-boot.md](../boot/darwin26-boot.md)）。 |
| `LDID` | PATH 中的 `ldid`，否则用 theos 的 | 用于签名。 |

`pacstrip` 拒绝处理的文件会让构建停止（`userland/darwin/userland/env.sh` 中的 `pac_strip`）。

## Wi-Fi

射频的驱动是 Linux 的 ath11k，不加修改地在我们的一个适配层（`makedefs/lx/`）上编译成一个目标文件；如果它存在，
`makedefs/build.sh` 就把它链接进内核。没有它时内核没有射频，`wifi=1` 会在日志中说明这一点。

```sh
makedefs/build.sh             # 先运行一次：目录树，以及编译该目标文件所依据的内核头文件
makedefs/lx/build.sh          # 获取 Linux 7.0.14 的 ath11k 和 FreeBSD 15.1 的 LinuxKPI（150 和 253 MB，会保留）
makedefs/build.sh             # 这次带上 Wi-Fi 驱动："... bytes), with the Wi-Fi driver"
```

目标文件和压缩包在内核目录树旁边的 `$XNUDEPS/build/ath11k` 中。手机自己的射频固件（它的 DSP 镜像、板级数据、
监管数据库）放进 `firmware/NAME/fw/`，要加入的网络（如果有）放进 `firmware/NAME/fw/network`（先是名称，然后是
密码）：两者都永远不会发布。

## 验证过什么，在哪里验证

| | 验证情况 |
| --- | --- |
| `make check`、`makedefs/verify.sh` | 每次 push 时在 CI 中。 |
| 内核驱动能够编译 | 每次 push 时由 `makedefs/syntax-check.sh` 检查：我们的文件中普通 clang 能够检查的 C 文件，检查语法、类型以及打印内容的格式（在真正的构建中会是错误）。有 DriverKit 头文件时也检查 C++ 文件。`makedefs/syntax-check.skip` 中的文件以及链接需要真正的构建；脚本会打印这两类各有多少。 |
| 组装好的目录树 | 与之前的补丁序列生成的结果逐字节相同。 |
| 加载器的构建 | 每次 push 时，用仓库中的板子以及测试的替身手机编译，没有警告；其中纯 C 的部分（payload、设备树、NVRAM、内存窗口、下载的边界、系统镜像的位置、允许写入的分区）也在主机上运行。它最后一次在手机上运行，是在它的板子表改为生成之前，以及 `uefi-charger` 取代代码中板子名称之前。 |
| 移植流程 | 它的工具和数据步骤每次 push 时在 `tests/porting_test.sh` 中对一部虚构的手机运行。没有在第三部真实手机上运行过。 |
| 常量改为板级数据的驱动 | GPU 的配置和模块、音频 DSP 的固件和内存、按键、PMIC 仲裁器、RPMh 以及 Wi-Fi 射频，现在都来自设备包和 `soc/`。这些值就是代码原来的值，驱动能够编译。按键驱动和闪光灯驱动还在主机上以及 `qemu-aarch64` 下针对仲裁器的模型在两颗芯片上运行（`tests/buttons_driver_test.c`、`tests/torch_driver_test.c`），CPU 调频驱动针对 EPSS 模块的模型运行（`tests/cpufreq_driver_test.c`），内存投票针对 RPMh sequencer 的模型运行（`tests/ddr_driver_test.c`）。修改之后，它们都没有在手机上运行过。 |
| 完整的内核构建 | 在 Ubuntu 24.04 上完整运行过（2026-11-12，以及 2026-11-16 根据 `arch/`、`bsd/miscfs/` 和 `userland/components/` 的新布局再次运行），使用 LLVM 20 的工具、不用 theos，目录树由 `makedefs/assemble.sh` 生成：每个文件都编译了，包括 `syntax-check.sh` 无法检查的那十个，内核链接后没有未定义的符号（18 MB，其中有 HackiOS 驱动的 212 个函数），带两个设备包。设置 `XNU_WARNINGS=1` 时，HackiOS 的文件没有警告。LLVM 的链接器安排内核布局的方式与 cctools 不同，所以这只是检查，不是用于手机的内核：用 theos 的 cctools（团队的构建方式）进行的构建，最后一次是在这次重组之前。 |
| 启动 | 在 QEMU 中，由 LLVM 链接器根据新布局链接的内核：`make qemu`（2026-11-16）把它启动到第一个进程，34 项测试通过（1477 项检查），单处理器和多处理器均可。在手机上：重组之后还没有。 |
| Darwin 的库和小镜像 | 2026-11-16，`userland/darwin/userland/inj26.sh`（全部 19 个，针对 24B119）分别用 cctools 的 ld64 和只用 LLVM 构建，以及基于 27.2 的根文件系统和 cryptex 的 `root26-darwin.sh`：arm64e，没有剩下需要 `pacstrip` 改写的内容。此后没有在手机上加载过。 |
| `makedefs/deps/stage1.sh` | 在 Ubuntu 24.04 上端到端运行过（2026-11-12）：每个固定的源码都按其提交获取，macOS 13.3 SDK 的校验和一致，`mig`、`migcom`、`tcsh`、`unifdef` 和 `unzbm` 构建并运行。不在 CI 中：它要获取几百兆字节的数据。 |

重组之后的第一次启动是需要关注的。如果某个驱动在手机上的表现不同，就把 `hw.board.*` 以及该驱动最初的几行
日志与板级文件对照：它以前携带的每个值都会打印出来，或者可以在那里读到。
