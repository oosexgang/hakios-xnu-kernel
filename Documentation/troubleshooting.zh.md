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

> 第“The kernel's sources”节及之后的内容尚未翻译，请阅读英文原文
> [troubleshooting.md](troubleshooting.md#the-kernels-sources-assemble-export-verify)。
