# 故障排查

> 英文原文：[troubleshooting.md](troubleshooting.md)，译自提交 657041a4。译文如与原文不一致，以原文为准。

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
检查，并在同样的行上停止。每个键都在 `pexpert/boards/_template/board.dts` 和
`pexpert/boards/_template/soc.dtsi` 中有说明。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `FILE: line N: ...` | 板级文件或 SoC 文件不符合格式要求（pexpert/boards/README.md，“The format”）：属性缺少 `;`，值既不是 `"..."` 也不是 `<...>`，标签或引用。 | 修正那一行的语法。在文件能够解析之前，文件的其余部分都不会被检查。 |
| `unknown key "KEY" (known: ...)`、`unknown section SECTION { } (known: ...)`，有相近的名称时，列表前面还有 `, perhaps "OTHER"` | 文件中有这个检出不认识的键或节：拼写错误，或者是为较新代码写的设备包。 | 与消息中的列表对照；`perhaps` 给出最接近的那个。新增键时，设备包和代码要一起修改（[pexpert/boards/README.md](../../pexpert/boards/README.md#adding-a-kind-of-data)）。 |
| `"KEY" is missing`、`KEY = VALUE: ... expected`、`KEY = VALUE: one of ...` | 缺少必需的键，或者值的类型不对。 | 模板说明了每个键接受什么。 |
| `name = 'X': the directory is pexpert/boards/NAME` | 板级文件中的 `name` 与其目录名不同。 | 让两者相同。名称由小写字母、数字和短横线组成。 |
| `name = 'NAME': the template, copied as it is` | 为新手机复制了 `pexpert/boards/_template/`。模板是参考，每个键都被注释掉了。 | `tools/boards.py new NAME --soc SOC --dts phone.dts` 会写出带有手机自己的值的板级文件（[porting.zh.md](../porting/porting.zh.md)，第 1 步）。 |
| `there is no soc.dtsi beside it`、`soc = 'SOC': its soc.dtsi is 'OTHER'` | 设备包没有 SoC 文件，或者板子指定的 SoC 与其 `soc.dtsi` 的不同。 | 复制一个使用该 SoC 的设备包的 `soc.dtsi`，或者根据 `pexpert/boards/_template/soc.dtsi` 写一个（[porting.zh.md](../porting/porting.zh.md)，第 1 步）；改正错误的那个名称。 |
| `feature "X" is not one the kernel knows (...)`，可能带有 `, perhaps "Y"` | `X` 不是 `bsd/dev/board/core/board.h` 中的某个 `DARWIN_HAS_*`：拼写错误，或者设备包需要较新的代码。 | 使用消息列表中的名称。 |
| `feature "X" needs SECTION { } in soc.dtsi`、`feature "X" needs SECTION { } in the board file`、`feature "wifi-wcn6750" needs dsp-memory and dsp-memory-size in wifi { } of the board file` | 板子不能列入其文件中没有地址的功能。`needs channels in spmi { } of ...`、`needs intf1 in display { } and clocks { } in ...` 和 `needs a command-mode panel (backlight { } says video)` 也是如此。 | 填写该节，或者把该功能从 `features` 中去掉。`tools/boards.py status NAME` 对每个功能都会给出同样的说明（`needs ...`，或 `on: STILL NEEDS ...`）。 |
| `type "dcs" needs "KEY"`、`backlight type "dcs" needs SECTION { } in soc.dtsi`、`backlight type "dcs" needs gcc-disp-ahb-cbcr, ... in clocks { } of soc.dtsi` | DCS 亮度需要面板的范围和模式、DSI 控制器的地址，以及三个设备树中都没有的时钟偏移。面板节点表明使用 DCS 时，`tools/boards.py new` 刚生成的板子就会这样。 | 在拿到它们之前，设置 `type = "soft"`，它在任何手机上都能工作（[porting.zh.md](../porting/porting.zh.md)，第 1 步）。 |
| `loader { } needs platform { } in soc.dtsi`、`loader { } needs io-base and io-size in platform { } of soc.dtsi`、`io-base must not be 0 (XNU then takes the machine for one without a SoC)` | 加载器对机器的描述来自 SoC 文件的 `platform { }`。 | 填写它。`io-base` 和 `io-size` 是覆盖 SoC 外设、不从 0 开始的一个窗口（[porting.zh.md](../porting/porting.zh.md)，第 1 步）。 |
| `more than one board with loader { } and no fb-base (...): the loader tells boards apart by it, and only the emulator goes without` | 某部手机的板级文件有 `loader { }` 节，但没有 `fb-base`。 | 在拿到地址之前，不要写 `loader { }`：构建并启动加载器，读它的 `display W x H at ADDRESS` 行，然后加上带 `fb-base` 的 `loader { }`（[porting.zh.md](../porting/porting.zh.md)，第 3 步）。 |
| `fb-base 0x... is also that of NAME` | 现有的两块板子给出了相同的帧缓冲地址，而加载器只靠它区分板子。 | 用你手机上的 `display W x H at ADDRESS` 核对这个值。 |
| `domain_cores adds up to N cores, platform { } has N`、`floor_mhz: one value for each of the N groups of cores (...)` | `cpufreq { }` 中的核心分组、`platform { }` 中的核心数以及板子的温度下限必须一致。 | 改正 `domain-cores`（每个调频分组的核心数）或 `floor-mhz`（每个分组一个下限）。 |
| `no board "NAME" (tools/boards.py list)`，可能带有 `, perhaps "OTHER"`，或说明那里实际有什么（`has a board.toml of before`、`is one directory too deep`、`is there, without a board.dts`） | 对一块设备包不在、或者不在查找位置的板子运行了 `status`、`doctor`、`show` 或 `compare`。 | `tools/device.py add NAME`，或者用 `--devices DIR` 或 `DARWIN_DEVICES` 指明它所在的目录。设备包是 `DIR/NAME/board.dts`。 |
| `--devices DIR: no such directory`、`note: DIR is one package, board.dts at its top` | `--devices` 和 `DARWIN_DEVICES` 指定的是存放设备包的目录，每个设备包一个子目录。手机自己的仓库（`tools/device.py init`）则把设备包放在顶层。 | 把这个仓库取进来：`tools/device.py add --from DIR`。 |
| `TOOL: note: NAME is left out, its files are not right yet (N problems, tools/boards.py check): ...` | 一个针对某部手机工作的工具（`tools/bench`、`tools/image.py`、`mkboot.py`、`tools/phone-ready.py`、`boot26.py`）发现另一个设备包没有通过检查，于是不带它继续。行尾是它的第一个问题。 | 对这部手机来说什么也不用做。修正那个设备包，或者把它拿掉（`tools/device.py remove NAME`）：构建仍然会在它那里停止。 |
| `TOOL: NAME: its files are not right yet (tools/boards.py check):`，后面是它的问题 | 工具被要求处理的那部手机没有通过检查。 | 修正列出的问题（第一节）。 |
| `note: ...: its files are not right yet (tools/boards.py check); taken as they are` | 对一个没有通过检查的设备包运行了 `compare` 或 `show`：照样比较和显示，先打印它的问题。 | 修正上面打印出的问题。 |
| `tools/boards.py new --dts FILE` 之后出现的 `note: ...`，例如 `note: [SECTION] not found in the tree` 或 `note: no panel node in the tree (it may be in the dtbo: dump that as well)` | 设备树中没有说明的内容。文件照样写出了。 | 手工填写这些值。有多个面板时传入 `--panel NODE`。运行中的 Android 的设备树已经应用了 overlay（[porting.zh.md](../porting/porting.zh.md)，“需要从手机上取得的东西”）。 |

## 设备包

`tools/device.py` 把手机的设备包从 `devices` 分支，或从 `--from SOURCE`（一个目录、一个分支或一个提交）取进
`pexpert/boards/`。更多内容：[pexpert/boards/README.md](../../pexpert/boards/README.zh.md)。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `... has no package "NAME" (it has: ...)` | 来源中没有包含 `board.dts` 的 `NAME` 目录。 | `tools/device.py available` 列出来源中有什么；`--from SOURCE` 指定另一个来源。 |
| `devices is neither a directory nor a branch or commit of this repository (packages are kept on the branch "devices": git fetch origin devices)` | 无法从 `origin` 获取该分支，本地克隆中也没有这个名字的分支。使用 `--from X` 时，这一行以 `X` 开头。 | `git fetch origin devices`，或者给 `--from` 一个包含该设备包的目录。 |
| `pexpert/boards/NAME is there and was not brought in by this tool: it may be work of yours. Move it away first (or tools/device.py remove NAME)` | 这个目录是由 `tools/boards.py new` 或手工创建的，`add` 从不替换这样的工作。 | 保留这些工作（`tools/device.py export NAME DIR`，或移走该目录），然后再次 add。 |
| `the package does not fit this checkout: ...` | 板子检查在设备包中发现了问题，打印在这一行上面：它有这个检出没有的键或功能，或者缺少这个检出需要的。设备包照样复制过来了。 | 更新检出，或者取另一个提交中的设备包（`--from COMMIT`）。在它适配之前，`tools/device.py remove NAME`：任何构建遇到没有通过检查的板子都会停止。 |
| `pexpert/boards/NAME is not right yet: not exported` | 板子检查在设备包中发现了问题，打印在这一行上面。发送出去的必须是校验过的内容。 | 修正它们（第一节），然后再次 export。 |
| `DIR is not a directory (a checkout of the devices branch: git worktree add DIR devices)` | `export` 复制到一个已经存在的 `devices` 分支检出中。 | `git worktree add ../darwin-devices devices`，然后 `tools/device.py export NAME ../darwin-devices`（[porting.zh.md](../porting/porting.zh.md)，第 8 步）。 |
| `URL: the repository cannot be cloned: ...` | `--from` 指定的仓库地址 git 无法克隆：地址、网络，或者是私有仓库而 git 没有可用的凭据。 | 手工运行 `git clone URL` 可以看到原因；用这台机器上的一个检出也可以（`--from DIR`）。 |
| `DIR is there and not empty: a repository is made in a new directory` | `tools/device.py init` 只在空的地方创建手机的仓库。 | 换一个目录，或者移走那里的东西。 |
| `git status` 中看不到 `pexpert/boards/NAME/` 的任何内容 | 在主分支的检出中，git 忽略设备包：它们保存在 `devices` 分支上。 | 如上所述，用 `export` 发送设备包。新的 SoC 文件是主分支中的普通文件（[CONTRIBUTING.md](../../.github/CONTRIBUTING.md)）。 |

## 内核源码（assemble、export、verify）

每一行以脚本名开头（`assemble.sh: ...`）。组装好的目录树是 Apple 的发布版本，复制进我们的文件并应用
`makedefs/patches/`；[makedefs/README.md](../../makedefs/README.md) 介绍了在其上工作的两种方式。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `DIR is not a tree made by assemble.sh`，或者构建时 `DIR is not a tree made by makedefs/assemble.sh (one of the old apply.sh, perhaps): move it away or set XNU_SRC` | 该目录不是带 `upstream` 标签的 git 仓库：是早先 `apply.sh` 生成的目录树，或者别的东西。 | 移走它，或者让 `XNU_SRC` 指向别处（[building.zh.md](../building/building.zh.md)、[migrating.md](../building/migrating.md)）。 |
| `DIR is of another release than makedefs/UPSTREAM names: make a new tree` | 目录树是根据 Apple 的另一个提交生成的，而不是 `makedefs/UPSTREAM` 现在固定的那个。 | 移走目录树。下一次 `makedefs/build.sh` 会生成新的。 |
| `... has TAG at COMMIT, not at COMMIT (makedefs/UPSTREAM): not using it` | 获取发布版本的那个仓库中，该标签指向的提交与固定的不同。没有留下目录树。 | 从 Apple 的仓库获取（不带 `--from`），或者给 `--from` 一个本机上含有固定提交的克隆。 |
| `DIR has work that is not in the repository yet (makedefs/export.sh DIR takes it over): left as it is` | 不是错误。目录树被编辑过，而仓库没有更新的内容；更新从不覆盖这样的工作。 | 继续构建。工作完成后运行 `makedefs/export.sh DIR`。 |
| `DIR has work that is not in the repository, and the repository has changed since the tree was made:`，后面是文件列表 | 两边都有修改，更新会覆盖目录树一侧的修改。 | `makedefs/export.sh DIR`，在仓库中处理两者（`git diff`）；或者用 `makedefs/assemble.sh --update --discard DIR` 丢弃目录树中的工作。 |
| `patches/NAME.patch does not apply to TAG` | 补丁序列中的某个补丁无法应用到带 overlay 和其前面补丁的发布版本上，例如手工编辑之后。 | 从 git 恢复该补丁。对 Apple 文件的修改在目录树中进行然后导出，绝不直接改补丁（[CONTRIBUTING.md](../../.github/CONTRIBUTING.md)）。 |
| `changed files of Apple's that no line of makedefs/patches/series claims:`，后面是文件列表 | 导出时发现了不属于任何主题的文件修改。什么也没有写入。 | 在 `makedefs/patches/series` 中把每个文件加到它所属的主题下，然后再次导出。 |
| `FILE is not what an export of the assembled tree gives (above)`、`makedefs/patches/NAME is not what an export of the assembled tree gives (above): assemble, then export` | `makedefs/verify.sh`：某个补丁被手工编辑成工具不会写出的样子，或者某个文件放错了位置。差异打印在这一行上面。 | 组装一个目录树，对它运行 `makedefs/export.sh`，并提交得到的结果。 |
| `DIR has work that is not in the repository: export it first (makedefs/export.sh DIR)` | `makedefs/import-patch.sh` 不会向带有未导出工作的目录树应用补丁。 | 导出或丢弃那些工作，然后再次导入。 |
| `NAME.patch does not apply to the tree as the repository has it (nothing was exported)` | 补丁是针对其他源码写的。目录树停留在它前面的补丁应用后的状态。 | 用 `git -C DIR status` 查看，修正补丁，再次导入（[migrating.md](../building/migrating.md)）。 |
| `FILE is a file neither of the repository nor of the tree` | `makedefs/syntax-check.sh` 接受仓库中或目录树中的路径。 | 用 `bsd/dev/board/power/thermal.c` 或 `bsd/dev/board/thermal.c`。 |
| `FILE compiles here: take it off makedefs/syntax-check.skip` | 只能由真正构建检查的文件列表中，有一个文件其实可以编译。检查失败，是为了让列表如实反映情况。 | 从 `makedefs/syntax-check.skip` 中删去它那一行。 |
| `N of N files failed (above)` | 每个文件最初的几个错误在这一行上面。`ok:` 行中的 `N C++ files not checked (no --driverkit)` 不是失败。 | 修正错误。只有包含了唯独真正构建才有的东西的文件，才应当放进跳过列表。`--driverkit DIR` 也会检查 C++ 文件。 |

## 构建

每种构建需要什么，见 [building.zh.md](../building/building.zh.md)。内核（使用 LLVM 20 的工具，SDK 在 theos 之外）以及
Darwin 27 的库和小镜像，都是根据这个布局（arch/、bsd/miscfs/、userland/components/）构建过的。如果内核构建失败，先看
`makedefs/build.sh` 的第 1、2 步，以及 `makedefs/syntax-check.sh` 无法检查的那十个文件（[building.zh.md](../building/building.zh.md)，
“验证过什么，在哪里验证”）。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| 构建在类似 `pexpert/boards/NAME/board.dts: ...` 的行之后停止 | 每次构建都用 `tools/boards.py gen` 生成板子的表，而它不接受任何没有通过检查的板子。 | 见第一节。或者把设备包拿掉：`tools/device.py remove NAME`。 |
| `build.sh: boards: ...: 1 boards (qemu-virt); ...` | 构建内核时没有任何手机的设备包。它只会认识模拟器的板子：在手机上找不到自己的那一行，不会启动任何手机驱动。 | `tools/device.py add NAME`，或者设置 `DARWIN_DEVICES`，然后重新构建。`boot/loader/build.sh` 也是如此。 |
| `build.sh: no iPhoneOS16.5.sdk at DIR (theos' sdks/, or DARWIN_SDK=DIR)` | 内核构建使用该 SDK 的头文件，但在它查找的位置没有。 | 在 `~/theos` 中安装带该 SDK 的 theos（或设置 `THEOS`），或者让 `DARWIN_SDK` 指向该 SDK 目录的一份副本（[building.zh.md](../building/building.zh.md)）。 |
| `build.sh: no Mach-O linker: theos' toolchain in DIR, or LLVM's (ld64.lld) in XNU_CLANG_DIR` | 既没有找到 theos 的 cctools，也没有找到 LLVM 的 Mach-O 链接器。 | 二者有其一即可：带 Linux 工具链的 theos，或者带 `ld64.lld` 的 LLVM 19 或更新版本，并让 `XNU_CLANG_DIR` 指向它的 `bin`（[building.zh.md](../building/building.zh.md)）。两者都有时，用 `TOOLCHAIN=cctools` 或 `TOOLCHAIN=llvm` 选择。 |
| `kern/bits.h: ... use of undeclared identifier '__builtin_clzg'`（或 `__builtin_ctzg`） | 编译内核所用的 clang 比 19 旧。 | 在系统的 clang 旁边装一个较新的，并让 `XNU_CLANG_DIR` 指向它（Ubuntu 24.04：`clang-20`，`/usr/lib/llvm-20/bin`）。 |
| `build.sh: GNU awk (gawk) is needed: ...`，或者成百次的 `init_sysent.c: error: expected expression` | 系统调用表用 awk 生成，只有 GNU awk 能正确写出它。 | 安装 `gawk`。在加入这项检查之前的构建，用系统的 awk 生成了这张表：从目录树中删除 `BUILD/obj/*/bsd/*/init_sysent.c`，然后重新构建。 |
| `stage1: not installed: ...` | 依赖步骤需要的程序不在这台机器上。 | 安装 [building.zh.md](../building/building.zh.md) 为内核列出的软件包。 |
| `stage1: ... is not the archive this was written with (its SHA-256 differs): not unpacked`、`build.sh: ...: unexpected checksum` | 下载的 macOS SDK 压缩包不是脚本固定的那个。什么也没有解开。 | 再运行一次构建：压缩包会重新获取。如果仍然不同，说明那个地址上的文件已经不是固定的那个（`userland/components/upstream.dts` 列出了固定的版本）：请报告。 |
| `stage1: cannot fetch ... from ...`、`download failed: ...` | 第一次构建会获取固定提交的 Apple 开源代码和两个 SDK 压缩包。 | 需要联网一次。已经获取的内容不会再动，所以再运行一次即可。 |
| `stage1: mig did not build, see DIR/mig-build.log`、`stage1: tcsh did not build, see DIR/tcsh-build.log`、`build.sh: exporthdrs failed, see DIR/exporthdrs.log` | 某个步骤失败了，其输出在所指的文件中。 | 阅读该文件。报告时附上它的最后几行。 |
| `System image exceeds fastboot's 4 GiB - 1 download limit` | `userland/darwin/tools/mkimage26.py`：fastboot 用八位十六进制数表示一次下载的大小。 | 用 `--prune` 构建镜像（[darwin26-boot.md](../boot/darwin26-boot.md)，Darwin 27，第 1 项）。 |
| `userland/darwin/userland/inj26.sh` 报告 `inject.c: fatal error: 'ptrauth.h' file not found` | `xnu-clang` 运行了 Ubuntu 的 `/usr/bin/clang`（18），它没有 `<ptrauth.h>`：内核是在 `makedefs/build.sh` 开始把所用的 clang 记录在 `$XNUDEPS/host/clang-dir` 之前构建的。 | 重新构建内核，或者像构建内核那样为这些脚本设置 `XNU_CLANG_DIR`。 |
| `userland/darwin/userland/` 下的脚本报告 `'CoreFoundation/CoreFoundation.h' file not found` | SDK 不在 theos 的 `sdks/` 中。 | 与内核一样，设置 `DARWIN_SDK=DIR`。 |
| `pacstrip refused FILE: not an arm64e Mach-O` | 某个库被链接为普通 arm64；dyld 不会在 arm64e 进程中加载它。 | 不设置 `DARWIN_LD`，或让它指向 cctools 的 `ld64`（[building.zh.md](../building/building.zh.md)，“Darwin 的库”）。你自己的文件（`EXTRA_BIN`）用 `-arch arm64e` 构建。 |
| `no ld64 at FILE ...: ours are linked by ld64.lld, as arm64` | 不是错误：没有 cctools 的 ld64，这些库按不需要它的方式构建。 | 什么也不用做；有 ld64 时，用 `DARWIN_LD` 指定它。 |
| `userland/darwin/` 下的脚本因缺少某个 `$IOS/...` 文件而停止 | 它们需要仓库旁边一个解开的 IPSW（`userland/darwin/tools/unpack.sh`：`rootfs/`、`cryptex/`、`BuildManifest.plist`、`var.skel`），它永远不会被发布。 | 先解开 IPSW（[darwin26-boot.md](../boot/darwin26-boot.md)）。`make check` 和内核构建不需要它。 |

## 启动时：内核的日志

内核的日志经由加载器传回。第一次启动用一个核心（`cpus=1`），不开启任何硬件功能（[porting.zh.md](../porting/porting.zh.md)，
第 4 步）。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| 加载器在手机上打印 `platform qemu-virt` | UEFI 报告的帧缓冲与任何板子的 `fb-base` 都不匹配，这样的机器被当作模拟器。或者加载器构建时没有这部手机的设备包。 | 把它的 `display W x H at ADDRESS` 行与 `loader { }` 中的 `fb-base` 对照。运行 `tools/device.py list`，然后再次运行 `boot/loader/build.sh`（[boot/loader/README.md](../../boot/loader/README.md)）。 |
| 加载器打印 `no free range of 32 MB in the firmware's memory map: the kernel has nowhere to run`，或 `phys window ..., claim status 8000...` | 固件的内存布局中没有可以交给内核的空闲区域，或者固件拒绝了加载器选择的区域。内核得到最大的空闲区域，避开 payload，按 32 MB 的整块分配。 | `fastboot oem memmap` 打印加载器看到的内存布局。把你手机的各段区域放进 `tests/loader_window_test.c` 的一个场景中，看看选中了什么、为什么；`PAYLOAD_BASE` 和 `PAYLOAD_MAX_SIZE`（`boot/loader/src/conventions.h`）说明 payload 被认为在哪里。 |
| `board: not one of the N this kernel knows (/chosen/darwin-board): no device of a phone is touched` | 加载器传入了别的名字或者没有传入，或者内核构建时没有这部手机的设备包。`hw.board.name` 为 `unknown`，没有开启任何功能，亮度使用 `soft` 后端。 | 查看内核构建的 `build.sh: boards:` 行，以及加载器的 `platform` 行。取入设备包后重新构建。 |
| `board: NAME (DESCRIPTION, SOC): no features listed` | 内核找到了它的那一行，`features` 为空（当 SoC 有不同于板子的名称时，会说出 SoC）。第一次启动就应当是这样。 | 逐个开启硬件（下一节）。 |
| `a core of the last kernel is still running: no kernel is started over it (restart the phone: tools/bench fresh)` | 上一次运行留下了一个核心还在运行（其日志中有 `THE KERNEL LEFT CORE ... RUNNING`、内核卡住了，或者某个核心启动后一直没有到达）：它在下一个内核将要复制进去的窗口中执行。 | `tools/bench fresh`（或 `tools/bench reload`）。`tools/phone-day.sh` 在每次运行之前都会这样做。 |
| `the kernel's time was N s, and 180 s later it has not come back: taken for hung` | 内核还在跳动，但返回加载器的过程卡住了（某个驱动的停止过程持有一个锁）。 | 报告日志：它的最后几行说明当时正在停止哪个驱动（`loader_return` 的顺序在 `osfmk/arm64/loader_return.c` 中）。 |
| `pac: the keys of this session's first run, again` | 在加载器的一次会话中第二次运行：核心保留着最先写入的密钥，所以同一会话中的每次运行得到的都相同。 | 什么也不用做。在同一会话中运行第二个内核，过去会因为缺少这一点而立即崩溃；在确认它能正常工作之前，每次运行之间重启（`tools/bench fresh`）仍然是稳妥的做法。 |
| 卡在第二个核心 | PSCI。 | 检查 SoC 文件 `platform { }` 中的 `psci` 和 `core-shift`（[porting.zh.md](../porting/porting.zh.md)，第 4 步）。 |
| `...: disabled: this board's board.dts lists no "FEATURE"` | 启动参数要求启动一个驱动，但板子没有列入它的功能，或者内核不认识这块板子。这是有意的：这些驱动会写引脚和 PMIC 寄存器。 | `tools/boards.py status NAME`。如果手机有同样的部件、同样的接线，就列入该功能。Renoir 只列入了它的触摸控制器（[migrating.md](../building/migrating.md)，“What behaves differently”）。 |
| `touch: touchscreen=1, but this board's board.dts lists no touch controller ("touch-...")`（或 `touchscreen=-1`） | `features` 中没有任何触摸功能。 | 同样的部件、同样的接线：列入它。别的部件需要驱动（[porting.zh.md](../porting/porting.zh.md)，第 6 步）。 |
| `ddr: no RPMh vote on this board (its board.dts lists no "ddr-rpmh")`、`ddr: no RPMh vote: the SoC file has no rpmh { }` | 传入了 `ddr=`，但没有该功能，或者没有 RPMh 的地址。 | 在 SoC 文件中填写 `rpmh { }`，并列入 `ddr-rpmh`。`ddr=1` 只查看。 |
| `MiniIOMobileFramebuffer: panel scan: no readout counters on this board: frames written at once` | 板子没有列入 `display-scan`，或者其 SoC 文件的 `display { }` 中没有 `intf1`、没有 `clocks { }`，或者无法读取显示模块。画面按定时器写入，也能工作。 | 视频模式面板什么也不用做。命令模式面板：`display-scan` 和 `intf1`；之后会出现 `panel scan:` 行，周期接近 16.7 ms（[porting.zh.md](../porting/porting.zh.md)，第 5 步）。 |
| `ramfs: files have half of the kernel's shared data range: pages go to the private data range` | `/private/var`（ramfs，在 RAM 中）中的文件占用了内核共享数据区的一半以上，此后它的页面从私有数据区分配。共享区也是内核存放与其他域共享的数据的地方——其中包括 Mach 消息的数据——一个任由文件把它占满的内核，曾经看到 SpringBoard 和十几个守护进程在一秒内相继死亡（"Too many corpses being created"）。 | 什么也不用做：这是限制在起作用。之后如果出现 `ramfs: kmem_alloc refused a page`，说明两个区域都已经满到文件所能占用的程度，写入会以 `ENOSPC` 失败。 |
| `lsd`（或 `installd`、`pkd`、`fileproviderd`、`containermanagerd`）因内存限制被杀（jetsam 报告中有 `per-process limit`），从文件安装的应用无法启动 | 守护进程自己的限制来自 Apple 的 jetsam 属性，只有几 MB，而从零开始建立 LaunchServices 数据库需要更多。内核把这五个守护进程的限制提高到一个下限：日志中有 `memfloor: lsd[PID]: ... raised to 128 and 128 MB`。 | 如果没有这一行，说明内核早于这项功能，或者启动时用了 `memfloor=0`。如果有这一行而守护进程仍然被杀，试一个更高的下限：`memfloor=256`。 |
| 设置 `fbscale=2` 时 Darwin 27 停在启动转圈 | `fbscale=2` 不适用于 Darwin 27。 | 去掉它（[darwin26-boot.md](../boot/darwin26-boot.md)，Darwin 27，第 9 项）。 |
| 某个驱动的表现与重组之前不同 | 原来写在驱动中的常量变成了板级文件和 SoC 文件中的数据。 | 把 `sysctl hw.board` 以及该驱动最初的几行日志与板级文件对照：每个值都会打印出来，或者可以在那里读到（[building.zh.md](../building/building.zh.md)）。 |

## 逐个开启硬件

只有在列入了驱动的功能、并传入了它的启动参数时，驱动才会启动。大多数驱动都有一个只读取并记录日志的级别：先用它
（`backlight=1`、`thermal=1`；按键驱动永远只读取）。尝试的顺序见 [porting.zh.md](../porting/porting.zh.md) 第 5 步；所有驱动
见 [drivers.md](../drivers/drivers.md)，所有参数见 [boot-args.md](../boot/boot-args.md)。显示画面不需要 GPU：没有它，Darwin 用软件
绘制。

### 亮度（[backlight.md](../drivers/backlight.md)）

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| 面板不跟随滑块变化；日志中有 `backend dcs (backlight=1: looking only)` | 级别 1 读取 DSI 控制器并记录日志。它什么也不写。 | `backlight=2`。 |
| `backlight: board unknown, backend soft ...`，或者画面变暗而面板的背光不变 | 内核不认识这块板子，或者 `backlight { }` 写的是 `soft`：显示驱动把每个像素调暗。 | 不认识的板子，见上面的 `board: not one of ...`。对于接受 DCS 亮度的面板，填写 `backlight { }`，以及 SoC 文件的 `clocks { }` 和 `display { }`。 |
| `backlight: NAME: no complete DCS profile (DSI 0x..., N to N, N bytes): nothing done` | 后端是 `dcs`（板子指定的，或 `bl_backend=dcs`），但 DSI 控制器的地址、某个时钟控制器的地址、范围或字节数缺失或不可能成立。 | 填写这三节。`bl_dsi=`、`bl_min=`、`bl_max=` 和 `bl_bytes=` 可以在写进文件之前试验数值。 |
| `backlight: dcs: the display block is off or its registers have no clock: nothing done` | 在 SoC 文件给出的偏移处，GCC 中显示模块的总线时钟没有打开，MDSS 电源域读出为关闭，或者 MDSS 总线时钟没有打开。 | 用该 SoC 的 Linux `gcc-*.c` 和 `dispcc-*.c` 核对 `clocks { }` 中的 `gcc-disp-ahb-cbcr`、`dispcc-mdss-gdscr` 和 `dispcc-mdss-ahb-cbcr`。 |
| `backlight: dcs: not a DSI controller of 2.2 or later (no command FIFO): nothing done` | 在该地址读到的不是这样的控制器。前一行显示读到的版本。 | 检查 `display { }` 中的 `dsi0`（设备树的 `mdss_dsi0`，"dsi_ctrl"）。`bl_dsi=0x...` 可以试另一个地址。 |
| `backlight: dcs: the controller is off (the firmware did not leave the panel lit through it): nothing done` | 面板不是通过该地址上的控制器点亮的（前一行中为 `OFF`）。 | 同上：使用面板所接的那个控制器的地址。 |
| `backlight: dcs: the controller runs a video-mode panel, the profile says command mode: going by the controller`（或者反过来） | `backlight { }` 中的 `panel-mode` 与控制器实际运行的不同。驱动按控制器的模式继续。 | 改正 `panel-mode`。 |
| `backlight: dcs: brightness N NOT SENT in 20 ms (int ..., status ...): no more commands this run` | 控制器没有报告命令完成：控制器或模式不对。本次运行中不再使用 DCS。 | 检查 `dsi0` 和 `panel-mode`。回到 `backlight=1`，读 `backlight: dcs: DSI controller at ...` 这一行。 |

### 温度（[thermal.md](../drivers/thermal.md)）

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `thermal: this board's file has no thermal { } (pexpert/boards/NAME/board.dts): nothing read` | 板级文件没有 `thermal { }` 节，或者内核不认识这块板子。 | 加上带 `floor-mhz` 的 `thermal { }`，每个核心分组一个值。SoC 文件需要先有 `thermal { }` 和 `cpufreq { }`。 |
| `thermal: this board's SoC file has no [cpufreq]: looking only` | `thermal=2` 没有可以限制的调频模块，于是按 `thermal=1` 继续。 | 在 SoC 文件中加上 `cpufreq { }`。 |
| `thermal: th_clear < th_trip < th_critical does not hold (N, N, N): the defaults` | 几个 `th_*` 启动参数互相矛盾。改用 62.0、70.0 和 95.0 °C。 | 以 0.1 度为单位传入，且 clear 小于 trip 小于 critical。 |
| `thermal: hottest sensor -273.0 C` | 没有任何传感器有读数：没有有效的，或者全部在 −40 到 150 °C 之外而被忽略。此时限制器不做任何限制。 | 检查 SoC 文件 `thermal { }` 中的 `tsens`（设备树的 `tsens_tm_physical`），并与 Android 的读数对照。 |
| `thermal=2`，手机很烫，却没有 `held back N of N` 行 | 限制器从不把某个分组提高到启动时所找到的行之上。没有 `cpufreq=1` 时，各分组停在 300 MHz，它也从不写入。 | 同时传入 `cpufreq=1`。在负载下（`cpuload=1000`），这一行应当在 70 °C 左右出现。 |

### CPU 频率

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `cpufreq: disabled: this board's board.dts lists no "cpufreq-epss"` | 传入了 `cpufreq=1`，但板子没有列入该功能。 | 在 SoC 文件中写 `cpufreq { }`，然后在 `features` 中加入 `cpufreq-epss`。 |
| `cpufreq: group N (...): the hardware is not in charge of its clock: left alone` | 该分组的模块读出其使能位为 0：固件自己管理这个分组的时钟，或者 `cpufreq { }` 指的不是这个模块（`epss`、`domains` 错误，或 `block` 写成了另一种布局）。 | 用设备树中的 `qcom,cpufreq-hw` 或 `-epss` 节点核对 `cpufreq { }`（[chipsets.zh.md](../porting/chipsets.zh.md)）；`tools/boards.py new --dts` 会写出它。 |
| 一切都很慢 | 没有 `cpufreq=1` 时，所有核心都运行在 300 MHz。 | `cpufreq=1`。日志中每个分组都有 `cpufreq: group N ...: row N -> N of the frequency table, N MHz` 时，说明成功了。 |
| 使用 `cpufreq=1` 时手机发烫 | 它让每个核心分组都运行在最高一行，没有任何限制。 | `thermal=2`（[thermal.md](../drivers/thermal.md)）。 |

### 按键

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `buttons: disabled: no spmi { } in the SoC file or no buttons { } in the board file` | 列入了该功能，但仲裁器的地址或某个按键的外设缺失。 | 填写这两节。 |
| `buttons: this driver knows versions 5, 7 and 8 of the arbiter only: no buttons` | 前一行中读到的版本低于 5；或者是版本 8 而 `spmi { }` 中没有 `channel-map`；或者是版本 7 而总线没有通道（数量在同一行中）或 `bus` 不是 0 或 1；或者是版本 5 或 8 却写了只有版本 7 仲裁器才有的 `bus = <1>`。 | 检查 `spmi { }` 中的 `core`，版本 7 的 `bus`（节点的 `qcom,bus-id`），以及版本 8 的 `channel-map`（[chipsets.zh.md](../porting/chipsets.zh.md)）。版本 2 和 3 需要修改 `bsd/dev/board/soc/spmi.h`。 |
| `buttons: no channel of the arbiter is NAME (slave N, peripheral 0x...)` | 仲裁器的表中没有该外设的通道。 | 检查 `buttons { }` 中的 `pon` 和 `volume-up`：SPMI 从设备号乘以 256，加上外设寄存器地址的高字节（`0x18d`：从设备 1，寄存器 `0x8d00`）。 |
| `buttons: ... a power-on block of subtype 0x..., which has no keys this driver reads: left alone` | `buttons { }` 中的 `pon` 是一个没有按键的开机模块：次要 PMIC 的，或者 PMK8350 中不属于操作系统的那一半（子类型 8）。 | `pon` 应当是主 PMIC 的模块（子类型 1 或 4），或者 PMK8350 的 `pon_hlos`（子类型 9）（[chipsets.zh.md](../porting/chipsets.zh.md)）。 |
| `buttons: ... which is not what this driver knows (type 0x..., subtype 0x... to 0x...): left alone` | 该地址上的外设不是开机模块，或者不是 GPIO。前一行显示它报告的类型。 | 同样是这两个值。 |
| `buttons: NAME: no answer from the arbiter`、`... the arbiter refuses`、`... the transfer failed (nobody at that address?)`、`... the transfer was dropped` | SPMI 总线上的一次读取失败了；文字是仲裁器状态所表示的内容。 | 读取经由 `spmi { }` 的 `observer`，对 `ee` 指定的系统，到 `buttons { }` 的外设：检查这三者。 |
| `buttons: volume up's pin is not an enabled input with a pull-up. ...: volume up is left alone` | 把它设为这样需要写 PMIC，而这个驱动不写。前一行显示该引脚的模式、上下拉以及是否使能。 | 检查 `buttons { }` 中的 `volume-up` 是否就是该按键的 GPIO。 |
| `buttons: a key reads as held before anything was watched: .... It is not reported until it has been seen released` | 驱动启动时，有一个按键读出为按下状态。 | 松开它。随后会出现 `buttons: NAME is released now: believed from here on`。 |
| `buttons: nothing that can be read: no buttons`、`buttons: more than half of N reads have failed: giving up` | 两个外设都没有通过上面的检查，或者总线不再响应。 | 前面的几行说明哪项检查失败了。 |

### SoC 引脚上的部件

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `touch: disabled: ...`、`fts: disabled: ...`、`speaker: disabled: ...`、`camera: disabled: the SoC file does not say where the pins, the clock controller, RPMh, the SMMU and the camera subsystem's blocks are (pins { }, clocks { }, rpmh { }, smmu { }, camera { })`、`haptic: disabled: the SoC file does not say where the pins are (pins { })`、`mic: disabled: the SoC file does not say where the pins and the audio subsystem's blocks are (pins { }, lpass { })`、`adsp: disabled: the SoC file does not say where RPMh and the way to the other processors are (rpmh { }, ipc { }): ...`、`sound: disabled: the SoC file does not say where the pins and the SMMU are (pins { }, smmu { })`、`wifi: disabled: the SoC file does not say where ... are (rpmh { }, pins { }, spmi { }, ipc { }, smmu { }), or the board file where the Wi-Fi DSP's memory is (wifi { } dsp_memory): ...` | 列入了驱动的功能，但 SoC 文件缺少驱动获取地址所需的某一节。`tools/boards.py check` 会拒绝这样的板子，所以这是一个由不同于检查过的文件构建出的内核。 | 填写该节（`pexpert/boards/_template/soc.dtsi` 说明每个值在设备树中的位置），然后重新构建。 |

### 写入存储

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `ufs: darwin: no write will be served: this board's file does not say which partition that is (storage { })`、`ufs: nothing takes writes: this board's file does not say which partition is the port's own (storage { })` | 在没有 `storage { }` 的板子上使用了 `ufs_write=1`。按设计，什么也不写。 | 创建分区，然后描述它：`pexpert/boards/_template/board.dts` 说明每个值对应分区表中的哪一项。 |
| `ufs: darwin: no write will be served: its unique GUID is not the one it had`（或者它的类型 GUID、起止位置、块、逻辑单元、只读） | 有一个名为 `darwin` 的分区，但它 GPT 条目中的某个字段与 `storage { }` 所写的不同。加载器拒绝整次运行的所有写入。 | 把 `storage { }` 与手机的分区表对照。重新创建的分区会有新的唯一 GUID。 |
| `ufs: the loader offers no partition to write into (...)` | 要求内核写入，但加载器没有提供该分区，或者提供的起始块与这个内核的板级文件所写的不同。 | `ufs_write=1` 也要放在加载器的命令行上；用同一个设备包构建加载器和内核。 |

### 读取存储和内存盘

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `ufs: the loader's page at ADDR is not used: REASON` | 内核通过这一页向加载器请求存储的块，而页中的内容无法构成任何请求：缓冲区不是整块，块大小不是 2 的幂，分区大小溢出。不会创建设备。 | 加载器和内核不是同一次构建的，或者加载器的页被覆盖了：从同一个检出构建两者。 |
| `ufs: native: the whitelist is WRONG, ...` | 内核自己的 UFS 驱动在发出第一条命令之前，先用虚构的命令测试它的命令检查，结果检查放过了一条不该放过的命令，或者拒绝了一条应当放过的命令。不使用该驱动；读取经由加载器进行。 | 内核是用修改过的 `bsd/dev/board/storage/ufshc.c` 构建的：`tests/ufs_whitelist_test.c`（`make check` 的一部分）会显示问题所在。 |
| `sparse: N of those have an entry that points past the image's blocks: the image is damaged` | 稀疏镜像的表中引用了镜像中没有的块；读出来是零。 | 用 `mksparse.py` 重新生成镜像。 |
| `darwin_image: /DIR/NAME: a path longer than 95 bytes is not looked up` | 某个驱动请求固件文件时用的路径太长，无法查找。 | 在板级文件中用更短的名称或目录（`adsp { } firmware`、`gpu { } firmware`）。 |

### 触摸

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `touch: disabled: the board file does not say how the controller is wired (touch { }, with analog_enable and vendor_pins)`、`fts: disabled: ... (touch { }, with analog_supply)` | 列入了该功能，但没有 `touch { }`，或缺少该控制器驱动所用的键；`tools/boards.py check` 会拒绝这样的板子。 | 填写 `touch { }`：`pexpert/boards/_template/board.dts` 说明每个值从哪里来。 |
| `goodix: as found (touchscreen=-1: looking only): votes ..., clocks ...; pins ...`、`fts: as found (touchscreen=-1: looking only): ...` | `phone_look` 对触摸屏使用的级别：从时钟控制器和引脚控制器读出固件留下的状态；控制器本身既不上电，也不与之通信。 | 把引脚配置（`cfg`）与 Android 的对照（`/sys/kernel/debug/gpio`，或设备树中触摸节点的 `pinctrl`）：Android 启动触摸屏之后，功能和驱动强度应当相同。`touchscreen=1` 启动它。 |
| `focaltech: no firmware (none from the phone, focaltech_fw.h is empty): the chip is not started` | 面板是 FocalTech FT3680 变体（其 strap 表明如此），它自己不保存固件：由驱动发送，而这个内核构建时没有带固件。 | `tools/mk-focaltech-fw.py` 根据手机自己的固件文件生成 `focaltech_fw.h`；然后重新构建。 |
| `goodix: clocks stay off: ...`、`fts: clocks stay off: ...` | 投票之后，串行引擎的时钟没有启动。 | `touch { }` 的 `clocks`、`vote-register` 和 `votes` 是你 SoC 的时钟驱动（`gcc-SOC.c`）中该引擎及其 wrapper 的值：三个 `halt_reg`、`enable_reg` 以及五个 `enable_mask` 位。另一个 wrapper 的引擎有不同的位。`tools/qupclocks.py gcc-SOC.c WRAPPER ENGINE` 会打印这三行。 |
| `goodix: RPMh: no regulator "NAME"`、`fts: no RPMh regulator NAME` | 命令数据库中没有这个名称的稳压器。 | `io-supply` 和 `analog-supply` 是 RPMh 中的名称：第三个 PMIC 的 L2 稳压器是 `ldoc2`。`ddr=1` 和 `speaker_probe=1` 会打印数据库中有的名称。 |
| `fts: no application ID 0x5652 ...`、`goodix: ... no answer` | 控制器在总线上没有响应。 | 时钟已经运行时，问题在引脚：把 `bus-pins`、`reset` 和 `interrupt` 与设备树中总线和控制器的节点对照。两个驱动都还会在同样的引脚上手工尝试总线，并说明哪个数据引脚有响应。 |
| `touch: no controller so far; trying ...`、`touch: no touch controller this kernel knows answers` | 板子列出的驱动没有找到控制器；`touch { }` 有其接线的其他 SPI 驱动各尝试一次。第二行表示没有一个应答。 | 只有第一行且触摸可用：改为列出应答的那个功能，启动会快一点。出现第二行：检查引脚和时钟（见上一行），或者这里没有该厂商的驱动。 |
| `touch: Novatek: no firmware for it among the files the loader read from the phone`、`... could both be meant` | Novatek 自己不保存固件，每次启动都从手机的 vendor 分区取得并发送。没有名称合适的文件，或者有两个内容不同的文件（每个面板厂商一个）。 | 查看加载器列出的文件；`touch_fw=NAME` 指定发送哪一个。面板厂商见 Android 的 `/proc/cmdline`（`msm_drm.dsi_display0=`）。 |
| `touch: Synaptics: a chip without flash that waits for its firmware, which this driver does not send` | 控制器存在，但它需要由系统发送固件。 | 尚不支持；提交 issue 时请附上这行日志。 |
| `ft5x06: disabled: the board file does not say how the controller is wired (touch-i2c { })`、`... names a supply, and the SoC file does not say where RPMh is` | 列入了 `touch-ft5x06` 但没有它的节，或者该节指定了一个稳压器，而 SoC 文件没有 `rpmh { }`。 | 填写 `touch-i2c { }`（`pexpert/boards/_template/board.dts`）；`tools/boards.py check` 在构建之前就会给出同样的提示。 |
| `ft5x06: nobody answers at 0x38: a chip that is not there, not powered or held in reset` | 该地址没有应答。在 `touchscreen=-1` 时什么都不上电：固件关闭的芯片不会响应，前一行会说明它的复位是否被拉住。 | 试试 `touchscreen=1`，它会给芯片上电并复位。然后：把 `sda`、`scl` 和 `address` 与设备树对照，以及供电：如果没有别人保持稳压器开启，就写出它们的名称（`io-supply`、`analog-supply`）。 |
| `ft5x06: the chip at 0x38 reads identity 0xff (or 0x00): one that runs no firmware` | 芯片有应答，但没有内容：它处于 boot ROM 中。不带闪存的型号（FT8006、FT8716、FT8719 等）每次上电都由 Android 的驱动下发固件。 | 这里无能为力：该驱动不上传固件。 |
| `ft5x06: ... answers identity 0x..., NOT ONE THIS DRIVER HAS A NAME FOR` | 驱动不认识这款芯片的名称；照样按该系列读取，不向它写入任何东西。 | 如果触摸结果正确，请告诉我们这个 identity；如果随后出现 `ft5x06: a report that cannot be one`，说明它不属于这个系列。 |
| `ft5x06: a report that cannot be one: status ..., N slots, ...` | 手指数多于 `contacts`，同一根手指出现两次，或者位置超出 `coordinates`。 | 把 `touch-i2c { }` 的 `contacts` 和 `coordinates` 与设备树对照（`focaltech,max-touch-number`、`focaltech,display-coords`）；`ft5x06_trace=1` 显示芯片给出的内容。 |
| `ft5x06: the I2C bus is not at rest (gpioN reads 0, ...)` | 在驱动接触总线之前，总线上有一根线为低：供电关闭时没有上拉，或者有别的设备拉住了它。 | 检查 I/O 供电（`io-supply`），以及 `sda` 和 `scl` 是否就是这条总线的引脚。 |

### 扬声器功放

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `speaker: disabled: the board file does not say which pins the amplifiers are on (speaker { })` | 列入了该功能，但没有 `speaker { }`；`tools/boards.py check` 会拒绝这样的板子。 | 总线的两根线、两个地址、两个中断引脚以及声音的四个引脚及其功能：`pexpert/boards/_template/board.dts` 说明每个值在设备树中的位置。 |
| `speaker: nobody at I2C address 0xNN: not powered, or not there` | 该地址没有应答。在音频 DSP 运行之前使用 `speaker_probe=2` 时，这很常见：功放的供电可能是关着的。 | 把 `addresses` 与设备树中功放的 `reg` 对照；用 `adsp=1` 再看一次。 |
| `speaker: the I2C bus is not at rest (gpioN reads 0, ...): not touched` | 在发送任何东西之前，总线上有一根线为低。驱动不会驱动一条它发现不空闲的总线。唯一的例外是立即让功放断电时：如果某个功放在一个字节中途被切断而拉低了数据线，驱动会对总线发送时钟来释放它（`the I2C bus was held low: ... after N clocks`）。 | 把 `sda` 和 `scl` 与总线的 pinctrl 节点对照；级别 1（`speaker_probe=1`）显示每个引脚当时的状态。 |
| `speaker: the I2C bus is not at rest (...): nine clocks did not free it`、`speaker: the amplifier 0xNN, slot N: 0x04 <- 0x.... NOT ACKNOWLEDGED: NOT KNOWN TO BE POWERED DOWN, to be tried again` | 一次立即断电没有读回确认：功放可能仍然开着。驱动在每次停止时（`sound=4` 时每 200 ms）以及 panic 退出时都会再试，并且直到运行结束，`sound:` 都会用静音代替 Darwin 的声音发给 DSP（`THE AMPLIFIERS ARE GIVEN UP ON`）。`IS POWERED DOWN, at try N` 说明在第几次成功。 | 一根线一直被拉低，是接线或供电故障：重启之后用 `speaker_probe=1` 查看各个引脚。 |
| `speaker: the amplifier 0xNN, slot N is there: chip ID 0x...., an amplifier this list does not know` | 有东西应答，但不是驱动所列系列中的芯片。 | 驱动只配置 AW88261（ID 0x2113）；别的芯片需要它自己的寄存器配置。 |

### 振动马达

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `haptic: disabled: the board file does not say which pins the chip is on (haptic { })` | 列入了该功能，但没有 `haptic { }`；`tools/boards.py check` 会拒绝这样的板子。 | 芯片的 I2C 线、复位和中断（作为 SoC 的引脚），以及同一部手机 Android 日志中的 `f0-calibration`（`f0_cali_data`）。 |
| `haptic: nobody answers at 0x5a on the bus of gpioN/N`，然后是 `(the reset pin does not drive high: the chip is held in reset or not powered)` | 使用 `haptic=1` 时，这是预期的：只查看时芯片保持在复位状态。 | `haptic=2` 释放复位并读取芯片，仍然不向它写入任何东西。 |
| `haptic: ...: THE CHIP IS PUT INTO RESET (gpioN low) and nothing more is done` | 某次写入没有得到应答或读回不一致，芯片报告了故障，或者它不是预期的芯片。原因在这一行的开头。 | 对于 "NOT THE AW86927 EXPECTED"：别的芯片需要它自己的驱动。对于写入不生效：检查 `haptic { }` 中的引脚。 |

### 运动传感器

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `imu: disabled: the board file does not say which pins the chip is on, its address, its range and how it is turned (imu { })` | 列入了该功能，但没有可用的 `imu { }`；`tools/boards.py check` 会拒绝这样的板子。 | 芯片的 I2C 线和中断（作为 SoC 的引脚），它的地址（其节点的 `reg`），它的量程，以及 `mount`（模板中有说明）。 |
| `imu: nobody answers at 0x6a on the bus of gpioN/N` | 在这些引脚上，没有芯片应答它的地址。 | 检查引脚和地址（LSM6DSO：0x6a 或 0x6b，取决于 SA0 的接法；BMI160：0x68 或 0x69，取决于 SDO）。在大多数手机上，这颗芯片属于传感器 DSP，位于应用处理器不驱动的总线上：那样的话，这个驱动不适用于该手机。 |
| `imu: the chip at 0x.. answers WHO_AM_I 0x..: NOT THE LSM6DSO'S 0x6c`（或 `CHIP_ID 0x..: NOT THE BMI160'S 0xd1`） | 有东西应答，但不是板子所列功能对应的芯片。 | 如果是两者中的另一个，就改为列入它的功能（`imu-lsm6dso`、`imu-bmi160`；向 BMI160 询问 LSM6DSO 的 identity 时，它会回答陀螺仪输出的一个字节，可能是任何数）。别的芯片（例如 BMI260 或 BMI270，它们不是换了编号的 BMI160）需要它自己的驱动；`sensors=2` 不会向它写入任何东西。 |
| `imu: 0x7e <- 0x..., PMU_STATUS reads 0x..: NOT CARRIED OUT in N ms` | BMI160 接收了打开加速度计（0x11）或陀螺仪（0x15）的命令，但没有表明它在测量。 | 原因尚不清楚；驱动的等待时间和 PMU_STATUS 的含义来自记忆中的数据手册（`bsd/dev/board/sensors/bmi160_core.h`），还没有在芯片上见过：请发送完整的 `imu:` 日志。 |
| `imu: disabled: this board's board.dts lists both "imu-lsm6dso" and "imu-bmi160"` | 一个 `imu { }` 对应了两颗芯片；`tools/boards.py check` 会拒绝这样的板子。 | 只列入手机上有的那一颗。 |
| `imu: ...: NOTHING MORE IS DONE with the chip in this run` | 某个字节没有得到应答，某次写入读回不一致，复位没有结束，或者总线不空闲。原因在这一行的开头。 | 对于总线不空闲：有别的东西在使用这些引脚（检查 SoC 的串行引擎没有配置在这些引脚上）。 |
| 手机横放时显示 `imu: portrait (...)` | 板子的 `mount` 与芯片的实际朝向不符。 | 按各个方向拿着手机，读出同一行中芯片自己的数值，据此写出 `mount`。 |

### 闪光灯

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `torch: disabled: the board file does not say which peripherals of the PMIC the light is (torch { })` | 列入了该功能，但没有 `torch { }`；`tools/boards.py check` 会拒绝这样的板子。 | `torch { }` 中的 `flash` 和 `alarm`：PM8350C 的 `qcom,flash_led@ee00` 和 `qcom,temp-alarm@a00`，各自写成从设备号 << 8 加上其寄存器地址的高字节。`tools/boards.py new --dts` 会读出这两个值。 |
| `torch: no channel of the arbiter is the PM8350C's flash LED module` | 仲裁器的表中没有 `torch { }` 所指外设的通道。 | 检查从设备号：设备树中 `qcom,pm8350c@` 后面的数字。 |

### GPU（[metal-glass.md](../graphics/metal-glass.md)）

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `adreno: disabled: the board lists "gpu-a660" but its board.dts has no usable gpu { } section` | 板子要求启用 GPU，但缺少 `gpu { }`，或者其中没有芯片 ID 或频率。（没有 `gpu-a660` 的板子不会提到 GPU。） | 根据手机的 Android 设备树填写 `gpu { }`（[porting.zh.md](../porting/porting.zh.md)，第 5 步），或者去掉 `gpu-a660`。 |
| `adreno: disabled: the SoC file does not say where the GPU's blocks are (adreno { }, clocks { }, rpmh { })` | 驱动需要的某个地址缺失。 | 填写 SoC 文件中的这三节。 |
| `adreno: THE GPU IS NOT STARTED: the small image has no DIR/FILE (the phone's /vendor/firmware/FILE goes into fw-gpu/); the system draws with its software renderer` | 传入了 `gpu=1`，但 `gpu { }` 的 `firmware` 所指的目录中缺少某个固件文件。 | 从同一部手机上 `adb pull` 该文件，然后重新构建小镜像。固件永远不提交。 |
| `adreno: step N: FAILED; the steps after it are not attempted`，然后是 `adreno: THE GPU IS NOT STARTED: step N (...) failed; the system draws with its software renderer` | 初始化在那一步停下了。该步骤自己的日志在上面。 | 把 `gpu { }` 和 `adreno { }` 与设备树对照。这个序列只在两颗芯片上运行过：别的代际的 Adreno 需要修改驱动（[porting.zh.md](../porting/porting.zh.md)，“仍然与最初两部手机绑定的部分”）。 |
| 使用 `gpu=0` 时没有应用图标、没有玻璃效果、界面缺少部分内容 | 它们是用 GPU 绘制的，软件渲染器会略过它们。这是预期的。 | [darwin26-boot.md](../boot/darwin26-boot.md)，Darwin 27，第 10 项。 |

### 蓝牙（[drivers.md](../drivers/drivers.md)，“Wi-Fi, network”）

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `bt-uart: no /fw/NAME in the RAM disks: ...` | 使用了 `bt=2`，但 `bluetooth { }` 指定的补丁或配置文件不在小镜像中。 | 从同一部手机上 `adb pull /vendor/bt_firmware/image/ userland/fw-bt/`，然后重新构建小镜像（`userland/README.md`）；或者用 `bt_fw=0` 试试控制器的 ROM。 |
| `bt-uart: /fw/NAME (N bytes) is neither a TLV file nor an ELF one` | 该文件不是控制器的固件，或者被截断了。 | 把它的大小与手机上的对照；把 `rampatch` 和 `nvm` 的名称与 `vendor/bt_firmware/image` 中的文件对照。 |
| `bt-uart: the serial engine's clocks are off: its registers are read once they are on` | bootloader 让 UART 的时钟保持关闭。只查看的运行（`bt=-1`）在这里停止；`bt=1` 和 `bt=2` 在为其时钟投票之后再读取引擎。 | 什么也不用做：说出来，是为了让你带着这个前提去读后面的行。如果之后出现 `GCC clock N stays off`，那才是问题所在。 |
| `bt-uart: a packet of N bytes went out in part, or not at all: the controller is out of step ...` | UART 没有发完 bluetoothd 的某个数据包（控制器拉住了它的线，或者引擎出错）：控制器会错误地解读后面的内容，所以不再向它发送任何东西。 | 在重启之前蓝牙都是关闭的。前面的几行（`TX FIFO stays full`、`TX error`、`TX timed out`）说明了经过；连同 `uart_state` 的输出一起报告。 |
| `bt-uart: segment N refused (status 0x..)`，或 `segment N: no answer within 2 s` | 控制器不接受补丁：是另一颗芯片的，或者它需要协议中的某个步骤，而这个驱动没有发送。 | 日志中的 `product id`、`ROM version` 和 `SoC id` 行说明它是哪颗芯片：文件必须是手机的 Android 发送给它的那一个。请报告这些行。 |
| 一直没有出现 `bt: com.apple.uart.sk.bluetooth connected by bluetoothd` | bluetoothd 没有找到控制器，或者在打开内核控制接口之前就退出了。 | 必须先出现 `bt: service "bluetooth" registered (address ...)`；没有 `/chosen mac-address-bluetooth0`（由加载器提供）就没有这个服务。 |

### Wi-Fi（[drivers.md](../drivers/drivers.md)，“Wi-Fi, network”）

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `wifi: N: TRUSTZONE DOES NOT SHUT THE DSP DOWN: the call returns ..., its answer is ...` | 运行结束时 DSP 仍在运行。射频在 SMMU 中的流被设为故障，所以它无法再写入不属于内核的内存；下一次运行将从一个并不安静的射频开始。 | 在下一次使用 `wifi=1` 运行之前，把手机关机再开机。连同前面的行（`the DSP is asked to stop`）一起报告这一行。 |
| 恰好在网络断开、或者在已连接 Wi-Fi 的情况下运行结束时，手机宕机或日志中断 | 可能是已知的竞争条件：在站点被拆除的过程中，Darwin 发送了一帧（[drivers.md](../drivers/drivers.md)，“Wi-Fi, network”）。 | 报告日志的最后几行。不带 `wifi=1` 的运行不受影响。 |

## 镜像（[images.md](../building/images.md)）

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `image.py: which phone? --board NAME (here: ...)` | 有不止一个带 `uefi { }` 节点的设备包，或者一个也没有。 | `--board NAME`，或者 `make image DEVICE=NAME`。 |
| `image.py: no kernel ...: makedefs/build.sh` | 内核还没有构建，或者是在别处构建的。 | `make kernel`，或者 `--kernel FILE`。 |
| `image.py: ... kernel ... does not know NAME` | 内核是在取入手机的设备包之前构建的：它的板子表中没有这部手机的那一行，在手机上所有驱动都会保持关闭。 | `make kernel`，然后再生成镜像。 |
| `image.py: ... does not know NAME: it was built before the package was here` | 加载器是在 `tools/device.py add` 取入手机的设备包之前构建的：它只认识构建时就有的板子。 | `make loader`（`boot/loader/build.sh`），然后再生成镜像。 |
| `image.py: the loader was built with an identity from an IPSW (Apple's data) ...` | `publish` 拒绝带有 iPhone 身份信息的加载器：要传给别人的镜像不能带有它。 | 删除 `boot/loader/identity.h`，在 IPSW 旁边没有 `DeviceTree.bin` 的情况下运行 `boot/loader/build.sh`，然后再次 `make image`、`make publish`。你自己的副本可以带有它：`tools/image.py personalize`。 |
| `image.py: FILE holds an identity blob (IDNT)`（或 `an Apple image file (IM4P)`、`an iPhone's device tree`） | 不管文件放在什么名称下，它的字节中含有 Apple 的数据。 | 从检出重新构建镜像（`make image`）；个人化的镜像（`*-mine.*`）只用于你自己的手机。 |
| `verify`：`NOT AS PUBLISHED: files manifest.json does not list: ...` 或 `files in no image: ...` | 手机的 `images/` 中有某个文件，没有任何镜像的清单提到它：个人化的副本、`DeviceTree.bin`、IPSW。 | 把它从仓库中移除（`git rm`）；只有 `tools/image.py publish` 会往那里放文件。 |
| `image.py: ... is not what manifest.json says it is` | 镜像中的某个文件在构建之后被改动了。 | 重新构建镜像。 |
| `payload entry 'NAME' says N bytes, M are left: the payload is damaged`、`... has no end to its text`、`the payload says it has N bytes, more than ...` | 加载器用实际存在的内容核对 payload 中的大小，结果对不上：文件在复制时被截断，或者不是 `mkpayload.py` 或 `image.py` 生成的。其中的任何内容都不会运行。 | 重新构建或下载镜像；`tools/image.py verify` 会用清单核对镜像。 |
| `identity: the payload's is N bytes, more than the 32768 there is room for: the one built in` | 身份信息大于设备树在加载器自己的节点之外所能容纳的大小。 | 由 `mkidentity.py --blob` 根据 iPhone 设备树生成的身份信息只有几 KB：从 `DeviceTree.bin` 重新生成。 |
| `the device tree does not fit its 10000 bytes: the kernel is not started` | 加载器为内核写出的设备树会超过它的 64 KB，覆盖到后面的启动参数。 | 连同日志一起报告：payload 中的某样东西（最可能是身份信息）比任何手机的都大。 |
| `rdres N: past the RAM given to the kernel` | payload 中指向已在内存中的根镜像的字（QEMU 的 `--rdres`）超出了窗口。 | 与手机无关：这是为 QEMU 手工制作的 payload，需要重新制作。 |
| `identity: the payload's is not one (N bytes): the one built in` | 加载器发现了一个无法读取的 `identity` 条目：不是 `mkidentity.py --blob` 生成的，或者版本不同。 | 用同一个检出的工具，再运行一次 `tools/image.py personalize IMAGE --identity DeviceTree.bin`。 |

## 与手机共度的一天（`tools/phone-day.sh`、`tools/phone-ready.py`、`tools/logcheck.py`）

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| `phone-day.sh: not ready (above): no run started` | `tools/phone-ready.py` 发现 `tools/bench` 需要的某样东西为 MISSING；相应的行在上面，也在 `summary.md` 中。 | 按每个 MISSING 行所说的做；`--no-check` 照样开始。 |
| `OLD  kernel  ..., built ..., before commit ...` | 内核（或加载器）是在其源码最近一次修改（一个提交，或一个未提交的文件）之前构建的：手机将运行修改之前的内容。 | `make kernel`（`make loader`，然后 `tools/bench reload`）。由 `BENCH_KERNEL` 指定的内核不检查。 |
| `MISSING  loader  ... does not know NAME` | 加载器是在取入手机的设备包之前构建的。 | `make loader`，然后 `tools/bench reload`。 |
| `MISSING  kernel  ... does not know NAME`、`bench: warning: ... does not know NAME` | 内核是在取入手机的设备包之前构建的：它的板子表中没有这部手机的行，所以所有驱动都保持关闭。 | `make kernel`。 |
| `MISSING  identity  none: the loader was built without one` | Darwin 不会得知自己运行在哪一款 iPhone 上。 | 把你自己的 IPSW 中的 `DeviceTree.bin` 放为 `firmware/NAME/identity.bin`，或者设置 `BENCH_IDENTITY=FILE`。 |
| `NOTE  phone_bt: bt firmware  no ... in userland/fw-bt` | 使用 `bt=2` 的那次运行将找不到控制器的补丁。 | `adb pull /vendor/bt_firmware/image/ userland/fw-bt/`，然后重新构建小镜像；或者那一天不带 `phone_bt`。 |
| `no log: the run did not come back` | `tools/bench run` 没有留下新的日志：内核在加载器取回日志之前卡住了，或者手机不在。`tools/bench` 的输出在旁边的 `RUN.bench` 中。 | `tools/bench state`；如果内核卡住了，它最后的输出在 `logs/*.log.live` 中（`BENCH_FOLLOW`）。 |
| `RUN did not go all the way (above)` | `tools/logcheck.py` 在那次运行的日志中发现某个部分为 STOPPED、出现 panic，或者没有内核；这一天在此停止。 | 摘要中有决定结果的那一行；[phone-test.ru.md](../boot/phone-test.ru.md) 说明每次运行必须输出什么。`--keep-going` 照样运行其余的部分。 |
| `kernel: NOT STARTED (no Darwin Kernel Version line)` | 日志中没有任何内核的内容：加载器没有启动它（加载器自己的行在上面），或者这不是一次运行的日志。 | 用 `tools/bench log` 查看加载器一侧；[porting.zh.md](../porting/porting.zh.md)，第 4 步。 |
| 某个部分为 `said`，既不是 ok 也不是 STOPPED | 它输出了日志，但没有任何表示启动成功或停止的词：只查看的级别，或者在两者之间结束的驱动。 | `tools/logcheck.py --all LOG` 显示它的每一行。 |

## 各项检查（`make check`）

`make check` 包括 lint、第一节的板子检查（覆盖取入的每个设备包）、启动参数参考，以及 `tests/run.sh`
（[tests/README.md](../../tests/README.md)）。CI 运行同样的内容，另外还有 `makedefs/verify.sh` 和
`makedefs/syntax-check.sh`。

| 看到的内容 | 含义 | 怎么办 |
| --- | --- | --- |
| ``doc/boot/boot-args.md is not what the sources say: run `make docs` `` | 源码中的某个启动参数或其注释改变了。参考文档是根据源码生成的。 | `make docs`，并提交结果。 |
| ``FILE.md:N: link to ..., which is not there``、``FILE.md:N: `...` is not in the repository`` | `tools/check-links.py`：某个相对链接，或者某个以仓库顶层目录开头、写在反引号中的路径，指向的东西不存在。 | 改正它。含有 `NAME`、`SOC`、`*` 或 `...` 的路径不检查。有意删除的路径，放在 `doc/building/migrating.md` 所用的两个注释标记之间。 |
| `components: ...: FILE does not pin "..." (it changed there, or here)` | 某个获取东西的脚本与清单指定了不同的版本。 | 两者一起修改。 |
| `binary: ./FILE (...)`、`firmware/Apple file name: ./FILE`、`home path: ...`、`secret: ...`、`byte array (N rows): ...` | `tools/check-publishable.sh` 发现了不能发布的东西。它检查检出中的每个文件，包括被忽略的文件：你在那里构建的一个 `loader.efi` 就足以触发。 | 把该文件移出检出（[CONTRIBUTING.md](../../.github/CONTRIBUTING.md)，“What must never be committed”）。 |
| `tests/run.sh` 的某个 `== ...` 标题下出现 `FAILED (failures=N)` | 某个工具的测试失败了。`tests/run.sh` 只显示其最后三行。 | 单独运行它以查看原因：`python3 tests/boards_test.py`。常见原因之一是 `[SECTION] KEY is not explained in the template`：添加了一个键，却没有在 `pexpert/boards/_template/` 中写上它的说明行（[pexpert/boards/README.md](../../pexpert/boards/README.md#adding-a-kind-of-data)）。 |
| `lint: no shellcheck on this machine: only the syntax was checked`、`== (no aarch64-linux-gnu-gcc or qemu-aarch64: the aarch64 run is left out)`、`== (no clang or lld-link: the loader is not built)` | 不是失败。没有安装的东西会被略过，并说明出来。CI 拥有全部这些工具。 | `sudo apt-get install gcc-aarch64-linux-gnu qemu-user shellcheck clang lld`。 |
| `make check` 通过而 CI 失败 | CI 还会组装 Apple 的发布版本，并针对它编译 overlay。 | `make verify-kernel` 和 `make syntax-kernel`，它们需要联网。修改驱动之后，`makedefs/syntax-check.sh --tree DIR` 几秒钟就能给出结果。 |

## 在哪里提问

仓库的 issue 表单（`.github/ISSUE_TEMPLATE/`）：一个用于报告不能工作的问题，一个用于新手机，一个用于文档。
说明验证过什么，并贴上日志中的相关行。不要附上 Apple 的文件、手机厂商的固件或设备树：从中读出的数值是事实，
可以写（[CONTRIBUTING.md](../../.github/CONTRIBUTING.md)）。
