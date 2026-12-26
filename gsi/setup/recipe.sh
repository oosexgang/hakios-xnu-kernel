#!/usr/bin/env bash
# The recipe and its sums, which darwin-setup makes iOS's system volume by on the phone (doc/gsi/setup.md):
#
#   gsi/setup/recipe.sh TREE IPSW WORK OUT
#
# TREE: mkimage26.py --prune --metal --tree. IPSW: Apple's file, and IOS=DIR what unpack.sh unpacked of it, which TREE has
# hard links into. WORK: a directory for 30 GB while this runs. OUT: gets recipe and sums. IPSW_URL=, IPSW_NAME=: where
# Apple has it, and what it is called; GSI_FIPS: SETUP/build.config.gsi's.
#
# The keys of the IPSW's images are asked of Apple's server, as the phone will do. The volume is made here once, by the
# phone's own program out of the recipe, for its sums.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
[ $# = 4 ] || { sed -n '4p' "${BASH_SOURCE[0]}" >&2; exit 1; }
TREE=$1 IPSW=$2 WORK=$3 OUT=$4
: "${IOS:?}" "${IPSW_URL:?}" "${IPSW_NAME:?}" "${GSI_FIPS:?}"
mkdir -p "$WORK/host" "$OUT"
H=$(cd "$WORK/host" && pwd)
"$HERE/build.sh" host "$H/darwin-setup"
"$ROOT/tools/apfs/build-tool.sh" "$H/apfs-map" "$HERE/apfs-map.c"
javac --release 11 -Xlint:-options -d "$H" "$HERE/fetch/Fetch.java"
export DARWIN_FETCH="java -cp $H darwin.Fetch"

# the four members: the system, its cryptex, the applications', and the device tree
"$H/darwin-setup" list "$IPSW" > "$WORK/list"
python3 -I - "$IOS/BuildManifest.plist" "$WORK/list" > "$WORK/members" << 'PY'
import plistlib
import sys
with open(sys.argv[1], 'rb') as f:
    manifest = plistlib.load(f)['BuildIdentities'][0]['Manifest']
with open(sys.argv[2], encoding='utf-8') as f:
    size = {name: n for n, _, name in (line.split(None, 2) for line in f.read().splitlines())}
for what in 'OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS', 'DeviceTree':
    path = manifest[what]['Info']['Path']
    path = path if path in size else path + '.aea'
    print(path, 2 if what == 'DeviceTree' else 0 if path.endswith('.aea') else 1, size[path])
PY
for name in os sys app dt.im4p; do
	read -r member kind _ <&3
	file=$WORK/$name
	[ "$name" = dt.im4p ] || file=$file.dmg
	if [ "$kind" = 0 ]; then
		"$H/darwin-setup" decrypt "$IPSW" "$member" "$file"
	else
		unzip -p "$IPSW" "$member" > "$file"
	fi
	[ "$name" = dt.im4p ] || "$H/apfs-map" "$file" > "$WORK/$name.map"
done 3< "$WORK/members"
python3 "$HERE/recipe.py" "$TREE" "$WORK" "$OUT/recipe"
rm -f "$WORK/os.dmg" "$WORK/sys.dmg" "$WORK/app.dmg"
"$H/darwin-setup" sums "$OUT/recipe" "$OUT/sums" "$IPSW" "$WORK/volume" > /dev/null
