# sapd: build the on-device SAP signer on Linux

`main.go` is the HakiOS service. Its signing engine comes from
[ipatool v2.7.0](https://github.com/majd/ipatool/tree/v2.7.0); the build places the service
inside a temporary copy of that Go module so it can import `internal/sap`. Unicorn 2.1.4
runs the x86 code on arm64. The build checks the Unicorn archive against its SHA-256 and
applies ipatool's iOS patch before compiling the static library.

From the repository root on Linux, with Go 1.25 or newer, Clang/LLVM (including llvm-ar,
llvm-ranlib and llvm-install-name-tool), CMake, Ninja, curl, patch, ldid, an iPhoneOS 16.5
SDK and cctools ld64:

```sh
export SDK="$THEOS/sdks/iPhoneOS16.5.sdk"
export LD64="$THEOS/toolchain/linux/iphone/bin/ld"
export SAPD_DIR="$HOME/hakios-build/sapd"
tools/sapd/build-ios.sh "$SAPD_DIR"
file "$SAPD_DIR/sapd-ios"       # Mach-O 64-bit arm64 executable
```

Choose an output directory that does not yet exist. The first build needs network access.
ipatool reads and validates `CommerceKit`, `CommerceCore`, `CoreFP` and `CoreFP.icxs` in
`${XDG_CACHE_HOME:-$HOME/.cache}/ipatool/sap/apple-assets-v2`. If missing or invalid, it
extracts the bundle from Apple's software update on the build machine. The only outputs are
`sapd-ios` and `sap-cache/apple-assets-v2/` under `SAPD_DIR`. Keep these local; neither SDK
nor Apple cache is part of this repository. For a cached Unicorn source archive, set
`UNICORN_TARBALL` to its absolute path; the checksum is still checked.

## Include it in a phone build

### App Store catalog

With your usual board, IPSW and Metal settings, run the ramdisk build from the
repository root. This is the `STORE_CONF` profile used for the catalog on iOS 27:

```sh
STOREFRONT=1 \
STORE_CONF='HAKIOS_MAKE_TYPES=1;HAKIOS_FAKE_MEDIA_TOKEN=1;HAKIOS_NO_APPSSO=1;HAKIOS_FIX_ICONS=1' \
bash darwin/userland/root26-darwin.sh
```

`STOREFRONT=1` adds the `sapd` boot job. It does not enable these four switches by default.
They cover different parts of the storefront: account type creation (`MAKE_TYPES`), media
token handling for the Today feed (`FAKE_MEDIA_TOKEN`), AppSSO request handling (`NO_APPSSO`)
and catalog icons (`FIX_ICONS`). They describe the tested catalog setup, not requirements for
the signer itself. `HAKIOS_HOST` is not needed for the on-device signer.

The build splits `STORE_CONF` at semicolons. On the phone, `cat /var/hakios-store.conf`
should show one setting per line. After editing the file, restart the affected processes:
each reads it once.

Pass the exported `SAPD_DIR` to `darwin/tools/mkimage26.py` when building the **system image**.
Its log should say `sapd + SAP cache placed at /usr/local/sapd`. Both images are needed:
the executable and read-only assets live on flash, the boot job in the ramdisk.

After boot, `/var/sapd.log` should show `listening on 127.0.0.1:8099`. Once Wi-Fi is up,
look for `signer ready` or a successful sign request. The client contacts `/sign` over
loopback; the engine still needs network access for Apple's setup handshake. If the log is
missing, check the boot job and `/usr/local/sapd` first; if setup fails, check Wi-Fi and
the four files under `/usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/`.
