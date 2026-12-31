# How to install HackiOS GSI

**Experimental. Nobody has started this image on a phone yet**, by these steps or any other. It may not boot.

## What you need

- A phone with an unlocked bootloader and dynamic partitions
- An Android 12 vendor or newer
- arm64, ARMv8.2 (Cortex-A55/A75) or newer
- Linux 5.4 or newer; 5.13 or newer if the processor has pointer authentication
- 27 GB of free space
- Wi-Fi: the phone downloads iOS (10.4 GB) from Apple
- Your phone's stock firmware, in case something goes wrong

Unlocking the bootloader erases the phone. Back up first.

## Download

[HackiOS-GSI-iOS27.2-arm64.img.xz](https://drive.google.com/file/d/1FKeFIig5hh92RVkNp7Mi3KDN7nO36Bj5/view), 1 GB.

SHA-256:

```
1e0526052f11eb77bb7e532b631625b4518a0ae8a1a997cbc290d659fa3ee5b5
```

## Install with DSU Sideloader

The image goes in through Android's DSU (Dynamic System Updates). Your own system is not replaced.

1. Install [DSU Sideloader](https://github.com/VegaBobo/DSU-Sideloader/releases/latest).
2. Put the `.img.xz` file on the phone. Do not unpack it.
3. Open DSU Sideloader, pick a working folder, then select the file.
4. Set the userdata size to 24 GB or more and tap Install.
   Without root or Shizuku the app shows an `adb` command: run it from a computer.
5. When it is ready, tap Restart in the notification.

**Do not flash this image with fastboot.**

## First start

1. The phone starts into HackiOS. Tap "Choose a Wi-Fi Network", choose one and type its password.
2. It downloads iOS from Apple. Keep it on the charger. If it is turned off or loses the network, it goes on where it was.
3. iOS starts when the bar is full. The first start takes some minutes.

Without Wi-Fi, give it the IPSW from a computer instead (its address is in
[`SETUP/build.config`](../../SETUP/build.config)), then tap "Try Again" or restart:

```sh
adb push iPhone12,1_27.2_24B119_Restore.ipsw /data/darwin/ios/restore.ipsw
```

## Back to Android

Reboot: the next start is your own system. To remove HackiOS and its data, tap Discard in the DSU notification.

## Safety

`adb` is open in this image: root over USB, with no key asked for. Anyone with the phone and a cable can read everything in
HackiOS. Do not put your accounts or important passwords in it.

There are no calls, SMS or mobile data, so **no emergency calls**. No App Store and no Apple ID.

## If it does not work

After two starts in a row that did not last a minute, HackiOS starts in safe mode: no graphics chip, sound, camera, Wi-Fi,
Bluetooth, location, sensors or vibration. It is slow, but it shows whether iOS itself starts on your phone. To try
everything again:

```sh
adb shell rm /data/local/tmp/darwin/boot-tries
```

Say what phone it is and send the log:

```sh
adb pull /data/local/tmp/darwin/install.log
```

```sh
adb pull /data/local/tmp/darwin/start.log
```

```sh
adb pull /data/local/tmp/darwin/console.log
```

The log has the names of the Wi-Fi networks around you. Remove them before you post it.
