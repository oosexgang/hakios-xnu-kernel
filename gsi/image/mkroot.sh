#!/usr/bin/env bash
# Darwin gsi/image: the GSI's small image (root26-ios.apfs, /dev/md1, which the RAM disk's stage0 mounts on /darwin)
# from the phone's: its tree, with reims-vgpu's Metal plug-in (gsi/gpud/bundle.sh) where the system image looks for
# ours -- /System/Library/Extensions/DarwinMetal.bundle is a link to /darwin/lib/DarwinMetal.bundle.
#
#   gsi/image/mkroot.sh TREE PLUGIN|- OUT
#
# TREE: the small image's tree as userland/darwin/userland/root26-darwin.sh leaves it ($IOS/root26-darwin-tree; BOARD= SHARE=1 for a
# GSI: no phone's firmware in it, the GSI's hardware is Android's). PLUGIN: bundle.sh's reims-graphics; -: none, for an
# image whose darwin-gpud was built without reims-vgpu, or one without a GPU (files.list's darwin-gpud left out), whose
# CoreAnimation draws on the processors.
#
# ARCTURUS=FILE: Arcturus Engine's plug-in too (userland/darwin/userland/arcturus.sh), for the phone's Adreno through kgsl
# (osfmk/gsi/gsi_gpu.h, GSI_GPU_KIND_KGSL): a bundle within reims-vgpu's, lib/DarwinMetal.bundle/ArcturusEngine.bundle,
# which the kernel names to Metal where gpud's GPU is kgsl's (MiniIOMobileFramebuffer.cpp) -- the system image's one
# link leads to the outer bundle, the name to the inner. With it ARCTURUS_SEED=DIR (default: none): the stages the
# plug-in compiled, as userland/darwin/tools/arcturus-cache-pull.sh or gsi/image/cache-pull.sh leave them, baked into
# share/arcturus-engine-cache, where the plug-in looks after its own cache
# (userland/arcturus/metal/plugin/plugin.h: HM_CACHE_SEED): a first boot draws without compiling them --
# CoreAnimation's warm-up 10 s on redwood's GSI against 576 s with none. A stage is found only by the compiler that made
# it (userland/arcturus/compiler/compiler.cpp: kCacheBuild, a hash of what the compiler is made of, in the plug-in's strings): a seed whose BUILD (cache-pull.sh writes it) is another compiler's is refused.
#
# The empty data volume (etc/var-apfs.tmpl, which init writes the first time /private/var is kept: var_apfs=1) made
# again at the GSI's size: the phone's build sizes it for the board's darwin partition (8 GiB on the POCO X5 Pro), and
# the GSI's is the smallest file start.sh makes of DSU's userdata, VAR_MB -- the kernel grows the container to the
# file, as big as the userdata has room for, as it mounts it (bsd/miscfs/apfs/apfs_rw.c, rw_grow). VAR_MB= another size
# (start.sh's VAR_MB must say the same); MKAPFS= apfsprogs' mkapfs, if it is not on the PATH.
#
# A way in over Wi-Fi, as on the phone: the tree's SSH server (bin/dropbear, userland/darwin/userland/ssh.sh) started among the
# jobs where the tree has its keys (etc/ssh: authorized_keys, the keys let in as root, and the host key). SHARE=1: an
# image that is going to somebody else -- the tree's secrets left out, the keys of this machine's (no SSH then) and
# fw/network, the Wi-Fi network's name and passphrase (the GSI's Wi-Fi is Android's: start.sh's network file).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
die() { echo "mkroot.sh: $*" >&2; exit 1; }
[ $# -eq 3 ] || die "usage: mkroot.sh TREE PLUGIN OUT"
TREE=$1 PLUGIN=$2 OUT=$3
[ -d "$TREE/lib" ] || die "$TREE is not the small image's tree"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -a "$TREE" "$work/darwin"
# (the directory the tree's own paths say: /darwin, or that of a tree made before the image was mounted there, whose
# stage0 -- the RAM disk's and the system volume's -- mounts it where those paths lead)
root=$(sed -n 's|^/\([^/ ]*\)/lib/.*|\1|p' "$work/darwin/etc/inject.conf" | head -1)
root=${root:-darwin}
# The files of ours a new /private/var starts with (userland/userland/var, which the phone's build puts in the tree and
# in etc/var.skel) that a tree made before them lacks -- Location Services on (com.apple.locationd's
# LocationServicesEnabledIn8.0, mobile's: Settings' switch writes it there): put in, each with its line. init writes
# them only where the volume kept on the flash has none, so a choice made since stays.
src=$HERE/../../userland/userland/var
while read -r f; do
	grep -qF "$(printf '\t/private/var/%s\t' "$f")" "$work/darwin/etc/var.skel" && continue
	mkdir -p "$(dirname "$work/darwin/var/$f")"
	cp "$src/$f" "$work/darwin/var/$f"
	case $f in mobile/*) owner=501 ;; *) owner=0 ;; esac
	printf 'f\t644\t%s\t%s\t/private/var/%s\t/var/%s\n' $owner $owner "$f" "$f" >> "$work/darwin/etc/var.skel"
	echo "mkroot.sh: /private/var/$f put in (the tree has none)"
done < <(cd "$src" && find . -type f | sed 's|^\./||' | sort)
VAR_MB=${VAR_MB:-3072}
MKAPFS=${MKAPFS:-$(command -v mkapfs || true)}
[ -n "$MKAPFS" ] && [ -x "$MKAPFS" ] || die "no mkapfs (apfsprogs): the data volume's template cannot be made (MKAPFS=)"
python3 -I "$HERE/../../tools/apfs/mkvarapfs.py" "$work/darwin/etc/var-apfs.tmpl" $((VAR_MB * 256)) "$MKAPFS"
B=$work/darwin/lib/DarwinMetal.bundle
# (root26-darwin.sh's own Arcturus Engine, beside it, is the phones': the GSI's is the one within this bundle)
rm -rf "$B" "$work/darwin/lib/ArcturusEngine.bundle"
if [ "$PLUGIN" != - ]; then
	mkdir -p "$B"
	cp "$PLUGIN" "$B/reims-graphics"
	chmod 0755 "$B/reims-graphics"
	cp "$HERE/../gpud/DarwinMetal.plist" "$B/Info.plist"
elif [ -z "${ARCTURUS:-}" ]; then
	echo "mkroot.sh: no Metal plug-in: CoreAnimation on the processors"
fi
if [ -n "${GPU_PLUGIN:-}" ]; then
	[ -f "$GPU_PLUGIN" ] || die "GPU_PLUGIN=$GPU_PLUGIN is not a file"
	gpu_plist=${GPU_PLIST:-$HERE/../../../hxnu-rel/gpu/metal/Gpu.plist}
	[ -f "$gpu_plist" ] || die "GPU_PLIST=$gpu_plist is not a file"
	mkdir -p "$B/Gpu.bundle"
	cp "$GPU_PLUGIN" "$B/Gpu.bundle/Gpu"
	chmod 0755 "$B/Gpu.bundle/Gpu"
	cp "$gpu_plist" "$B/Gpu.bundle/Info.plist"
	grep -q '/private/var/db/gpu-cache$' "$work/darwin/etc/var.skel" 2> /dev/null ||
		printf 'd\t1777\t0\t0\t/private/var/db/gpu-cache\n' >> "$work/darwin/etc/var.skel"
	echo "mkroot.sh: Gpu in lib/DarwinMetal.bundle/Gpu.bundle"
fi
if [ -n "${ARCTURUS:-}" ]; then
	[ -f "$ARCTURUS" ] || die "ARCTURUS=$ARCTURUS is not a file"
	mkdir -p "$B/ArcturusEngine.bundle"
	cp "$ARCTURUS" "$B/ArcturusEngine.bundle/ArcturusEngine"
	chmod 0755 "$B/ArcturusEngine.bundle/ArcturusEngine"
	cp "$HERE/../../userland/arcturus/metal/ArcturusEngine.plist" "$B/ArcturusEngine.bundle/Info.plist"
	# the plug-in's cache of compiled stages, kept in /private/var (var.apfs): made at the first boot as the phone's is
	grep -q '/private/var/db/arcturus-engine-cache$' "$work/darwin/etc/var.skel" 2> /dev/null ||
		printf 'd\t1777\t0\t0\t/private/var/db/arcturus-engine-cache\n' >> "$work/darwin/etc/var.skel"
	seeded=0
	if [ -n "${ARCTURUS_SEED:-}" ]; then
		[ -d "$ARCTURUS_SEED" ] || die "ARCTURUS_SEED=$ARCTURUS_SEED is not a directory"
		mine=$(strings -n 24 "$ARCTURUS" | grep -x -E '[0-9a-f]{24}' || true)
		if [ -f "$ARCTURUS_SEED/BUILD" ] && [ "$(printf '%s\n' "$mine" | wc -l)" = 1 ] && [ -n "$mine" ]; then
			[ "$(cat "$ARCTURUS_SEED/BUILD")" = "$mine" ] ||
				die "ARCTURUS_SEED's stages are of compiler $(cat "$ARCTURUS_SEED/BUILD"), ARCTURUS's is $mine:" \
				    "pull them again (cache-pull.sh) after a boot of this one"
		fi
		mkdir -p "$work/darwin/share/arcturus-engine-cache"
		find "$ARCTURUS_SEED" -maxdepth 1 -type f \( -name '*.stage' -o -name '*.kernel' \) \
			-exec cp {} "$work/darwin/share/arcturus-engine-cache/" \;
		seeded=$(($(find "$work/darwin/share/arcturus-engine-cache" -type f | wc -l)))
	fi
	echo "mkroot.sh: Arcturus Engine in lib/DarwinMetal.bundle/ArcturusEngine.bundle, $seeded stages seeded"
fi
jobs=$work/darwin/etc/rc.jobs
job() { # LINE: put in before the list's first job that is waited for
	touch "$jobs"
	awk -v job="$1" '!done && !/^#/ && NF && !/&[ \t]*$/ { print job; done = 1 } { print } END { if (!done) print job }' \
		"$jobs" > "$work/rc.jobs" && cat "$work/rc.jobs" > "$jobs"
}
# The package manager's prefix made ready, as the phone's jobs do (userland/darwin/userland/root26-darwin.sh): init grafts the
# system image's /jb on /var/jb, and its prep.sh puts "firmware" and the cy+ packages into dpkg's database (what most
# packages depend on) and registers the prefix's applications, Sileo's among them. Without /jb the exec fails, nothing
# else.
if ! grep -q '/var/jb/prep.sh' "$jobs" 2> /dev/null; then
	job '/var/jb/bin/sh /var/jb/prep.sh &'
	echo "mkroot.sh: the package manager's prefix made ready (/var/jb/prep.sh) among the jobs"
fi
# PUBLIC=1: an image for everybody (GSI_IOS=phone): without the libraries for Apple's stores and its sign-in, which nothing
# injects unless root26-darwin.sh was asked to (GSI_STORE=1 explicitly opts into shipping Store + AuthStore + Sign-In)
if [ "${PUBLIC:-0}" = 1 ] && [ "${GSI_STORE:-0}" != 1 ]; then
	left="fairplay store mescal kc authstore"
	if [ "${AUTHSTORE:-0}" = 1 ]; then
		left="fairplay store mescal kc"
		echo "mkroot.sh: PUBLIC=1 with AUTHSTORE=1: AuthStore is IN this image, which is for your own phone and not to be uploaded"
	fi
	for f in $left; do
		! grep -q "libdarwin-$f\.dylib" "$work/darwin/etc/inject.conf" || die "PUBLIC=1, and libdarwin-$f.dylib is injected (STOREFRONT, SIGNIN, AUTHSTORE)"
		rm -f "$work/darwin/lib/libdarwin-$f.dylib"
	done
	if [ "${AUTHSTORE:-0}" != 1 ]; then
		rm -f "$work/darwin/bin/darwin-anisetted" "$work/darwin/LaunchDaemons/org.hackios.anisetted.plist"
		echo "mkroot.sh: PUBLIC=1: nothing for Apple's stores or its sign-in"
	fi
elif [ "${GSI_STORE:-0}" = 1 ]; then
	echo "mkroot.sh: GSI_STORE=1: Storefront + AuthStore + Sign-In libraries kept in this image"
fi
if [ "${SHARE:-0}" = 1 ]; then
	rm -rf "$work/darwin/etc/ssh" "$work/darwin"/fw/network*
	echo "mkroot.sh: SHARE=1: no keys of this machine's, no Wi-Fi network"
fi
# (the SSH server: ssh root@ADDRESS, the address the phone's Wi-Fi gave Darwin; keys only, scp with -O)
if [ -x "$work/darwin/bin/dropbear" ] && [ -f "$work/darwin/etc/ssh/dropbear_ed25519_host_key" ] &&
    [ -f "$work/darwin/etc/ssh/authorized_keys" ] && ! grep -q '/bin/dropbear' "$jobs" 2> /dev/null; then
	job "/$root/bin/dropbear -F -E -s -p 22 -r /$root/etc/ssh/dropbear_ed25519_host_key -D /$root/etc/ssh &"
	echo "mkroot.sh: the SSH server, dropbear, among the jobs (the tree's keys)"
fi
plain=()
[ -n "$(ls -A "$work/darwin/fw" 2> /dev/null)" ] && plain=(--plain fw)
python3 -I "$HERE/../../tools/apfs/mkapfs.py" -z ${plain[0]+"${plain[@]}"} -o "$OUT" darwin="$work/darwin" | tail -1
