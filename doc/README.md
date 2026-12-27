# Documentation

| Document | What it answers |
| --- | --- |
| [layout.md](layout.md) | Where everything is: the repository laid out as Apple's xnu, each directory and what it holds. |
| [architecture.md](architecture.md) | How the boot chain, the kernel and the loader fit together; what is data, what is a driver, what is the same for every device; what is not in the repository. |
| [porting.md](porting/porting.md) | How to bring the project up on another Qualcomm phone, step by step. |
| [porting-checklist.md](porting/porting-checklist.md) | The same on one page: each step's command and what "done" looks like, from the device tree to the first boot. |
| [building.md](building/building.md) | What each build needs and produces; what has been verified and where. |
| [images.md](building/images.md) | One image for a phone: the loader, the kernel and the boot arguments in one file, booted with one command, kept in the phone's own repository; which iPhone Darwin is told it is, without Apple's data in it. |
| [qemu.md](boot/qemu.md) | The kernel in QEMU: booted as a phone boots it, its own root and shell; the network, a second disk, sound, input, processes, threads; what `make qemu` holds. |
| [phone-test.ru.md](boot/phone-test.ru.md) | In Russian: a day with the phone -- the runs in order, what each must say, Bluetooth step by step, what to send back. |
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
| [ram-budget.md](vm/ram-budget.md) | Fitting the Darwin system image into the phone's RAM. |
| [troubleshooting.md](debugging/troubleshooting.md) | What a message or a symptom means and what to do: the tools, the builds, the kernel's log at boot, each driver, the checks. |
| [glossary.md](glossary.md) | The words of three worlds, one line each: this project's, Qualcomm's and Android's, Apple's. |

Next to the code:

| Document | |
| --- | --- |
| [../pexpert/boards/README.md](../pexpert/boards/README.md) | Device packages, the board and SoC files. |
| [../tests/README.md](../tests/README.md) | What is tested without a phone, and how a driver runs without a kernel. |
| [../tools/README.md](../tools/README.md) | The tools, one line each. |
| [../makedefs/README.md](../makedefs/README.md) | How the kernel's sources are kept and worked on. |
| [../makedefs/patches/README.md](../makedefs/patches/README.md) | What each patch changes in Apple's files. |
| [../boot/loader/README.md](../boot/loader/README.md) | The loader. |
| [CONTRIBUTING.md](../.github/CONTRIBUTING.md) | Where a change goes, and the rules. |
