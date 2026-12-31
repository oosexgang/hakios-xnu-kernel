# Xiaomi Redmi Note 10 JE (`redmi-note-10-je`)

| | |
| --- | --- |
| Device | Xiaomi Redmi Note 10 JE (camellia / iris, XIG02) |
| SoC | Qualcomm Snapdragon 480 5G (SM4350); `soc.dtsi` |
| Maintainer | asahi0416 |
| State | Boots to iOS 16.5 SpringBoard home screen with hardware Metal (Adreno 619), touch, camera, torch, Wi-Fi, Bluetooth, battery, and sensors verified on the phone (last verified: 2026-12-02). |

## State

| What | Feature / boot argument | State |
| --- | --- | --- |
| Boot to the home screen | — | Seen working on the phone (iOS 16.5, 2026-12-02) |
| Touch | Novatek NT36672C (PID `0x595A`, SPI) | Seen working on the phone (`touch_flip=0`) |
| Buttons | `buttons-pmic` / `buttons=1` | Seen working on the phone (PM6150L PON, PM6350 GPIO2 vol+) |
| CPU frequency | `cpufreq-epss` / `cpufreq=1` | Hardware blocks extracted from device tree |
| Brightness | `backlight { }` | Seen working on the phone (PM6150L SPMI WLED5 + TMD2755 ALS CoreBrightness auto-brightness) |
| GPU | Adreno 619 (Hardware Metal) | Seen working on the phone (Mesa AIR->NIR->ir3 JIT @600MHz, `fb_threads=4`) |
| Battery | PM7250B QG (`0x248`) | Seen working on the phone (raw ADC + DTB LUT dynamic SOC, `powerd` & `_UIBatteryView`) |
| Camera / Torch | S5KGM1ST (48MP) / PM6150L (`0x05d3`) | Seen working on the phone (live preview in Camera.app, 4-step gamma torch) |
| Wi-Fi / Bluetooth | WCN3988 / `bluetoothd` | Seen working on the phone (`en0` UP/RUNNING, CoreBluetooth PowerState 2) |
| Sensors | QMC6308, ICM4x6xx, TMD2755 | Seen working on the phone (30Hz Compass.app, ALS auto-brightness) |

## Where the values come from

All register addresses, SPMI peripheral IDs, and CPU topology in `board.dts` and `soc.dtsi` were extracted from the phone's Android device tree (`/sys/firmware/fdt`).

## Notes

- Device repository with full legacy/overlay driver sources: https://github.com/asahi0416/hakios-device-redmi-note-10-je
- Submitted in response to the updated `common` branch structure (`board.dts` / `soc.dtsi`).
