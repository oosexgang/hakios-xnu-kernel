#!/bin/sh
# Build the on-device signer on Linux, outside both source trees.
set -eu
src=$(cd "$(dirname "$0")" && pwd)
. "$src/../../scripts/compat.sh"
: "${SDK:?set SDK to the absolute path of the iPhoneOS16.5 SDK}"
: "${LD64:?set LD64 to the absolute path of the cctools linker}"
out=${1:?usage: build-ios.sh NEW-OUTPUT-DIRECTORY}
test -d "$SDK/System/Library/Frameworks" && test -x "$LD64" || { echo 'check SDK and LD64' >&2; exit 1; }
cache=${XDG_CACHE_HOME:-$HOME/.cache}
test ! -e "$out" || { echo "$out already exists" >&2; exit 1; }
mkdir -p "$(dirname "$out")"
out=$(cd "$(dirname "$out")" && pwd)/$(basename "$out")
stage=$(mktemp -d "$(dirname "$out")/.sapd.XXXXXX")
work=$(mktemp -d)
trap 'rm -rf "$work" "$stage"' EXIT
cd "$work"
module=github.com/majd/ipatool/v2@v2.7.0
go mod download "$module"
cp -R "$(go env GOMODCACHE)/$module" ipatool
chmod -R u+w ipatool
mkdir ipatool/cmd/sapd
cp "$src/main.go" ipatool/cmd/sapd/
mkdir ipatool/cmd/sap-assets
cp "$src/cache.go.in" ipatool/cmd/sap-assets/main.go
# ipatool validates all four files and obtains any missing bundle from Apple's update.
(cd ipatool && XDG_CACHE_HOME="$cache" go run ./cmd/sap-assets)

archive=${UNICORN_TARBALL:-$work/unicorn.tar.gz}
if [ -z "${UNICORN_TARBALL:-}" ]; then
    curl -fL --retry 3 https://github.com/unicorn-engine/unicorn/archive/refs/tags/2.1.4.tar.gz -o "$archive"
fi
echo "ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4  $archive" | sha256sum -c -
tar -xzf "$archive"
patch -d unicorn-2.1.4 -p1 < ipatool/tools/patches/unicorn-ios.patch

# Unicorn's configure invokes the compiler directly, without CMake's flags.
export SDK LD64
for cc in clang clang++; do
    cat > "$cc" <<EOF
#!/bin/sh
exec /usr/bin/$cc -target arm64-apple-ios16.5 -isysroot "\$SDK" -Qunused-arguments --ld-path="\$LD64" "\$@"
EOF
    chmod +x "$cc"
done
cmake -S unicorn-2.1.4 -B build -G Ninja -DCMAKE_SYSTEM_NAME=Darwin -DCMAKE_SYSTEM_PROCESSOR=arm64 \
    -DCMAKE_OSX_SYSROOT="$SDK" -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=16.5 \
    -DCMAKE_C_COMPILER="$work/clang" -DCMAKE_CXX_COMPILER="$work/clang++" \
    -DCMAKE_AR=/usr/bin/llvm-ar -DCMAKE_RANLIB=/usr/bin/llvm-ranlib -DCMAKE_INSTALL_NAME_TOOL=/usr/bin/llvm-install-name-tool \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DUNICORN_ARCH=x86 -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF
cmake --build build --parallel "${JOBS:-$(nproc)}"
cd ipatool
CGO_ENABLED=1 GOOS=ios GOARCH=arm64 CC="$work/clang" \
    CGO_LDFLAGS="-Wl,-force_load,$work/build/libunicorn.a -Wl,-export_dynamic -framework CoreFoundation -framework IOKit" \
    go build -trimpath -ldflags='-s -w' -o "$stage/sapd-ios" ./cmd/sapd
ldid -S"$src/sapd-ent.plist" "$stage/sapd-ios"
mkdir -p "$stage/sap-cache/apple-assets-v2"
for file in CommerceKit CommerceCore CoreFP CoreFP.icxs; do
    cp "$cache/ipatool/sap/apple-assets-v2/$file" "$stage/sap-cache/apple-assets-v2/"
done
mv -T "$stage" "$out"
echo "SAPD_DIR=$out"
