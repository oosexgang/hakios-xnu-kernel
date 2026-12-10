# Device Tree & Product Configuration (`device/`)

Declarative hardware, OpenCore/OpenDuet, and kernel packaging profiles for HakiOS:

| Path | Purpose |
| --- | --- |
| `device/common/` | Shared Qualcomm Snapdragon + OpenDuet/OpenCore common configuration (`HakiOSConfig.mk`, `qcom-common.json`) |
| `device/qcom/` | Portable SoC family defaults (`generic.json`, `sm7325.json`, `sm8xxx.json`) |
| `device/<vendor>/<codename>/` | Board/product manifests (`product.json`, `board.mk`, `hakios_<codename>.mk`) consumed by `tools/package.py` and `boot/opencore/` |

Nothing from Apple or device OEM firmware is stored here; device DTS packages can still be added or exported with `tools/device.py`.
