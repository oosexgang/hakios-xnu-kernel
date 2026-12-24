# sapd: the App Store's signature, made on the phone

Some requests of Apple's media services carry an `X-Apple-ActionSignature` header: the App Store's
storefront token and its amp-api catalog pages (Today among them), Weather's forecasts, and the token
WeatherKit asks for to show the weather badge in Maps. AppleMediaServices (AMS) makes that header with
FairPlay SAP, which Apple calls Mescal. On this phone that path cannot work: Apple's own CoreFP fails
(`-42184`, `SAPInit` `-42605`) and `fairplayd` does not serve. Without the header Apple sends back
nothing useful, so the App Store stays empty and Weather shows no data.

`sapd` makes the signature instead. It is a small HTTP service around the SAP engine of
[ipatool](https://github.com/majd/ipatool) v2.7.0. The engine runs the x86-64 CoreFP from a macOS
update in the [Unicorn](https://www.unicorn-engine.org/) emulator, which translates it to arm64 while
it runs. It does SAP's setup handshake with Apple once, and from then on signs whatever it is given.
The signature comes from Apple's software, not from a Secure Enclave, so this phone can make one that
Apple accepts. Signing does not sign anybody in: the catalog is browsed without an Apple ID.

```
App Store, Weather, store daemons (AMS)
  |  libdarwin-mescal.dylib (userland/components/apple-id/src/inject_mescal.m) replaces AMS's Mescal signing
  v
POST http://127.0.0.1:8099/sign      body: the bytes AMS wants signed
  v
sapd, on the phone                    once: certificate from s.mzstatic.com, setup at fpinit.itunes.apple.com
  |
  v  the signature, which AMS puts into X-Apple-ActionSignature; the request then goes to Apple as usual
```

The library replaces `-[AMSMescalSession signData:bag:error:]`, `+[AMSMescal
signaturePromiseFromData:type:bag:]` and `-[AMSMescalFairPlay signData:error:]`. When sapd does not
answer, each of them falls back to the phone's own path, which fails as it did before. sapd listens on
the loopback address only and is not meant to be reached from another machine.

## Where it comes from

There is no ready-made sapd to download, and none should be published: what the build produces
contains Apple's code (CoreFP and three frameworks from a macOS update). You build it yourself from
four pinned sources:

| Piece | Where it comes from | Pinned by |
| --- | --- | --- |
| The service, `main.go` | This directory | The repository |
| The SAP engine | The Go module `github.com/majd/ipatool/v2@v2.7.0`: its `internal/sap` package and its Unicorn patch for iOS, `unicorn-ios.patch` | The version, through Go's checksum database |
| Unicorn 2.1.4 | The release archive on GitHub (`UNICORN_TARBALL` for a copy you already have) | Its SHA-256 in `build-ios.sh` |
| `CommerceKit`, `CommerceCore`, `CoreFP`, `CoreFP.icxs` | Apple's OS X 10.9 update package on `swcdn.apple.com`. ipatool reads only the byte ranges it needs, not the whole package | ipatool's own checks |

Go lets only the ipatool module itself import `internal/sap`, so the build copies the module into a
temporary directory and adds the service to it as `cmd/sapd`. Nothing from ipatool is kept in this
repository.

## What the build needs

On Linux:
- Go 1.25 or newer (ipatool's `go.mod`);
- `clang`, `clang++`, `llvm-ar`, `llvm-ranlib` and `llvm-install-name-tool` in `/usr/bin` (the script
  calls them by that path);
- CMake, Ninja, curl, patch and `ldid`;
- the iPhoneOS 16.5 SDK and cctools `ld64`, both from [theos](https://theos.dev) on Linux
  (`$THEOS/sdks/iPhoneOS16.5.sdk`, `$THEOS/toolchain/linux/iphone/bin/ld`). `userland/darwin/userland/env.sh`
  uses the same two;
- network access the first time, for the Go module, Unicorn and Apple's package.

## Build

From the repository root:

```sh
export SDK="$THEOS/sdks/iPhoneOS16.5.sdk"
export LD64="$THEOS/toolchain/linux/iphone/bin/ld"
export SAPD_DIR="$HOME/darwin-build/sapd"     # a directory that does not exist yet
tools/sapd/build-ios.sh "$SAPD_DIR"
file "$SAPD_DIR/sapd-ios"                     # Mach-O 64-bit arm64 executable
```

`build-ios.sh` does the following:
1. downloads ipatool v2.7.0 through the Go module proxy, copies it to a temporary directory and adds
   `main.go` to it as `cmd/sapd`;
2. has ipatool load the four Apple files into
   `${XDG_CACHE_HOME:-$HOME/.cache}/ipatool/sap/apple-assets-v2`. Files already there are checked,
   missing or bad ones are fetched again;
3. downloads Unicorn 2.1.4, checks its SHA-256 and applies ipatool's iOS patch. Under the patch the
   emulator's code buffer is switched between writable and executable instead of using `MAP_JIT`. The
   script then builds Unicorn as a static arm64 library for the x86 target;
4. builds sapd for `ios/arm64` with cgo. Unicorn is linked in whole and its symbols are exported,
   because the engine finds `uc_*` at run time through `dlsym`;
5. signs sapd with `ldid` and `sapd-ent.plist`. `dynamic-codesigning` is for the emulator's generated
   code, `get-task-allow` and `no-container` let it run as a plain program;
6. moves the result into `SAPD_DIR` only if every step succeeded.

`JOBS=N` limits how many compiles run at once (by default, one per CPU). If Go's caches and the Apple
files are already there, a repeat build takes about 15 seconds. The first build spends most of its
time on downloads and on Go's first compile. The result is about 45 MB:

```
$SAPD_DIR/sapd-ios                       the signer, about 9 MB
$SAPD_DIR/sap-cache/apple-assets-v2/     CommerceKit  CommerceCore  CoreFP  CoreFP.icxs   (37 MB)
```

Keep it on your machine. The SDK, Apple's files and the build output do not belong in a repository.

## Into the phone's images

sapd and its files are too big for the RAM disk. The loader takes the kernel and the RAM disk in one
download of at most 62 MB, and the RAM disk alone nearly fills it. So the program and its files go
into the system image on flash, and the RAM disk holds only the job that starts sapd.

**System image.** Pass `SAPD_DIR` to `mkimage26.py` along with the arguments you usually give it, for
example:

```sh
SAPD_DIR="$SAPD_DIR" LAUNCHDAEMONS="$DARWIN_FW/jobs26" WORK="$DARWIN_FW/image-tree" \
    python3 userland/darwin/tools/mkimage26.py --prune --metal "$DARWIN_FW/system27.apfs"
```

Its output should include `mkimage26: sapd + SAP cache placed at /usr/local/sapd`. On the phone this
gives `/usr/local/sapd` and the four files in
`/usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/`, all read-only, which is all sapd
needs. If `SAPD_DIR` is set but has no `sapd-ios` or `sap-cache`, the tool prints `sapd left out` and
builds the image without it. If `SAPD_DIR` is not set, it prints nothing about sapd.

**RAM disk.** With `STOREFRONT=1`, `userland/darwin/userland/root26-darwin.sh` adds the boot job `/usr/local/sapd
>> /var/sapd.log &`. It also adds the signing library to a fixed list of processes: the App Store and
its daemons, the media apps, Weather and WeatherKit's token service. The library hooks only the
processes that have the AMS Mescal classes and does nothing in the others. The boot job runner is not a shell and always sets `HOME=/var/mobile`. sapd therefore sets its own `HOME` to
`sapd-home`, next to its own file, so it can find its asset files.

### App Store catalog

The catalog on Darwin 27 was checked with this RAM disk, together with the board, IPSW and Metal
settings you already use:

```sh
STOREFRONT=1 \
STORE_PROCS="amsaccountsd AppStore accountsd jetpackassetd" \
STORE_CONF='DARWIN_MAKE_TYPES=1;DARWIN_FAKE_MEDIA_TOKEN=1;DARWIN_NO_APPSSO=1;DARWIN_FIX_ICONS=1' \
bash userland/darwin/userland/root26-darwin.sh
```

| Variable for `root26-darwin.sh` | What it does |
| --- | --- |
| `STOREFRONT=1` | The signing library in the processes that sign, the store library (`userland/components/apple-id/src/inject_store.c`) in `STORE_PROCS`, a stand-in for `fairplayd.H2` so that FairPlay calls fail fast instead of hanging, and sapd's boot job. |
| `STORE_PROCS="…"` | The processes that get the store library. The default is `appstored amsaccountsd AppStore accountsd`. The Today feed also needs `jetpackassetd`, because that process fetches the packs that draw it. |
| `STORE_CONF="K=V;…"` | The store library's switches. The script splits them at the semicolons and writes them one per line to `/var/darwin-store.conf`. |
| `STORE_FROM_VAR=1` | The store library goes in `/var/darwin` instead of `/darwin/lib`, so you can replace it over SSH between two launches of the App Store. The code is the same either way. |
| `SIGNIN=1` | The keychain library for Apple ID sign-in (`akd`, `accountsd`). The catalog does not need it. |

The switches the catalog uses:

| Switch | Why it is needed |
| --- | --- |
| `DARWIN_MAKE_TYPES=1` | accountsd builds its default content: 55 account types, the iTunes Store among them. This phone has never had them, and without them AMS has no account and no client is allowed one. |
| `DARWIN_FAKE_MEDIA_TOKEN=1` | Today asks for a media token before it builds any request. With no Apple ID and no Secure Enclave that request fails, and the page is never asked for. The library answers with a token it makes up, and the request goes out. |
| `DARWIN_NO_APPSSO=1` | CFNetwork's AppSSO check fails here (`-1000`), and jetpackassetd then never fetches the Today packs. The library tells every request in the processes it is loaded into to skip that check. |
| `DARWIN_FIX_ICONS=1` | amp-api sometimes answers with a placeholder `iconArtwork` next to a real `artwork`. The library points the placeholder at the real picture, so the lists show icons. |
| `DARWIN_HOST=ADDRESS` | Not needed. It names a computer running debugging helpers, which are not in this repository: a log sink on port 8100, a proxy on 8101 (with `DARWIN_PROXY_HOSTS=1`) and an SNI pipe on 8443. If it is not set, all three are off and every request goes straight out. sapd never uses it. |

Each process reads `/var/darwin-store.conf` only once. After you change the file, kill the processes
that use it. launchd starts the daemons again with the new settings, and the App Store reads them the
next time you open it.

## Check it on the phone

`/var/sapd.log`:

```
sapd: listening on 127.0.0.1:8099        right after boot
sapd: signer ready                       once Wi-Fi is up and the setup handshake has finished
sign(47 bytes) -> signature 485 bytes    one line per signature asked for
```

Before Wi-Fi connects, sapd may log `warning: initial signer setup failed (will retry on first
request)`. This is normal: the first `/sign` request sets the signer up again. In the boot log, the
signing library adds lines like `darwin: mescal: … -> sapd … bytes`. The App Store then opens on Today
with its stories, and Weather shows the forecast.

## When it does not work

| What you see | What to check |
| --- | --- |
| There is no `/var/sapd.log` | The RAM disk was built without `STOREFRONT=1`, so there is no boot job. Or the system image was built without `SAPD_DIR`: then there is no `/usr/local/sapd`, the boot job fails without a message, and the store falls back to the phone's own path. |
| `listening`, but no `signer ready`, and `sign(…) failed` lines | Whether the phone can reach `s.mzstatic.com` and `fpinit.itunes.apple.com`, and whether the four files are in `/usr/local/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/`. |
| `darwin: mescal: … sapd gave nothing, falling back` | sapd is not running or does not answer on `127.0.0.1:8099`. |
| Signatures are made, but the App Store stays on Loading or Today is empty | `STORE_PROCS` and the switches above, and the contents of `/var/darwin-store.conf` on the phone. |
| Apple answers 429 after many App Store restarts in a row | Apple's rate limit. Wait about 15 minutes. |
