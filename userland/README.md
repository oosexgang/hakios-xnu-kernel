# User space

| Path | What |
| --- | --- |
| `arcturus/` | Arcturus Engine: Metal on the phone's GPU or on its processor. [Its README](arcturus/README.md) |
| `darwin/` | Darwin 26 and 27: the libraries put into Apple's programs, the tools that unpack an IPSW and build the images. [Its README](darwin/README.md) |
| `components/` | What makes a subsystem work, a directory each: sound, camera, location, wallpaper, the status bar |
| `init/` | The first programs: `stage0`, `init` (process 1 until Apple's launchd), `var_store` |
| `userland/` | The small image's own programs, its job lists (`rc.jobs.*`) and `build.sh`, which builds it |
| `tools/` | `font_trim.py`, `samples.py` |

`userland/` and `tools/` began with the port of Darwin 16.5. Darwin 26 and 27 still take the injected libraries, the
audio plug-in and the job lists from there.

There are no Apple files here. The system comes from your own IPSW.

## The phone's firmware

It belongs to the phone's maker and is not in the repository. Take it from the phone it will run on:

```sh
adb pull /vendor/firmware/a660_{gmu.bin,sqe.fw,zap.mdt,zap.b00,zap.b01,zap.b02} fw-gpu/      # GPU (gpu=1)
adb pull /vendor/firmware_mnt/image/wpss.{mdt,b02,b03,b04,b05,b06,b07} fw-wifi/              # Wi-Fi (wifi=1)
adb pull /vendor/firmware_mnt/image/adsp.{mdt,b02,...,b36} fw-audio/                         # sound (adsp=1)
adb pull /vendor/firmware/aw8697_haptic.bin fw-haptic/                                       # haptics
adb pull /vendor/bt_firmware/image/ fw-bt/                                                   # Bluetooth (bt=2)
```

The names are the POCO X5 Pro's. The `fw-*` directories go into `userland/`, beside `userland/userland/`, whose `build.sh`
reads `../fw-*` and prints which of them went in. `.gitignore` keeps them out of commits. Wi-Fi also needs `fw-wifi/mac`,
the radio's address on one line, and `fw-wifi/network`, the network's name and password.

## License

The first generation's code is under the [Apple Public Source License 2.0](LICENSE). [NOTICE.md](../NOTICE.md) says which file
has which.

By OOSEX GANG: [@oodze](https://t.me/oodze), [@netusd](https://t.me/netusd), [@wannqn](https://t.me/wannqn),
[@hxfuxyyXD](https://t.me/hxfuxyyXD). News: [t.me/oosexgangdevs](https://t.me/oosexgangdevs).
