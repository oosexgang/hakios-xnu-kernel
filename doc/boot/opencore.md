# HackiOS OpenCore and OpenDuet (`boot/opencore/`)

[HackiOS OpenCore](../../boot/opencore/README.md) lives inside the main repository under `boot/opencore/`.
It boots the kernel and loader on Qualcomm Snapdragon devices from RAM using **OpenDuet**, OpenCore's freestanding
AArch64 UEFI shim started directly by Android's ABL as a compressed `boot.img`, without requiring a per-phone
EDK2 UEFI port.

```
fastboot boot > ABL > OpenDuet > boot/loader/loader.efi > kernel > OpenCore / Darwin
```

## Quick Setup for Any Snapdragon Device

1. Check host tools (`adb`, `fastboot`, `clang`, `ld.lld`, `llvm-objcopy`, Python):
   ```sh
   tools/opencore.sh doctor
   ```
2. Create a starter device manifest under `SETUP/device/<vendor>/<codename>/` (optional if dumping over ADB):
   ```sh
   tools/opencore.sh init-device fuxi --soc sm8550 --vendor xiaomi --title "Xiaomi 13"
   ```
3. Or dump any plugged-in Snapdragon phone over ADB (read-only) and build `EFI/`:
   ```sh
   tools/opencore.sh dump --root
   tools/opencore.sh build boot/opencore/out/NAME/dump --add-board
   ```
4. Customize boot presets, display refresh rate (`60`/`120` Hz), picker timeout, or persistent `/private/var` cleanly without hand-editing XML:
   ```sh
   tools/opencore.sh configure EFI --profile arcturus --hz 120 --picker --timeout 5
   ```
   Run `tools/opencore.sh configure EFI` without flags for the interactive configurator.
5. Package a complete product bundle in `out/target/product/NAME/` (`boot.img`, `EFI/`, `manifest.json`, `SHA256SUMS`, `.zip`):
   ```sh
   make package DEVICE=NAME
   ```
6. Boot from RAM (nothing flashed to UFS/eMMC unless `--profile save` / `ufs_write=1` is explicitly enabled):
   ```sh
   tools/opencore.sh boot out/target/product/NAME/EFI
   ```

For plist key details see [boot/opencore/Docs/Configuration.md](../../boot/opencore/Docs/Configuration.md) and [boot/opencore/Docs/Install.md](../../boot/opencore/Docs/Install.md).
