# Device Tree & Product Configuration (`SETUP/device/`)

Declarative hardware, OpenCore/OpenDuet, and kernel packaging profiles for Darwin:

| Path | Purpose |
| --- | --- |
| `SETUP/device/common/` | Shared Qualcomm Snapdragon + OpenDuet/OpenCore common configuration (`DarwinConfig.mk`, `qcom-common.json`) |
| `SETUP/device/qcom/` | Portable SoC family defaults (`generic.json`, `sm7325.json`, `sm8xxx.json`) |
| `SETUP/device/<vendor>/<codename>/` | Board/product manifests (`product.json`, `board.mk`, `darwin_<codename>.mk`) consumed by `tools/package.py` and `boot/opencore/` |

Nothing from Apple or device OEM firmware is stored here; device DTS packages can still be added or exported with `tools/device.py`.
