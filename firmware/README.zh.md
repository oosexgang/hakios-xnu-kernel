# firmware/

> 英文原文：[README.md](README.md)，译自提交 423d9df1。译文如与原文不一致，以原文为准。

属于某一台手机、永远不发布的东西：它自己的文件，按手机的设备包名放在这里，供需要它们的工具查找。除了本文件及其
译文之外，git 忽略这个目录中的一切（`.gitignore`），`tools/check-publishable.sh` 和 `tools/image.py publish` 也守着
这条线。

```
firmware/NAME/
  uefi/SILICIUM_UEFI.fd     the phone's UEFI, built for it (Mu-Silicium: Build/<board>Pkg/RELEASE_CLANGPDB/FV/)
  uefi/BootShim.bin         the shim that starts it, built for the same memory map (its header says where the UEFI goes)
  uefi/device-tree.dtb      the phone's device tree, as its UEFI port has it
  wifi-mac                  the radio's own address, one line (tools/bench gives it to a run with wifi=)
  identity.bin              which iPhone Darwin is told it is, made from your IPSW (mkidentity.py --blob); tools/bench sends
                            it with each run (BENCH_IDENTITY names another)
```

各文件的含义：

- `uefi/SILICIUM_UEFI.fd`：为这台手机构建的 UEFI（Mu-Silicium 把它放在 `Build/<board>Pkg/RELEASE_CLANGPDB/FV/`）；
- `uefi/BootShim.bin`：启动它的 shim，按同一个内存映射构建（它的头部说明 UEFI 放在哪里）；
- `uefi/device-tree.dtb`：手机的设备树，即它的 UEFI 移植所用的那份；
- `wifi-mac`：无线电自己的地址，一行（`tools/bench` 在带 `wifi=` 的运行中把它交给内核）；
- `identity.bin`：告诉 Darwin 它是哪一款 iPhone，由你的 IPSW 生成（`mkidentity.py --blob`）；`tools/bench` 每次运行
  时都发送它（`BENCH_IDENTITY` 可以指定另一个）。

| 谁读取它 | 读什么 |
| --- | --- |
| `boot/loader/mkboot.py`、`tools/bench enter` | `uefi/`：`fastboot boot` 所用的启动镜像，以及其中的加载器（doc/porting/porting.zh.md，第 2 步和第 3 步） |
| `tools/image.py build` | `uefi/`：镜像中的 `boot.img`（doc/building/images.md）；没有它时只有 payload |
| `tools/bench run` | `wifi-mac`、`identity.bin` |

手机各部件的固件，即 GPU、Wi-Fi DSP、音频 DSP 和蓝牙控制器的固件，则放进小镜像，来自工作区旁边的 `fw-*` 目录
（`userland/README.md`）：内核从内存盘中读取它们。
