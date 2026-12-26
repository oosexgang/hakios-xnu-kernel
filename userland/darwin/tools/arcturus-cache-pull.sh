#!/usr/bin/env bash
# Metal's compiled shader stages off a running phone, for the next small image: no boot compiles them again.
#
#   userland/darwin/tools/arcturus-cache-pull.sh ADDRESS   the phone booted with rc.jobs.ssh (or any list that starts the
#                                              server), after it has drawn what the next boots should not wait for
#
# The window server keeps each stage it compiles in /private/var/db/darwin-metal-cache (DarwinMetalCA.m:
# HM_CACHE_DIR) or, where it may not make that, /var/tmp/darwin-metal-cache; either is empty again at the next
# boot. This copies them over SSH (scp -O, the key of ../ssh/ beside the repository) into $OBJ/metal-cache-seed,
# adding to what is there; root26-darwin.sh puts that into the small image as /darwin/share/darwin-metal-cache,
# where the plug-in looks after its own cache. A stage half written when it was copied is a .tmp and is left out.
set -e
[ -n "$1" ] || { sed -n '2,6p' "$0" >&2; exit 2; }
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=../userland/env.sh
source "$RN/userland/env.sh"
KEY=${SSH_KEY:-$(cd "$IOS_REPO/.." && pwd)/ssh/id_phone}
OUT=$OBJ/metal-cache-seed
NEW=$OUT.new
rm -rf "$NEW"
mkdir -p "$NEW" "$OUT"
# (the server is dropbear, whose scp speaks the old protocol: -O; the phone's host key is the same at every boot,
# made from ../ssh/ssh_host_ed25519_key)
# (the window server's -- mobile's -- directory inside HM_CACHE_DIR, which the image makes for all users to keep one
# each in (DarwinMetalCA.m: hm_shared_cache_parent); HM_CACHE_DIR itself as an older plug-in used it; or
# /var/tmp/darwin-metal-cache where the plug-in could not make either: whichever has them)
for dir in /private/var/db/arcturus-engine-cache/501 /private/var/db/arcturus-engine-cache /var/tmp/arcturus-engine-cache /private/var/db/darwin-metal-cache/501 /private/var/db/darwin-metal-cache /private/var/tmp/darwin-metal-cache; do
	scp -O -q -i "$KEY" -o StrictHostKeyChecking=accept-new "root@$1:$dir/*.stage" "$NEW/" 2> /dev/null && {
		scp -O -q -i "$KEY" -o StrictHostKeyChecking=accept-new "root@$1:$dir/*.kernel" "$NEW/" 2> /dev/null || true
		break
	}
done
stages=("$NEW"/*.stage)
n=0
[ -e "${stages[0]}" ] && n=${#stages[@]}
if [ "$n" -gt 0 ]; then
	gen=$(basename "${stages[0]}" | grep -o '^[0-9a-f]\{8\}-' || true)
	[ -n "$gen" ] && find "${OUT:?}" -maxdepth 1 \( -name '*.stage' -o -name '*.kernel' \) ! -name "$gen*" -delete
fi
cp "$NEW"/*.stage "$OUT/" 2> /dev/null || true
cp "$NEW"/*.kernel "$OUT/" 2> /dev/null || true
rm -rf "$NEW"
echo "arcturus-cache-pull: $n stages from the phone; $(ls "$OUT" | wc -l) in $OUT ($(du -sh "$OUT" | cut -f1)); root26-darwin.sh carries them"
