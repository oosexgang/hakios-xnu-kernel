#!/usr/bin/env bash
# Build HackiOS AuthStore daemon (darwin-anisetted) & compat library (libdarwin-authstore.dylib)
# Copyright (c) 2026 hacki-oss-distributions. All rights reserved.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../../../.." && pwd)
# shellcheck source=../../../userland/darwin/userland/env.sh
source "$REPO/userland/darwin/userland/env.sh"

OUT=${1:-${OBJ:?OBJ or OUT arg required}}
mkdir -p "$OUT"
DEPS_SRC=${AUTH_DEPS_SRC:-$HOME/darwin_kernel/downloads/auth-deps}
DEPS_OUT=${AUTH_DEPS_OUT:-$DEPS_SRC/out}

ARCH_FLAGS="-arch arm64e -mios-version-min=16.0"
if [ "${DARWIN_LLD:-0}" = 1 ]; then
	ARCH_FLAGS="-arch arm64 -Xclang -target-feature -Xclang +pauth -mios-version-min=16.0"
fi

if [ -d "$DEPS_SRC/mbedtls-3.6.2" ] && [ -d "$DEPS_SRC/apple-auth" ]; then
	python3 "$HERE/build_deps.py" \
		--deps-src "$DEPS_SRC" \
		--out "$DEPS_OUT" \
		--cc xnu-clang \
		--cxx xnu-clang++ \
		--libtool "${LIBTOOL:-libtool}" \
		--sdk "$SDK" \
		--arch-flags "$ARCH_FLAGS"
fi

LD_OPT=()
[ -x "${DARWIN_LD:-}" ] && LD_OPT=("--ld-path=$DARWIN_LD")
[ "${DARWIN_LLD:-0}" = 1 ] && LD_OPT+=("-Wl,-fixup_chains")

# 1. Build libdarwin-authstore.dylib (injectable into Apple auth/icloud/store daemons & apps)
xnu-clang++ $ARCH_FLAGS -isysroot "$SDK" "${LD_OPT[@]}" \
	-dynamiclib -install_name /darwin/lib/libdarwin-authstore.dylib \
	-Wl,-undefined,dynamic_lookup \
	-fobjc-arc -std=c++20 -O2 -Wall -Wextra \
	-I"$HERE" \
	-o "$OUT/libdarwin-authstore.dylib" \
	"$HERE/compat_main.mm" \
	"$HERE/compat_keychain_mad.mm" \
	"$HERE/compat_authkit_icloud.mm" \
	"$HERE/compat_store_fairplay.mm" \
	"$HERE/compat_installd_daemons.mm" \
	-framework Foundation -framework Security -lobjc

pac_strip "$OUT/libdarwin-authstore.dylib"
"$LDID" -Cadhoc "$OUT/libdarwin-authstore.dylib"

# 2. Build darwin-anisetted (on-device ADI / Store MD / KBSYNC / FairPlay daemon)
if [ -f "$DEPS_OUT/lib/libapple_auth_adi.a" ] && [ -f "$DEPS_OUT/lib/libmbedcrypto.a" ]; then
	xnu-clang $ARCH_FLAGS -isysroot "$SDK" -O2 -Wall -Wextra \
		-DHACKIOS_USE_MBEDTLS=1 \
		-I"$HERE" -I"$DEPS_OUT/include" \
		-c "$HERE/fpdec.c" -o "$OUT/fpdec.o"

	xnu-clang++ $ARCH_FLAGS -isysroot "$SDK" "${LD_OPT[@]}" \
		-fobjc-arc -std=c++20 -O2 -Wall -Wextra \
		-DHACKIOS_USE_MBEDTLS=1 \
		-I"$HERE" -I"$DEPS_OUT/include" \
		-o "$OUT/darwin-anisetted" \
		"$HERE/darwin_anisetted.mm" \
		"$OUT/fpdec.o" \
		"$DEPS_OUT/lib/libapple_auth_adi.a" \
		"$DEPS_OUT/lib/libmbedcrypto.a" \
		-framework Foundation -framework Security -lobjc

	pac_strip "$OUT/darwin-anisetted"
	"$LDID" -Cadhoc "-S$HERE/anisetted_entitlements.plist" "$OUT/darwin-anisetted"
	rm -f "$OUT/fpdec.o"
	echo "authstore: built libdarwin-authstore.dylib and darwin-anisetted in $OUT"
else
	echo "authstore: built libdarwin-authstore.dylib in $OUT (ADI deps missing at $DEPS_OUT)"
fi
