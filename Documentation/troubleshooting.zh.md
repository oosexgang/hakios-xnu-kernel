# 故障排查

> 英文原文：[troubleshooting.md](troubleshooting.md)，译自提交 9048e67b。译文如与原文不一致，以原文为准。

某条消息或某个现象是什么意思、该怎么办，按出现的位置分类。每一条都来自某篇文档或打印该消息的源码，并指向它。
“看到的内容”一栏是程序原样输出的英文，没有翻译，便于搜索。

先看这些：

```sh
tools/boards.py check            # 现有的每个板级文件和 SoC 文件：说明是哪个文件、什么原因
tools/boards.py status NAME      # 一块板子：哪些已开启，哪些可以开启，其余的各自还缺什么
tools/boards.py doctor NAME      # 正在起步的设备包：按步骤说明第一次启动前还缺什么
```

在手机上，内核日志中的 `board:` 行说明它找到了哪块板子；在运行中的系统里，`sysctl hw.board` 显示同样的内容
（`name`、`soc`、`description`、`features`）。

下文中，`NAME`、`SOC`、`DIR`、`FILE`、`KEY`、`N` 和 `...` 代表实际文本中那个位置上的内容。

## 板级文件和工具

`tools/boards.py check` 对每个问题打印一行：文件（和节）、一个冒号、原因。各种构建和 `make check` 运行同样的
检查，并在同样的行上停止。每个键都在 `arch/arm64/boot/dts/_template/board.dts` 和
`arch/arm64/boot/dts/_template/soc.dtsi` 中有说明。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `FILE: line N: ...` | 板级文件或 SoC 文件不符合格式要求（arch/arm64/boot/dts/README.md，“The format”）：属性缺少 `;`，值既不是 `"..."` 也不是 `<...>`，标签或引用。 | 修正那一行的语法。在文件能够解析之前，文件的其余部分都不会被检查。 |
| `unknown key "KEY" (known: ...)`、`unknown section SECTION { } (known: ...)`，有相近的名称时，列表前面还有 `, perhaps "OTHER"` | 文件中有这个检出不认识的键或节：拼写错误，或者是为较新代码写的设备包。 | 与消息中的列表对照；`perhaps` 给出最接近的那个。新增键时，设备包和代码要一起修改（[arch/arm64/boot/dts/README.md](../arch/arm64/boot/dts/README.md#adding-a-kind-of-data)）。 |
| `"KEY" is missing`、`KEY = VALUE: ... expected`、`KEY = VALUE: one of ...` | 缺少必需的键，或者值的类型不对。 | 模板说明了每个键接受什么。 |
| `name = 'X': the directory is arch/arm64/boot/dts/NAME` | 板级文件中的 `name` 与其目录名不同。 | 让两者相同。名称由小写字母、数字和短横线组成。 |
| `name = 'NAME': the template, copied as it is` | 为新手机复制了 `arch/arm64/boot/dts/_template/`。模板是参考，每个键都被注释掉了。 | `tools/boards.py new NAME --soc SOC --dts phone.dts` 会写出带有手机自己的值的板级文件（[porting.zh.md](porting.zh.md)，第 1 步）。 |
| `there is no soc.dtsi beside it`、`soc = 'SOC': its soc.dtsi is 'OTHER'` | 设备包没有 SoC 文件，或者板子指定的 SoC 与其 `soc.dtsi` 的不同。 | 复制一个使用该 SoC 的设备包的 `soc.dtsi`，或者根据 `arch/arm64/boot/dts/_template/soc.dtsi` 写一个（[porting.zh.md](porting.zh.md)，第 1 步）；改正错误的那个名称。 |
| `feature "X" is not one the kernel knows (...)`，可能带有 `, perhaps "Y"` | `X` 不是 `drivers/board/board.h` 中的某个 `HAKIOS_HAS_*`：拼写错误，或者设备包需要较新的代码。 | 使用消息列表中的名称。 |
| `feature "X" needs SECTION { } in soc.dtsi`、`feature "X" needs SECTION { } in the board file`、`feature "wifi-wcn6750" needs dsp-memory and dsp-memory-size in wifi { } of the board file` | 板子不能列入其文件中没有地址的功能。`needs channels in spmi { } of ...`、`needs intf1 in display { } and clocks { } in ...` 和 `needs a command-mode panel (backlight { } says video)` 也是如此。 | 填写该节，或者把该功能从 `features` 中去掉。`tools/boards.py status NAME` 对每个功能都会给出同样的说明（`needs ...`，或 `on: STILL NEEDS ...`）。 |
| `type "dcs" needs "KEY"`、`backlight type "dcs" needs SECTION { } in soc.dtsi`、`backlight type "dcs" needs gcc-disp-ahb-cbcr, ... in clocks { } of soc.dtsi` | DCS 亮度需要面板的范围和模式、DSI 控制器的地址，以及三个设备树中都没有的时钟偏移。面板节点表明使用 DCS 时，`tools/boards.py new` 刚生成的板子就会这样。 | 在拿到它们之前，设置 `type = "soft"`，它在任何手机上都能工作（[porting.zh.md](porting.zh.md)，第 1 步）。 |
| `loader { } needs platform { } in soc.dtsi`、`loader { } needs io-base and io-size in platform { } of soc.dtsi`、`io-base must not be 0 (XNU then takes the machine for one without a SoC)` | 加载器对机器的描述来自 SoC 文件的 `platform { }`。 | 填写它。`io-base` 和 `io-size` 是覆盖 SoC 外设、不从 0 开始的一个窗口（[porting.zh.md](porting.zh.md)，第 1 步）。 |
| `more than one board with loader { } and no fb-base (...): the loader tells boards apart by it, and only the emulator goes without` | 某部手机的板级文件有 `loader { }` 节，但没有 `fb-base`。 | 在拿到地址之前，不要写 `loader { }`：构建并启动加载器，读它的 `display W x H at ADDRESS` 行，然后加上带 `fb-base` 的 `loader { }`（[porting.zh.md](porting.zh.md)，第 3 步）。 |
| `fb-base 0x... is also that of NAME` | 现有的两块板子给出了相同的帧缓冲地址，而加载器只靠它区分板子。 | 用你手机上的 `display W x H at ADDRESS` 核对这个值。 |
| `domain_cores adds up to N cores, platform { } has N`、`floor_mhz: one value for each of the N groups of cores (...)` | `cpufreq { }` 中的核心分组、`platform { }` 中的核心数以及板子的温度下限必须一致。 | 改正 `domain-cores`（每个调频分组的核心数）或 `floor-mhz`（每个分组一个下限）。 |
| `no board "NAME" (tools/boards.py list)`，可能带有 `, perhaps "OTHER"`，或说明那里实际有什么（`has a board.toml of before`、`is one directory too deep`、`is there, without a board.dts`） | 对一块设备包不在、或者不在查找位置的板子运行了 `status`、`doctor`、`show` 或 `compare`。 | `tools/device.py add NAME`，或者用 `--devices DIR` 或 `HAKIOS_DEVICES` 指明它所在的目录。设备包是 `DIR/NAME/board.dts`。 |
| `--devices DIR: no such directory`、`note: DIR is one package, board.dts at its top` | `--devices` 和 `HAKIOS_DEVICES` 指定的是存放设备包的目录，每个设备包一个子目录。手机自己的仓库（`tools/device.py init`）则把设备包放在顶层。 | 把这个仓库取进来：`tools/device.py add --from DIR`。 |
| `note: ...: its files are not right yet (tools/boards.py check); taken as they are` | 对一个没有通过检查的设备包运行了 `compare` 或 `show`：照样比较和显示，先打印它的问题。 | 修正上面打印出的问题。 |
| `tools/boards.py new --dts FILE` 之后出现的 `note: ...`，例如 `note: [SECTION] not found in the tree` 或 `note: no panel node in the tree (it may be in the dtbo: dump that as well)` | 设备树中没有说明的内容。文件照样写出了。 | 手工填写这些值。有多个面板时传入 `--panel NODE`。运行中的 Android 的设备树已经应用了 overlay（[porting.zh.md](porting.zh.md)，“需要从手机上取得的东西”）。 |

## 设备包

`tools/device.py` 把手机的设备包从 `devices` 分支，或从 `--from SOURCE`（一个目录、一个分支或一个提交）取进
`arch/arm64/boot/dts/`。更多内容：[arch/arm64/boot/dts/README.md](../arch/arm64/boot/dts/README.md)。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `... has no package "NAME" (it has: ...)` | 来源中没有包含 `board.dts` 的 `NAME` 目录。 | `tools/device.py available` 列出来源中有什么；`--from SOURCE` 指定另一个来源。 |
| `devices is neither a directory nor a branch or commit of this repository (packages are kept on the branch "devices": git fetch origin devices)` | 无法从 `origin` 获取该分支，本地克隆中也没有这个名字的分支。使用 `--from X` 时，这一行以 `X` 开头。 | `git fetch origin devices`，或者给 `--from` 一个包含该设备包的目录。 |
| `arch/arm64/boot/dts/NAME is there and was not brought in by this tool: it may be work of yours. Move it away first (or tools/device.py remove NAME)` | 这个目录是由 `tools/boards.py new` 或手工创建的，`add` 从不替换这样的工作。 | 保留这些工作（`tools/device.py export NAME DIR`，或移走该目录），然后再次 add。 |
| `the package does not fit this checkout: ...` | 板子检查在设备包中发现了问题，打印在这一行上面：它有这个检出没有的键或功能，或者缺少这个检出需要的。设备包照样复制过来了。 | 更新检出，或者取另一个提交中的设备包（`--from COMMIT`）。在它适配之前，`tools/device.py remove NAME`：任何构建遇到没有通过检查的板子都会停止。 |
| `arch/arm64/boot/dts/NAME is not right yet: not exported` | 板子检查在设备包中发现了问题，打印在这一行上面。发送出去的必须是校验过的内容。 | 修正它们（第一节），然后再次 export。 |
| `DIR is not a directory (a checkout of the devices branch: git worktree add DIR devices)` | `export` 复制到一个已经存在的 `devices` 分支检出中。 | `git worktree add ../hakios-devices devices`，然后 `tools/device.py export NAME ../hakios-devices`（[porting.zh.md](porting.zh.md)，第 8 步）。 |
| `URL: the repository cannot be cloned: ...` | `--from` 指定的仓库地址 git 无法克隆：地址、网络，或者是私有仓库而 git 没有可用的凭据。 | 手工运行 `git clone URL` 可以看到原因；用这台机器上的一个检出也可以（`--from DIR`）。 |
| `DIR is there and not empty: a repository is made in a new directory` | `tools/device.py init` 只在空的地方创建手机的仓库。 | 换一个目录，或者移走那里的东西。 |
| `git status` 中看不到 `arch/arm64/boot/dts/NAME/` 的任何内容 | 在主分支的检出中，git 忽略设备包：它们保存在 `devices` 分支上。 | 如上所述，用 `export` 发送设备包。新的 SoC 文件是主分支中的普通文件（[CONTRIBUTING.md](../CONTRIBUTING.md)）。 |

## 内核源码（assemble、export、verify）

每一行以脚本名开头（`assemble.sh: ...`）。组装好的目录树是 Apple 的发布版本，复制进 `kernel/overlay/` 并应用
`kernel/patches/`；[kernel/README.md](../kernel/README.md) 介绍了在其上工作的两种方式。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `DIR is not a tree made by assemble.sh`，或者构建时 `DIR is not a tree made by kernel/assemble.sh (one of the old apply.sh, perhaps): move it away or set XNU_SRC` | 该目录不是带 `upstream` 标签的 git 仓库：是早先 `apply.sh` 生成的目录树，或者别的东西。 | 移走它，或者让 `XNU_SRC` 指向别处（[building.zh.md](building.zh.md)、[migrating.md](migrating.md)）。 |
| `DIR is of another release than kernel/UPSTREAM names: make a new tree` | 目录树是根据 Apple 的另一个提交生成的，而不是 `kernel/UPSTREAM` 现在固定的那个。 | 移走目录树。下一次 `kernel/build.sh` 会生成新的。 |
| `... has TAG at COMMIT, not at COMMIT (kernel/UPSTREAM): not using it` | 获取发布版本的那个仓库中，该标签指向的提交与固定的不同。没有留下目录树。 | 从 Apple 的仓库获取（不带 `--from`），或者给 `--from` 一个本机上含有固定提交的克隆。 |
| `DIR has work that is not in the repository yet (kernel/export.sh DIR takes it over): left as it is` | 不是错误。目录树被编辑过，而仓库没有更新的内容；更新从不覆盖这样的工作。 | 继续构建。工作完成后运行 `kernel/export.sh DIR`。 |
| `DIR has work that is not in the repository, and the repository has changed since the tree was made:`，后面是文件列表 | 两边都有修改，更新会覆盖目录树一侧的修改。 | `kernel/export.sh DIR`，在仓库中处理两者（`git diff`）；或者用 `kernel/assemble.sh --update --discard DIR` 丢弃目录树中的工作。 |
| `patches/NAME.patch does not apply to TAG` | 补丁序列中的某个补丁无法应用到带 overlay 和其前面补丁的发布版本上，例如手工编辑之后。 | 从 git 恢复该补丁。对 Apple 文件的修改在目录树中进行然后导出，绝不直接改补丁（[CONTRIBUTING.md](../CONTRIBUTING.md)）。 |
| `changed files of Apple's that no line of kernel/patches/series claims:`，后面是文件列表 | 导出时发现了不属于任何主题的文件修改。什么也没有写入。 | 在 `kernel/patches/series` 中把每个文件加到它所属的主题下，然后再次导出。 |
| `kernel/overlay is not what an export of the assembled tree gives (above)`、`kernel/patches/NAME is not what an export of the assembled tree gives (above): assemble, then export` | `kernel/verify.sh`：某个补丁被手工编辑成工具不会写出的样子，或者某个文件放错了位置。差异打印在这一行上面。 | 组装一个目录树，对它运行 `kernel/export.sh`，并提交得到的结果。 |
| `DIR has work that is not in the repository: export it first (kernel/export.sh DIR)` | `kernel/import-patch.sh` 不会向带有未导出工作的目录树应用补丁。 | 导出或丢弃那些工作，然后再次导入。 |
| `NAME.patch does not apply to the tree as the repository has it (nothing was exported)` | 补丁是针对其他源码写的。目录树停留在它前面的补丁应用后的状态。 | 用 `git -C DIR status` 查看，修正补丁，再次导入（[migrating.md](migrating.md)）。 |
| `FILE is not a file of the tree (a path as in kernel/overlay)` | `kernel/syntax-check.sh` 接受的是目录树中的路径。 | 用 `bsd/dev/board/thermal.c`，而不是仓库中的路径。 |
| `FILE compiles here: take it off kernel/syntax-check.skip` | 只能由真正构建检查的文件列表中，有一个文件其实可以编译。检查失败，是为了让列表如实反映情况。 | 从 `kernel/syntax-check.skip` 中删去它那一行。 |
| `N of N files failed (above)` | 每个文件最初的几个错误在这一行上面。`ok:` 行中的 `N C++ files not checked (no --driverkit)` 不是失败。 | 修正错误。只有包含了唯独真正构建才有的东西的文件，才应当放进跳过列表。`--driverkit DIR` 也会检查 C++ 文件。 |

## 构建

每种构建需要什么，见 [building.zh.md](building.zh.md)。内核（使用 LLVM 20 的工具，SDK 在 theos 之外）以及
Darwin 27 的库和小镜像，都是根据这个布局（arch/、fs/、components/）构建过的。如果内核构建失败，先看
`kernel/build.sh` 的第 1、2 步，以及 `kernel/syntax-check.sh` 无法检查的那十个文件（[building.zh.md](building.zh.md)，
“验证过什么，在哪里验证”）。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| 构建在类似 `arch/arm64/boot/dts/NAME/board.dts: ...` 的行之后停止 | 每次构建都用 `tools/boards.py gen` 生成板子的表，而它不接受任何没有通过检查的板子。 | 见第一节。或者把设备包拿掉：`tools/device.py remove NAME`。 |
| `build.sh: boards: ...: 1 boards (qemu-virt); ...` | 构建内核时没有任何手机的设备包。它只会认识模拟器的板子：在手机上找不到自己的那一行，不会启动任何手机驱动。 | `tools/device.py add NAME`，或者设置 `HAKIOS_DEVICES`，然后重新构建。`arch/arm64/boot/build.sh` 也是如此。 |
| `build.sh: no iPhoneOS16.5.sdk at DIR (theos' sdks/, or DARWIN_SDK=DIR)` | 内核构建使用该 SDK 的头文件，但在它查找的位置没有。 | 在 `~/theos` 中安装带该 SDK 的 theos（或设置 `THEOS`），或者让 `DARWIN_SDK` 指向该 SDK 目录的一份副本（[building.zh.md](building.zh.md)）。 |
| `build.sh: no Mach-O linker: theos' toolchain in DIR, or LLVM's (ld64.lld) in XNU_CLANG_DIR` | 既没有找到 theos 的 cctools，也没有找到 LLVM 的 Mach-O 链接器。 | 二者有其一即可：带 Linux 工具链的 theos，或者带 `ld64.lld` 的 LLVM 19 或更新版本，并让 `XNU_CLANG_DIR` 指向它的 `bin`（[building.zh.md](building.zh.md)）。两者都有时，用 `TOOLCHAIN=cctools` 或 `TOOLCHAIN=llvm` 选择。 |
| `kern/bits.h: ... use of undeclared identifier '__builtin_clzg'`（或 `__builtin_ctzg`） | 编译内核所用的 clang 比 19 旧。 | 在系统的 clang 旁边装一个较新的，并让 `XNU_CLANG_DIR` 指向它（Ubuntu 24.04：`clang-20`，`/usr/lib/llvm-20/bin`）。 |
| `build.sh: GNU awk (gawk) is needed: ...`，或者成百次的 `init_sysent.c: error: expected expression` | 系统调用表用 awk 生成，只有 GNU awk 能正确写出它。 | 安装 `gawk`。在加入这项检查之前的构建，用系统的 awk 生成了这张表：从目录树中删除 `BUILD/obj/*/bsd/*/init_sysent.c`，然后重新构建。 |
| `stage1: not installed: ...` | 依赖步骤需要的程序不在这台机器上。 | 安装 [building.zh.md](building.zh.md) 为内核列出的软件包。 |
| `stage1: ... is not the archive this was written with (its SHA-256 differs): not unpacked`、`build.sh: ...: unexpected checksum` | 下载的 macOS SDK 压缩包不是脚本固定的那个。什么也没有解开。 | 再运行一次构建：压缩包会重新获取。如果仍然不同，说明那个地址上的文件已经不是固定的那个（`components/upstream.dts` 列出了固定的版本）：请报告。 |
| `stage1: cannot fetch ... from ...`、`download failed: ...` | 第一次构建会获取固定提交的 Apple 开源代码和两个 SDK 压缩包。 | 需要联网一次。已经获取的内容不会再动，所以再运行一次即可。 |
| `stage1: mig did not build, see DIR/mig-build.log`、`stage1: tcsh did not build, see DIR/tcsh-build.log`、`build.sh: exporthdrs failed, see DIR/exporthdrs.log` | 某个步骤失败了，其输出在所指的文件中。 | 阅读该文件。报告时附上它的最后几行。 |
| `System image exceeds fastboot's 4 GiB - 1 download limit` | `darwin/tools/mkimage26.py`：fastboot 用八位十六进制数表示一次下载的大小。 | 用 `--prune` 构建镜像（[darwin26-boot.md](darwin26-boot.md)，Darwin 27，第 1 项）。 |
| `darwin/userland/inj26.sh` 报告 `inject.c: fatal error: 'ptrauth.h' file not found` | `xnu-clang` 运行了 Ubuntu 的 `/usr/bin/clang`（18），它没有 `<ptrauth.h>`：内核是在 `kernel/build.sh` 开始把所用的 clang 记录在 `$XNUDEPS/host/clang-dir` 之前构建的。 | 重新构建内核，或者像构建内核那样为这些脚本设置 `XNU_CLANG_DIR`。 |
| `darwin/userland/` 下的脚本报告 `'CoreFoundation/CoreFoundation.h' file not found` | SDK 不在 theos 的 `sdks/` 中。 | 与内核一样，设置 `DARWIN_SDK=DIR`。 |
| `pacstrip refused FILE: not an arm64e Mach-O` | 某个库被链接为普通 arm64；dyld 不会在 arm64e 进程中加载它。 | 不设置 `DARWIN_LD`，或让它指向 cctools 的 `ld64`（[building.zh.md](building.zh.md)，“Darwin 的库”）。你自己的文件（`EXTRA_BIN`）用 `-arch arm64e` 构建。 |
| `no ld64 at FILE ...: ours are linked by ld64.lld, as arm64` | 不是错误：没有 cctools 的 ld64，这些库按不需要它的方式构建。 | 什么也不用做；有 ld64 时，用 `DARWIN_LD` 指定它。 |
| `darwin/` 下的脚本因缺少某个 `$IOS/...` 文件而停止 | 它们需要仓库旁边一个解开的 IPSW（`darwin/tools/unpack.sh`：`rootfs/`、`cryptex/`、`BuildManifest.plist`、`var.skel`），它永远不会被发布。 | 先解开 IPSW（[darwin26-boot.md](darwin26-boot.md)）。`make check` 和内核构建不需要它。 |

## 启动时：内核的日志

内核的日志经由加载器传回。第一次启动用一个核心（`cpus=1`），不开启任何硬件功能（[porting.zh.md](porting.zh.md)，
第 4 步）。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| 加载器在手机上打印 `platform qemu-virt` | UEFI 报告的帧缓冲与任何板子的 `fb-base` 都不匹配，这样的机器被当作模拟器。或者加载器构建时没有这部手机的设备包。 | 把它的 `display W x H at ADDRESS` 行与 `loader { }` 中的 `fb-base` 对照。运行 `tools/device.py list`，然后再次运行 `arch/arm64/boot/build.sh`（[arch/arm64/boot/README.md](../arch/arm64/boot/README.md)）。 |
| 加载器打印 `no free range of 32 MB in the firmware's memory map: the kernel has nowhere to run`，或 `phys window ..., claim status 8000...` | 固件的内存布局中没有可以交给内核的空闲区域，或者固件拒绝了加载器选择的区域。内核得到最大的空闲区域，避开 payload，按 32 MB 的整块分配。 | `fastboot oem memmap` 打印加载器看到的内存布局。把你手机的各段区域放进 `workbench/loader_window_test.c` 的一个场景中，看看选中了什么、为什么；`PAYLOAD_BASE` 和 `PAYLOAD_MAX_SIZE`（`arch/arm64/boot/src/conventions.h`）说明 payload 被认为在哪里。 |
| `board: not one of the N this kernel knows (/chosen/darwin-board): no device of a phone is touched` | 加载器传入了别的名字或者没有传入，或者内核构建时没有这部手机的设备包。`hw.board.name` 为 `unknown`，没有开启任何功能，亮度使用 `soft` 后端。 | 查看内核构建的 `build.sh: boards:` 行，以及加载器的 `platform` 行。取入设备包后重新构建。 |
| `board: NAME (DESCRIPTION, SOC): no features listed` | 内核找到了它的那一行，`features` 为空（当 SoC 有不同于板子的名称时，会说出 SoC）。第一次启动就应当是这样。 | 逐个开启硬件（下一节）。 |
| `a core of the last kernel is still running: no kernel is started over it (restart the phone: ./bench fresh)` | 上一次运行留下了一个核心还在运行（其日志中有 `THE KERNEL LEFT CORE ... RUNNING`、内核卡住了，或者某个核心启动后一直没有到达）：它在下一个内核将要复制进去的窗口中执行。 | `./bench fresh`（或 `./bench reload`）。`scripts/phone-day.sh` 在每次运行之前都会这样做。 |
| `the kernel's time was N s, and 180 s later it has not come back: taken for hung` | 内核还在跳动，但返回加载器的过程卡住了（某个驱动的停止过程持有一个锁）。 | 报告日志：它的最后几行说明当时正在停止哪个驱动（`loader_return` 的顺序在 `arch/arm64/kernel/loader_return.c` 中）。 |
| `pac: the keys of this session's first run, again` | 在加载器的一次会话中第二次运行：核心保留着最先写入的密钥，所以同一会话中的每次运行得到的都相同。 | 什么也不用做。在同一会话中运行第二个内核，过去会因为缺少这一点而立即崩溃；在确认它能正常工作之前，每次运行之间重启（`./bench fresh`）仍然是稳妥的做法。 |
| 卡在第二个核心 | PSCI。 | 检查 SoC 文件 `platform { }` 中的 `psci` 和 `core-shift`（[porting.zh.md](porting.zh.md)，第 4 步）。 |
| `...: disabled: this board's board.dts lists no "FEATURE"` | 启动参数要求启动一个驱动，但板子没有列入它的功能，或者内核不认识这块板子。这是有意的：这些驱动会写引脚和 PMIC 寄存器。 | `tools/boards.py status NAME`。如果手机有同样的部件、同样的接线，就列入该功能。Renoir 只列入了它的触摸控制器（[migrating.md](migrating.md)，“What behaves differently”）。 |
| `touch: touchscreen=1, but this board's board.dts lists no touch controller ("touch-...")`（或 `touchscreen=-1`） | `features` 中没有任何触摸功能。 | 同样的部件、同样的接线：列入它。别的部件需要驱动（[porting.zh.md](porting.zh.md)，第 6 步）。 |
| `ddr: no RPMh vote on this board (its board.dts lists no "ddr-rpmh")`、`ddr: no RPMh vote: the SoC file has no rpmh { }` | 传入了 `ddr=`，但没有该功能，或者没有 RPMh 的地址。 | 在 SoC 文件中填写 `rpmh { }`，并列入 `ddr-rpmh`。`ddr=1` 只查看。 |
| `MiniIOMobileFramebuffer: panel scan: no readout counters on this board: frames written at once` | 板子没有列入 `display-scan`，或者其 SoC 文件的 `display { }` 中没有 `intf1`、没有 `clocks { }`，或者无法读取显示模块。画面按定时器写入，也能工作。 | 视频模式面板什么也不用做。命令模式面板：`display-scan` 和 `intf1`；之后会出现 `panel scan:` 行，周期接近 16.7 ms（[porting.zh.md](porting.zh.md)，第 5 步）。 |
| `ramfs: files have half of the kernel's shared data range: pages go to the private data range` | `/private/var`（ramfs，在 RAM 中）中的文件占用了内核共享数据区的一半以上，此后它的页面从私有数据区分配。共享区也是内核存放与其他域共享的数据的地方——其中包括 Mach 消息的数据——一个任由文件把它占满的内核，曾经看到 SpringBoard 和十几个守护进程在一秒内相继死亡（"Too many corpses being created"）。 | 什么也不用做：这是限制在起作用。之后如果出现 `ramfs: kmem_alloc refused a page`，说明两个区域都已经满到文件所能占用的程度，写入会以 `ENOSPC` 失败。 |
| `lsd`（或 `installd`、`pkd`、`fileproviderd`、`containermanagerd`）因内存限制被杀（jetsam 报告中有 `per-process limit`），从文件安装的应用无法启动 | 守护进程自己的限制来自 Apple 的 jetsam 属性，只有几 MB，而从零开始建立 LaunchServices 数据库需要更多。内核把这五个守护进程的限制提高到一个下限：日志中有 `memfloor: lsd[PID]: ... raised to 128 and 128 MB`。 | 如果没有这一行，说明内核早于这项功能，或者启动时用了 `memfloor=0`。如果有这一行而守护进程仍然被杀，试一个更高的下限：`memfloor=256`。 |
| 设置 `fbscale=2` 时 Darwin 27 停在启动转圈 | `fbscale=2` 不适用于 Darwin 27。 | 去掉它（[darwin26-boot.md](darwin26-boot.md)，Darwin 27，第 9 项）。 |
| 某个驱动的表现与重组之前不同 | 原来写在驱动中的常量变成了板级文件和 SoC 文件中的数据。 | 把 `sysctl hw.board` 以及该驱动最初的几行日志与板级文件对照：每个值都会打印出来，或者可以在那里读到（[building.zh.md](building.zh.md)）。 |

> “Hardware, one piece at a time”一节及之后的内容尚未翻译，请阅读英文原文
> [troubleshooting.md](troubleshooting.md#hardware-one-piece-at-a-time)。
