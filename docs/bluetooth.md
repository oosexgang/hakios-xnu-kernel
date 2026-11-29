# Bluetooth

redwood's Bluetooth is the WCN6750's: a controller of its own on a UART of the SoC (the Wi-Fi half of the same chip
runs on the SoC's Wi-Fi DSP, `hakios_wifi.c`). The kernel powers it, gives it the phone's own firmware and hands it to
iOS's own `bluetoothd`, which takes it for the Broadcom chip of the iPhone 11 this phone says it is. Boot argument
`bt=2`, board feature `bluetooth-wcn6750`.

## How it fits together

```
Settings, apps ──CoreBluetooth/XPC── bluetoothd (iOS 27, MobileBluetooth-2701.7.1)
   │  IOServiceNameMatching("bluetooth")     → HakiosBluetooth.cpp: local-mac-address (/chosen mac-address-bluetooth0),
   │                                            transport-encoding 3 ("H4BC")
   │  com.apple.BlueTool {"boot", "init"}     → inject_bluetool.c in BlueTool's process: answered by
   │                                            kern.hakios.bt_state (2: the kernel has booted the controller)
   │  PF_SYSTEM com.apple.uart.sk.bluetooth  → hakios_bt_host.c: the Skywalk channel's UUID, the UART's termios
   │  os_channel_create(UUID)                 → a Skywalk kernel pipe, one whole H4 packet a slot
   ▼
hakios_bt_host.c: one thread, asleep until the UART's interrupt or bluetoothd's write
   │  bluetoothd's commands → to the controller, or answered here (hakios_bt_hci.h: Broadcom's vendor commands)
   │  the controller's packets → bluetoothd (its own log, ACL handle 0x2edc, and vendor events left out)
   ▼
hakios_bt.c: the WCN6750 on serial engine 7 of the first QUP (0x99c000), pins 28-31, SPI 608
   supplies by RPMh → clocks → UART (own loopback) → BT_EN (pin 85) low/high → EDL_PATCH_GETVER →
   0xfc48, the UART at 3.2 Mbit/s → patch configuration → msbtfw11.mbn → msnv11.bin (made fit)
   → logging off → HCI_Reset → hakios_bt_start()
```

`bluetoothd` decides its chip by the device type (`MGIsDeviceOfType`: an iPhone 11's Broadcom) and scans the way that
chip does, through Broadcom's multi-core scan commands `0xfe37`/`0xfe29`. The bridge carries them out as HCI's own
extended scan, `0x2041`/`0x2042`, and gives the controller's answers back under the vendor opcodes (`bt_translate`,
`bt_untranslate`); the controller's LE Extended Advertising Reports go to `bluetoothd` as they are. (Its debug settings
`EnableScanCore`/`LowPowerCoreScan`, which iOS 16.5's `bluetoothd` heeded, change nothing in iOS 27's, managed or not.)

## The device's name

As on an iPhone: Settings > General > About > Name calls `SetDeviceName()` (Preferences.framework), which asks
lockdownd (`lockdown_set_value`, `DeviceName`); lockdownd writes the system configuration's ComputerName, HostName and
LocalHostName; configd's PreferencesMonitor puts them in its store (`Setup:/System`); `bluetoothd`, which watches that
key, writes the radio's name again (`Write_Local_Name`, `0x0c13`, and the inquiry answer, `0x0c52`), and Settings'
Bluetooth pane says "discoverable as" it. The name is kept in `/var/preferences/SystemConfiguration/preferences.plist`
between boots.

- lockdownd has no Mach service, only its sockets, so `mkjobs.py --rest` never takes it: it is named in
  `root26-ios.sh`'s JOBS. Jobs live in the system image on the flash (`LAUNCHDAEMONS=$IOS/jobs26 mkimage26.py`), so
  a new one takes the image written again. Without lockdownd, About's Name changed nothing.
- configd shows the name only to a process with `com.apple.developer.device-information.user-assigned-device-name`
  (`bluetoothd`, lockdownd and Settings have it; iOS 16's device-name privacy): to anyone else `Setup:/System` is
  there with no value, and so is MobileGestalt's `UserAssignedDeviceName`. `net_test`, which names an unnamed device
  "iPhone", reads the preferences instead (it used to read the store, took every device for unnamed and wrote
  "iPhone" over the user's name at each boot).
- `devname_test [NAME]` (in `/redwood/bin`): sets the name as About does and reads it back from MobileGestalt,
  configd and the preferences, with both entitlements.

## Boot arguments

| Argument | |
| --- | --- |
| `bt=-1` | Reads and says: the pins, the clocks and their preset rates, the supplies in the command database. Nothing written. |
| `bt=1` | Powers the controller and reads its version; powered down at the run's end. |
| `bt=2` | All of it, and the controller handed to `bluetoothd`. |
| `bt_fw=0` | With `bt=2`: no firmware, the controller as its ROM runs. |
| `bt_baud=115200` | The UART left at the ROM's speed; by default it goes to 3.2 Mbit/s after the version (Linux's speed: the patch in 0.8 s, not 15). |
| `bt_nvm=N` | 1 (default) the NVM made fit; 2 the same with its deep sleep left; 0 no NVM. `bt_nvm_file=NAME`: another file of `fw/` in its place. For bisecting the NVM. |
| `bt_quirks=BITS` | What is answered or changed between `bluetoothd` and the controller (`hakios_bt_hci.h`). |
| `bt_trace=N` | The first N packets each way in the log: `>` to the controller, `<` from it, `=` answered here. |

`sysctl kern.hakios.bt_state`: 0 none, 1 coming up, 2 `bluetoothd`'s, 3 identified only, -1 failed.

## The firmware

The phone's own, from its Android: `adb shell cat /vendor/bt_firmware/image/msbtfw11.mbn` and `msnv11.bin` into
`firmware/redwood/fw/` (never published). The two digits are the ROM version's (`btqca.c`); the driver asks for the
ones the controller names.

As Linux's `btqca.c` sends them to a WCN6750: the patch configuration (`0xfc00`/`0x28`) first; the patch, an ELF file,
in segments of 243 bytes of which only the last is answered; 10 ms; the NVM, every segment answered; the controller's
own logging off (`0xfc17`); `HCI_Reset`. The NVM is changed as Linux changes it, for this host
(`bt_qca_nvm_fit`): tag 17's UART speed the host's (the phone's file says 3.2 Mbit/s), in-band sleep off; tag 27's deep
sleep off; tag 2 the address Darwin is given; and tag 161's first word without bit 17, as linux-firmware's
`msnv11.bin` for the same chip (the sc7280 boards, whose Wi-Fi is ath11k's as here) has it. With that bit, the
Wi-Fi of the same chip stopped hearing 5 GHz the moment it began to join while the patch ran, and never joined; found by
halves (`bt_nvm=0` joined; tags 153, 154, 161 as linux-firmware's joined; 161 alone; the bit alone).

## What the phone showed (and xnu-kernel-qcom's `bt_uart.c`, which this comes from, had not run into)

| Seen | What it was | Done |
| --- | --- | --- |
| no answer to the version, a `0x00` first | a break and a stray byte while the controller powers up | RX emptied after BT_EN; bytes before an event passed over |
| the version read wrong (ROM `0x124`) | a WCN3991-or-later's answer has one byte more before the version | `bt_qca_version_answer`: `edl->data + 1` |
| the wrapper's S AHB clock "off" | it is in hardware-controlled gating (`0x8000000a`) | a branch in HW_CTL counts as running |
| the first command after a restart of RX lost | a read started over one still being cancelled (`S_CMD_OVERRUN`) | the cancel waited for, aborted if need be |
| a stream of `0x02 ...` after the patch | the controller's log, ACL on handle `0x2edc` | whole packets read; the log left out, here and for `bluetoothd` |
| `0xfe` from the controller | Qualcomm's in-band sleep, which the patch speaks whatever the NVM says | its WAKE_IND answered with WAKE_ACK |
| Settings white once reopened | `bluetoothd` left at once (no controller), then waited for BlueTool, which waited for MobileGestalt's Wi-Fi vendor | the driver; BlueTool answered by the kernel's state |
| the Wi-Fi never joins once Bluetooth runs first | tag 161 bit 17 of the phone's NVM, which Android's Wi-Fi driver copes with and ath11k does not | cleared (above) |
| Settings finds nothing, no advertising reports | `bluetoothd` scans with Broadcom's multi-core commands, answered and never run | carried out as HCI's extended scan |
| `bluetoothd` aborts, `ByteStream_NumReadBytesAvail(*pBs) >= 4` | a vendor command answered with a status alone where its parser reads more | the lengths of every Broadcom vendor command's answer, read off `bluetoothd`'s code (below) |

### Vendor commands

`bluetoothd` sends a Broadcom chip ~150 vendor commands at its start and more when it scans. Each goes through
`OI_HCI_VendorCmd` (`bluetoothd+0x61e0c`) with its OCF, its parameters and the parser of its answer. The table in
`hakios_bt_hci.h` was made by reading every such call (OCF, first parameter byte, parser) and what each parser reads:
a status-only parser nothing more, `_BCM_ByteStreamEventParser` more than one byte (with one or none the command is
dropped and `bluetoothd` leaves, "VSC stall detected"), the others the sum of their `ByteStream_NumReadBytesAvail`
assertions.

## Not yet

- A device found in Settings and paired: the radio scans (LE extended reports from the devices around, an inquiry
  answered by none in pairing mode), but none nearby was pairable to see it to the end.
- Advertising: `bluetoothd` gives advertising sets random addresses (`0x2035`) before it makes them (`0x2036`), which
  the controller refuses as it should (`0x42`).
- (Not Bluetooth's: after the Wi-Fi is switched off and on in Control Center, `wifid`'s scans come back empty although
  the kernel's find the access points -- with `bt` off too.)
- The host's own in-band sleep (the controller is never told the host sleeps), and the controller powered down
  when Bluetooth is switched off.
- Who may talk to the controller: the kernel control is not privileged and the nodes are 0666 (`bluetoothd` runs as
  `mobile`).

## Tests

`tests/bt_test.c`: the version and segment answers as the phone sent them, the ELF patch's answers, the NVM made fit,
the vendor answers' lengths, the controller's log left out, the two queues.
