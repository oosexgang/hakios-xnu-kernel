# Documentation

| Document | What it answers |
| --- | --- |
| [sapd](../tools/sapd/README.md) | What the on-device SAP signer is for, where its parts come from, how to build it on Linux, put it into the phone's images and check that it works; the App Store catalog's settings. |
| [layout.md](layout.md) | Where everything is: the repository laid out as Apple's xnu, each directory and what it holds. |
| [architecture.md](architecture.md) | How the boot chain, the kernel, the loader and Darwin user space fit together; what is data, what is a driver, what is the same for every device; what is not in the repository. |
| [porting.md](porting/porting.md) | How to bring the project up on another Qualcomm phone, step by step. |
| [porting-checklist.md](porting/porting-checklist.md) | The same on one page: each step's command and what "done" looks like, from the device tree to the first boot. |
| [building.md](building/building.md) | What each build needs and produces; what has been verified and where. |
| [images.md](building/images.md) | One image for a phone: the loader, the kernel and the boot arguments in one file, booted with one command, kept in the phone's own repository; which iPhone Darwin is told it is, without Apple's data in it. |
| [gsi.md](gsi/gsi.md) | iOS as an Android GSI: the image's layers, what each needs and makes, building it, where the code is. |
| [gsi-internals.md](gsi/gsi-internals.md) | The kernel as a Linux process, which the GSI runs: processes, memory, the display, the GPU, each device over Android's HAL, what was measured on phones. |
| [qemu.md](boot/qemu.md) | The kernel in QEMU: booted as a phone boots it, its own root and shell; the network, a second disk, sound, input, processes, threads; what `make qemu` holds. |
| [whats-new.ru.md](whats-new.ru.md) | In Russian: what changed in the last days, in a page, each with its document. |
| [phone-test.ru.md](boot/phone-test.ru.md) | In Russian: a day with the phone -- the runs in order, what each must say, Bluetooth step by step, what to send back. |
| [quickstart.ru.md](building/quickstart.ru.md) | In Russian: from a clean Ubuntu to one image for your own phone, booted with one command; a phone in its own repository; the commands of everyday work. |
| [release.ru.md](building/release.ru.md) | In Russian: releasing the sources -- the checks before, the tarball and its sums, the tag, the CHANGELOG after. |
| [darwin27-ubuntu.ru.md](boot/darwin27-ubuntu.ru.md) | In Russian: what the project has done, and from an Ubuntu machine to Darwin 27 on a phone, step by step. |
| [drivers.md](drivers/drivers.md) | Every driver: its part, its boot argument and feature, how tied it is to one phone. |
| [crypto.md](security/crypto.md) | The kernel's cryptography: which ciphers and digests, from which standard, who in the kernel asks for them, how they are written and tested, what is refused. |
| [chipsets.md](porting/chipsets.md) | The drivers common to every Snapdragon: what each needs of a chip, the generations of each block it knows (the cores' frequency block, the PMIC arbiter, the power-on block, TSENS, the storage), bringing up a chip. |
| [kconfig.md](building/kconfig.md) | The kernel's configuration as Linux keeps it: which drivers a kernel starts, the Kconfig files, the fragments, `kconfig.h`, the headers user space shares. |
| [features.md](features.md) | Every feature a board can list: the sections and keys it needs first, and what starts it. |
| [writing-a-driver.md](drivers/writing-a-driver.md) | How a driver is written here: the rules and why, what a driver has at hand, the steps, with an example driver and its test that `make check` builds and runs. |
| [boot-args.md](boot/boot-args.md) | Every boot argument the kernel reads. Generated from the sources. |
| [backlight.md](drivers/backlight.md) | Brightness and Auto-Brightness: design, boot arguments, sysctls, testing. |
| [bluetooth.md](drivers/bluetooth.md) | Bluetooth for Darwin: how the controller reaches bluetoothd, the levels, the board's keys, the firmware, what is answered in the kernel, what the log says. |
| [thermal.md](drivers/thermal.md) | The thermal limiter: what it does at which temperature, tuning, testing. |
| [metal-glass.md](graphics/metal-glass.md) | What exists for Metal on the Adreno, and the steps to Liquid Glass on Darwin 27. |
| [darwin26-boot.md](boot/darwin26-boot.md) | The lab notebook: how Darwin 26 and 27 were brought to the home screen on Renoir, the build and boot commands, measurements. |
| [ram-budget.md](vm/ram-budget.md) | Fitting the Darwin system image into the phone's RAM. |
| [troubleshooting.md](debugging/troubleshooting.md) | What a message or a symptom means and what to do: the tools, the builds, the kernel's log at boot, each driver, the checks. |
| [glossary.md](glossary.md) | The words of three worlds, one line each: this project's, Qualcomm's and Android's, Apple's. |
| [migrating.md](building/migrating.md) | For existing branches and patches: where everything went, and how to carry work over. |

Next to the code:

| Document | |
| --- | --- |
| [../pexpert/boards/README.md](../pexpert/boards/README.md) | Device packages, the board and SoC files. |
| [../tests/README.md](../tests/README.md) | What is tested without a phone, and how a driver runs without a kernel. |
| [../tools/README.md](../tools/README.md) | The tools, one line each. |
| [../makedefs/README.md](../makedefs/README.md) | How the kernel's sources are kept and worked on. |
| [../makedefs/patches/README.md](../makedefs/patches/README.md) | What each patch changes in Apple's files. |
| [../boot/loader/README.md](../boot/loader/README.md) | The loader. |
| [../userland/darwin/README.md](../userland/darwin/README.md) | What Darwin's user space needs: each library and tool, and what each needs. |
| [CONTRIBUTING.md](../.github/CONTRIBUTING.md) | Where a change goes, and the rules. |
| [../userland/components/upstream.dts](../userland/components/upstream.dts) | Everything taken from elsewhere, at the exact version, with its licence. |

## 中文

简体中文译文。每篇开头写明原文和翻译时依据的提交；译文与原文不一致时，以原文为准。`tools/translations.py`
列出每篇译文之后原文又有多少次提交。

| 文档 | 内容 |
| --- | --- |
| [quickstart.zh.md](building/quickstart.zh.md) | 从一台干净的 Ubuntu 到为自己的手机构建一个镜像并用一条命令启动；手机放在自己的仓库里；日常工作的命令（[quickstart.ru.md](building/quickstart.ru.md)）。 |
| [porting.zh.md](porting/porting.zh.md) | 如何把本项目移植到另一款高通手机，按步骤进行（[porting.md](porting/porting.md)）。 |
| [building.zh.md](building/building.zh.md) | 每种构建需要什么、产出什么；验证过什么、在哪里验证（[building.md](building/building.md)）。 |
| [writing-a-driver.zh.md](drivers/writing-a-driver.zh.md) | 这里如何编写驱动：规则及其原因、驱动可以使用的头文件、步骤，附示例驱动及其测试（[writing-a-driver.md](drivers/writing-a-driver.md)）。 |
| [chipsets.zh.md](porting/chipsets.zh.md) | 所有骁龙通用的驱动：各自需要芯片的什么，认识每个模块的哪些代际，如何点亮一颗芯片（[chipsets.md](porting/chipsets.md)）。 |
| [troubleshooting.zh.md](debugging/troubleshooting.zh.md) | 某条消息或某个现象是什么意思、该怎么办：工具、构建、启动时的内核日志、每个驱动、各项检查（[troubleshooting.md](debugging/troubleshooting.md)）。 |
| [boot-args.zh.md](boot/boot-args.zh.md) | 启动参数：说明部分和移植时最先用到的参数；完整的参数表由源码注释生成，保持英文（[boot-args.md](boot/boot-args.md)）。 |
| [kconfig.zh.md](building/kconfig.zh.md) | 内核配置：哪些驱动会被启动，配置片段，添加驱动时的 Kconfig 条目（[kconfig.md](building/kconfig.md)）。 |
| [glossary.zh.md](glossary.zh.md) | 术语表：本项目、Qualcomm 平台和 Apple 的词，以及本译文所用的中文说法（[glossary.md](glossary.md)）。 |
| [qemu.zh.md](boot/qemu.zh.md) | 在 QEMU 中运行内核：没有手机时启动、试用和测量内核（qemu-kernel.sh、qemu-bench.sh、make qemu）（[qemu.md](boot/qemu.md)）。 |
| [porting-checklist.zh.md](porting/porting-checklist.zh.md) | 移植检查清单：从设备树到第一次启动，每一步的命令和“完成”的样子（[porting-checklist.md](porting/porting-checklist.md)）。 |
| [firmware/README.zh.md](../firmware/README.zh.md) | 每台手机自己的、永不发布的文件放在哪里：UEFI 的构建、Wi-Fi 地址、身份信息，以及谁读取它们（[firmware/README.md](../firmware/README.md)）。 |
| [features.zh.md](features.zh.md) | 每个功能需要什么：SoC 文件和板级文件中的哪些 section，用哪个启动参数启动（[features.md](features.md)）。 |
| [architecture.zh.md](architecture.zh.md) | 架构：启动链，设备数据、驱动和移植本身三层，内核、加载器和 Darwin 用户空间各在哪里，本仓库中没有什么（[architecture.md](architecture.md)）。 |
| [pexpert/boards/README.zh.md](../pexpert/boards/README.zh.md) | 设备包：板级文件和 SoC 文件写什么、用什么格式，设备包放在哪里，由它们生成什么，如何添加一台手机或一种数据（[pexpert/boards/README.md](../pexpert/boards/README.md)）。 |
