HackiOS OpenCore
===============

[![build](https://github.com/oosexgang/xnu-opencore/actions/workflows/build.yml/badge.svg)](https://github.com/oosexgang/xnu-opencore/actions/workflows/build.yml)

<p align="center"><img src="Docs/Images/boot-menu.png" width="640" alt="OpenCore Boot Menu on the phone's screen"></p>

-----

OpenCore-style bootloader kit for [HackiOS](https://github.com/oosexgang/hackios-xnu-kernel) on Snapdragon phones. It
reads a phone over ADB, builds its EFI folder and boots it from RAM with OpenDuet, its own UEFI: no Mu-Silicium and
nothing made per phone.

<p align="center"><img src="Docs/Images/boot-chain.svg" width="820" alt="fastboot boot, ABL, OpenDuet, loader.efi, XNU, Boot Menu"></p>

```bash
git clone https://github.com/oosexgang/hackios-xnu-kernel
cd hackios-xnu-kernel
tools/opencore.sh                                  # interactive ADB dump + EFI build + boot from RAM
tools/opencore.sh init-device NAME --soc sm8550    # or scaffold a portable Snapdragon target in SETUP/device/
tools/opencore.sh configure EFI --profile arcturus # preset tuning (bringup, smp, arcturus, save)
```

Python 3.9+, Google's platform-tools, LLVM (`clang`, `ld.lld`, `llvm-objcopy`). `./opencore doctor` checks them.

## Documentation

- [Install](Docs/Install.md): from a phone in fastboot to its shell; a phone HackiOS has never seen
- [Configuration](Docs/Configuration.md): every key of `config.plist`, with its type and failsafe
- [Sample.plist](Docs/Sample.plist): a whole config
- [Differences](Docs/Differences.md): beside OpenCore; how it boots, commands, layout, safety, limits
- [OpenDuet](Platform/OpenDuet/README.md): the UEFI ABL starts
- [Changelog](Changelog.md)

## Credits

- [Acidanthera](https://github.com/acidanthera/OpenCorePkg) for OpenCore, whose layout, config and validator this
  follows (no code of it is here)
- [HackiOS](https://github.com/oosexgang/hackios-xnu-kernel) for the kernel and loader it boots
- Apple for XNU
