#!/usr/bin/env python3
"""The Darwin 26/27 system image (APFS container 'System'), arm64e code made runnable on a phone's
ARMv8.2 cores: every arm64e Mach-O goes through pacstrip and the dyld shared cache is taken
from dyld-strip.

usage: [IOS=DIR] [WALLPAPER=COLOUR] [METAL=1] mkimage26.py [--full | --whole | --ram | --prune | --min] [--stage0] [--metal] OUT.apfs

  --full  (default) uncut iOS from $IOS/rootfs + cryptexes, preserving Apple's stock /sbin/launchd,
          LaunchDaemons, LaunchAngels, System/Library/xpc/launchd.plist, localizations, frameworks,
          fonts, and apps; stages hardware-bridge dylibs under /usr/lib/darwin and /etc/darwin-inject.conf
          for in-kernel early boot (bsd/dev/board/core/early_boot.c)
  --whole all of iOS, for the phone's storage, but for the setup assistant (Setup.app). Apple's /sbin/launchd is process 1,
          and nothing of the port's is in it, as with --ram
  --ram   Apple's system for a phone's memory: Apple's /sbin/launchd as process 1, every job of Apple's, every program and
          library but the big applications', and of the data what is small or drawn with; the rest is written down in
          OUT.left-out.txt. Nothing of the port's is in it but the mount point /darwin and links into it; the kernel
          mounts that volume and makes /private/var (boot-args darwin_vol=md1 var_apfs=ramfs), and the job list there is
          stockjobs.py's
  --prune RAM-budget pruned system via select-system.py + pruned() + .loctable/emoji trimming, with
          stage0 as /sbin/launchd unless --stock-init is passed
  --tree  (with one of the others) stop at the tree, no image made of it: what gsi/setup/recipe.py writes the phone's own
          recipe from. The string tables and the emoji font stay whole, so that they are files of the IPSW as they are,
          and the shared cache is left out: the recipe has it from the cryptex
  --min   only what proves user space runs: launchd, dyld, cache, /bin and /usr/bin

PACSTRIP=FILE: pacstrip binary (default tools/arm64/pacstrip).
"""
import importlib.util
import os
import plistlib
import re
import shutil
import struct
import subprocess
import uuid
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
I = os.environ.get('IOS') or os.environ.get('DARWIN_FW') or os.path.join(os.path.dirname(REPO), 'ios27')  # the unpacked IPSW
ROOT = os.path.realpath(I + '/rootfs')           # (a link to it as well: device_target() knows the real path)
CACHE = I + '/dyld-strip'
OBJ = os.environ.get('OBJ') or I + '/obj'           # what userland/darwin/userland/root26-darwin.sh built: stage0
APFS = REPO + '/tools/apfs/mkapfs.py'
PACSTRIP = os.environ.get('PACSTRIP') or REPO + '/tools/arm64/pacstrip'    # (userland/darwin/userland/env.sh builds it)
WORK = os.environ.get("WORK", I + "/image-tree")
CACHE_DIR = 'System/Cryptexes/OS/System/Library/Caches/com.apple.dyld'
# ipsw's address-to-symbol caches (ipsw macho a2s, ipsw dyld a2s), which it leaves beside the binary it was asked
# about: not Darwin's, and never for the phone
A2S = '.a2s'
IMAGE_ROOT = 'darwin'                            # where stage0 mounts the small image
STAGE0 = os.environ.get('STAGE0') or OBJ + '/stage0'


def stage0_root(path=STAGE0):
    """The directory the stage0 at path mounts the small image on: the one it runs init from
    ("/NAME/sbin/init" in it). A stage0 built from an older tree may say another name than IMAGE_ROOT;
    the system volume then gives that name as a link to IMAGE_ROOT, so it mounts the image there and its
    paths lead there."""
    try:
        with open(path, 'rb') as f:
            found = re.search(rb'\x00/([A-Za-z0-9_.-]+)/sbin/init\x00', f.read())
    except OSError:
        return IMAGE_ROOT
    return found.group(1).decode() if found else IMAGE_ROOT

MIN_FILES = ['usr/lib/dyld', 'sbin/launchd', 'bin/ps', 'bin/df', 'usr/bin/uname', 'usr/bin/sw_vers',
             'usr/bin/id', 'usr/bin/true', 'usr/sbin/sysctl', 'usr/libexec/xpcproxy',
             'System/Library/CoreServices/SystemVersion.plist']


# Only the apps that cannot work here or must not run are left out; the --metal image goes to the flash, which
# has no 4 GiB download limit, so the user apps that merely take space (Maps, Music, Books, Podcasts, News,
# AppleTV, Freeform, Journal, Fitness, Games) are KEPT and registered (uicache -a at boot, root26-ios.sh).
# Still pruned: Bridge (Apple Watch companion), SOSBuddy and Diagnostics (no cellular/field diagnostics),
# SequoiaTranslator (Translate), ContinuityCaptureShieldUI. Setup (the setup assistant, "Hello") is kept since Metal
# draws it: SpringBoard shows it with boot-arg setup=1 on a new data volume (userland/src/inject26.c).
PRUNED_APPS = ('Bridge', 'SOSBuddy', 'Diagnostics', 'DiagnosticsService', 'SequoiaTranslator',
               'ContinuityCaptureShieldUI')
# RAM_APPS=0: and the user apps that merely take space, for an image that goes into RAM in one fastboot download (the
# flash's image keeps them): Darwin 27.2's is 4.6 GB with them
RAM_LEFT_OUT_APPS = ('Freeform', 'Maps', 'Music', 'Books', 'Podcasts', 'News', 'AppleTV', 'Journal', 'Fitness', 'Games',
                     'Health', 'FindMy', 'Tips', 'Stocks',
                     # (and what wants the network or the GPU: Setup is shown with setup=1 only, drawn by Metal)
                     'Setup', 'Weather', 'AppStore', 'iCloud+', 'Home', 'Preview', 'GameCenterWidgets')
if os.environ.get('RAM_APPS') == '0':
    PRUNED_APPS += RAM_LEFT_OUT_APPS
# What cannot work on this phone and is big (Darwin 27's image is 4.59 GB with the rules above, over the
# 4 GiB - 1 that fastboot can send in one download): the RAW camera's neural networks, Metal portrait
# filters, the A13 camera ISP's firmware, DriverKit
# drivers (this kernel loads none), and frameworks whose code is in the shared cache while their resources
# serve hardware or services not here (Apple Intelligence, camera effects, iWork document previews, the App
# Store in Messages).
PRUNED_PATHS = ('System/Library/CoreServices/RawCamera.bundle/RawSFD/',
                'System/Library/CoreServices/RawCameraSupport.bundle/PlugIns.assets',
                'System/Library/Isp/', 'System/Library/DriverExtensions/',
                'System/Library/Messages/iMessageBalloons/ASMessagesProvider.bundle/')
PRUNED_METALLIB_DIRS = ('System/Library/CoreImage/PortraitFilters.cifilter/',)
PRUNED_FRAMEWORK_RESOURCES = ('System/Library/PrivateFrameworks/iWorkImport.framework/',
                              'System/Library/PrivateFrameworks/IntelligenceFlowPlannerSupport.framework/',
                              'System/Library/PrivateFrameworks/CameraEffectsKit.framework/')
EMOJI = 'System/Library/Fonts/CoreAddition/AppleColorEmoji-160px.ttc'
# What select-system.py (16.5's rules: framework resources up to SMALL) leaves out and Darwin 27 cannot
# do without: linkd dies at its start without the App Intents schema database ("AppIntentSchemas/
# Database.swift:80: Fatal error: Failed to open database connection: databaseFileMissing"); and
# QuartzCore's shader resource stays beside its bundle, even with hardware graphics disabled.
KEPT_FILES = ('System/Library/PrivateFrameworks/AppIntentSchemas.framework/AppIntentSchemas.sqlite',
              'System/Library/Frameworks/QuartzCore.framework/default.metallib')
# safetyalertsd makes its settings from this bundle's strings and, without it, aborts at every start (below, "... and of")
KEPT_BUNDLES = ('System/Library/UserNotifications/Bundles/com.apple.safetyalerts.gen.bundle/',)
LOCTABLE_KEEP = ('en', 'Base', 'English', 'en_US', 'en_GB')
# METAL=1: what the Metal driver (userland/components/metal/src/metal_driver.m) needs that the rules above leave out. SpringBoard
# makes an MPSImageGaussianBlur (Siri's orb) as soon as Metal has a device, and MetalPerformanceShaders asserts
# without its kernels' libraries ("metallib not found: default.metallib for identifier
# com.apple.MetalPerformanceShaders.MPSImage", Darwin 27 under QEMU). 56 MB before compression, with RenderBox's.
# RenderBox (SwiftUI's renderer, in SpringBoard and iconservicesagent among others) draws with Metal as well and
# aborts without its own shaders (Darwin 27 under QEMU, once MPS had its libraries).
# CoreImage draws the icons (iconservicesagent: "Failed to load 'ci_stdlib' Metal library", then signal 11) and
# NanoUniverse the astronomy poster (AegirPoster: a pipeline with no vertex function, then signal 6). On a POCO X5 Pro
# both ended and were started again for as long as the phone ran, 32 and 49 times in 12 minutes. 21 MB; the *_bin ones
# are an Apple GPU's machine code and stay out.
MPS = 'System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/'
METAL_FILES = tuple(MPS + f'{name}.framework/default.metallib' for name in ('MPSCore', 'MPSImage', 'MPSFunctions')) + \
    tuple(f'System/Library/PrivateFrameworks/RenderBox.framework/{name}.metallib' for name in ('default', 'archive')) + \
    tuple(f'System/Library/Frameworks/CoreImage.framework/{name}.metallib' for name in (
        'default', 'ci_stdlib', 'ci_stdlib_h', 'ci_stdlib_stitchable', 'ci_stdlib_stitchable_h', 'ci_filters',
        'ci_filters_stitchable', 'ci_raw', 'ci_raw_stitchable', 'ci_ubershader', 'ci_uberwrapper')) + \
    tuple(f'System/Library/PrivateFrameworks/NanoUniverse.framework/{name}.metallib' for name in (
        'default', 'NUNICalliopeShadersCompanion')) + \
    ('System/Library/Frameworks/ImageIO.framework/default.metallib',
     'System/Library/PrivateFrameworks/VectorKit.framework/default.metallib')
# ... and every other framework's of up to this size, 27 MB before compression: which of them a process draws with shows
# only when it ends for want of one. (The astronomy poster, given NanoUniverse's, came as far as ClockKitUI's, 17 KB:
# -[MTLComputePipelineDescriptorInternal setComputeFunction:] with nil, in CLKUIComputeTextureAPL.)
METAL_SMALL = 1 << 20
# --metal: the Metal libraries that stay out all the same, 0.26 GB of machine learning's and the GPU tools' that
# nothing on the screen draws with (GESS's MLX, Espresso, MPS's graph and neural network kernels, the GPU trace
# replayer)
METAL_LEFT_OUT = ('System/Library/PrivateFrameworks/GESS.framework/', 'System/Library/PrivateFrameworks/Espresso.framework/',
                  'System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNDArray.framework/',
                  'System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNeuralNetwork.framework/',
                  'System/Library/PrivateFrameworks/GPUToolsReplay.framework/')


def metal_small(rel, size):
    """METAL=1: a small shader library something on the screen may draw with (not an Apple GPU's machine code, nor the
    watch's faces, which Darwin has for the Watch application)."""
    return rel.endswith('.metallib') and size <= METAL_SMALL and not rel.startswith(METAL_LEFT_OUT) and \
        '_bin' not in rel.rsplit('/', 1)[1] and 'binaryarchive' not in rel and 'FaceBundle' not in rel


METAL = False
# --metal is the image for the flash, with 8.4 GB of room (SYSTEM_END) rather than a RAM disk's: there the frameworks'
# resources go in whole -- the machine-learning models, the .bin and .dat tables and whatever is bigger than SMALL,
# which select-system.py leaves out for the RAM disk -- but for sound and video and other languages' strings (about
# 2.6 GB more, 7.4 GB in all). Programs open them and stop when they are not there: MessagesBlastDoor, the sandbox
# every incoming message is parsed in, aborted at each start without its categorization model (MCCKitCategorization's
# BlackPearl.mlpackage weight.bin, 3.2 MB, left out as a model), and fileindexerd read no FileProvider defaults
# (default_factors_COREOS_FPFS_*_fbs.bin, 2 and 16 KB, left out as .bin). The applications' models likewise (5 MB).
FLASH_LEFT_OUT_EXT = ('.mov', '.mp4', '.m4a', '.caf', '.wav', '.aiff', '.pcm', '.heic')
# ... and of the parts of /System/Library select-system.py leaves out for the RAM disk (SKIP_SYSTEM_LIBRARY), those that
# are small, 0.4 GB together. The notification bundles among them: safetyalertsd makes its settings from the strings of
# UserNotifications/Bundles/com.apple.safetyalerts.gen.bundle, and without the bundle a nil went into a dictionary and it
# aborted at every start. The system placeholders too (AppPlaceholders, 80 MB): installd registers one with LaunchServices
# for every application of the system that can be deleted and downloaded again, installed or not, and iOS 27's
# wallpapers are such applications (Astronomy is AegirProxyApp, Emoji EmojiPoster, Color GradientPoster). PosterBoard
# takes an application with no placeholder for an old one that is installed only while one of its wallpapers is in use:
# the gallery had every one of them "not installed", a Get button, out of Featured, the previews never shown (29.11).
# Still out: the language data and preinstalled assets (0.8 GB each), the watch faces (0.4 GB), the sounds (AUDIO
# excepted).
FLASH_SYSTEM_LIBRARY = tuple(f'System/Library/{name}/' for name in (
    'UserNotifications', 'Assistant', 'AccessibilityBundles', 'VideoProcessors', 'ScreenReader', 'Photos',
    'Carrier Bundles', 'NanoPreferenceBundles', 'ImagingNetworks', 'ProductDocuments', 'AppPlaceholders'))


def flash_resource(sel, rel):
    """--metal: a framework's resource (or an application's model) the flash has room for, beyond select-system.py"""
    lproj = re.search(r'/([^/]+)\.lproj/', rel)
    if lproj and lproj.group(1) not in sel.KEEP_LANG:
        return False
    if rel.startswith('Applications/'):
        return '.mlmodelc/' in rel
    if rel.startswith(FLASH_SYSTEM_LIBRARY):
        return True
    return rel.startswith(sel.FRAMEWORKS) and not rel.endswith('.metallib') and \
        not rel.lower().endswith(FLASH_LEFT_OUT_EXT)


def pruned(rel):
    if rel.startswith('Applications/'):
        app = rel.split('/')[1]
        return app.endswith('PosterApp.app') or app[:-len('.app')] in PRUNED_APPS
    if rel.startswith(PRUNED_PATHS):
        return True
    if rel.startswith(PRUNED_METALLIB_DIRS) and rel.endswith('.metallib'):
        return True
    if rel.startswith(PRUNED_FRAMEWORK_RESOURCES) and not rel.endswith('/Info.plist'):
        return True
    return rel.startswith('System/Library/Fonts/AppFonts/')


def trim_emoji():
    """the emoji font with the strikes the screen uses only (userland/tools/font_trim.py, as 16.5)"""
    path = os.path.join(WORK, EMOJI)
    if not os.path.isfile(path):
        return
    tmp = path + '.trim'
    subprocess.run([sys.executable, REPO + '/userland/tools/font_trim.py', 'emoji', path, tmp], check=True)
    os.replace(tmp, path)       # the file in WORK is a hard link to the rootfs: replaced, not written through


def trim_loctable(src, dst):
    """a .loctable with only the English and Base localizations (and its Loc* keys); False if it is not one"""
    import plistlib
    try:
        with open(src, 'rb') as f:
            table = plistlib.load(f)
    except Exception:
        return False
    if not isinstance(table, dict):
        return False
    # The language is the part before a '~' device-idiom suffix: an InfoPlist.loctable keys its English
    # by 'en~iphone', not 'en' (MobilePhone, Preferences), and an exact match against LOCTABLE_KEEP drops
    # it -- which left the Phone's long-press shortcut titles showing their keys (OPEN_RECENTS) because
    # the English InfoPlist strings were gone. Keep a key when its base language is one we keep.
    kept = {k: v for k, v in table.items()
            if k.split('~', 1)[0] in LOCTABLE_KEEP or k.startswith('Loc')}
    with open(dst, 'wb') as f:
        plistlib.dump(kept, f, fmt=plistlib.FMT_BINARY)
    shutil.copystat(src, dst)
    return True


PRUNE = False
TREE = False
RAM = False
WHOLE = False
# --whole: the setup assistant, which wants an activated phone and a network before it lets anybody past it
WHOLE_LEFT_OUT = ('Applications/Setup.app/',)
# --ram: a file of up to this size is taken with no question, but for these: data by the thousand for what is not here
# (Siri's dialogues, the watch's faces, asset packs), 77000 files of it
RAM_SMALL = 16 << 10
RAM_LEFT_OUT = ('System/Library/Assistant/', 'System/Library/NanoTimeKit/', 'System/Library/PreinstalledAssetsV2/',
                'System/Library/LinguisticData/', 'System/Library/ProductDocuments/', 'System/Library/Carrier Bundles/',
                'System/Library/PrivateFrameworks/iWorkImport.framework/')
MACHO_MAGICS = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')     # (an Apple GPU's machine code, .metallib, has them too)


def is_program(rel, src):
    if rel.endswith('.metallib'):
        return False
    with open(src, 'rb') as f:
        return f.read(4) in MACHO_MAGICS


def ram_whole(sel, rel, src, size):
    """--ram: what is Apple's system rather than its data: the jobs, every program and library, the small files."""
    if rel.startswith(('System/Library/LaunchDaemons/', 'System/Library/LaunchAngels/', 'System/Library/NanoLaunchDaemons',
                       'System/Library/DeveloperModeLaunchDaemons/', 'System/Library/xpc/')):
        return True
    if rel.startswith('Applications/') and pruned(rel) or rel.startswith('System/Library/NanoTimeKit/'):
        return False
    lproj = re.search(r'/([^/]+)\.lproj/', rel)
    if lproj and lproj.group(1) not in sel.KEEP_LANG:
        return False
    if size <= RAM_SMALL and not rel.startswith(RAM_LEFT_OUT):
        return True
    return is_program(rel, src)


def write_left_out(path, chosen):
    """What of the root file system is not in the image, biggest first, into PATH; and how much it is."""
    taken, left, total = {src for _, src in chosen}, [], 0
    for dp, _, fns in os.walk(ROOT):
        for fn in fns:
            fullp = os.path.join(dp, fn)
            if fullp not in taken and os.path.isfile(fullp) and not os.path.islink(fullp) and not fn.endswith(A2S):
                left.append((os.path.getsize(fullp), fullp[len(ROOT) + 1:]))
                total += left[-1][0]
    with open(path, 'w', encoding='utf-8') as f:
        for size, rel in sorted(left, reverse=True):
            f.write(f'{size}\t{rel}\n')
    print(f'mkimage26: left out: {len(left)} files, {total / 1e9:.2f} GB before compression ({path})')


def is_arm64e_macho(path):
    try:
        with open(path, 'rb') as f:
            head = f.read(4096)
    except OSError:
        return False
    if len(head) < 32:
        return False
    magic = struct.unpack_from('<I', head)[0]
    if magic == 0xfeedfacf:
        cputype, subtype = struct.unpack_from('<ii', head, 4)
        return cputype == 0x0100000c and (subtype & 0xff) == 2
    if struct.unpack_from('>I', head)[0] in (0xcafebabe, 0xcafebabf):
        count = struct.unpack_from('>I', head, 4)[0]
        big = struct.unpack_from('>I', head)[0] == 0xcafebabf
        size = 32 if big else 20
        # (as many entries as were read: a Java class file has this magic too, with its version where the count is)
        for i in range(min(count, 16, (len(head) - 8) // size)):
            cputype, subtype = struct.unpack_from('>ii', head, 8 + i * size)
            if cputype == 0x0100000c and (subtype & 0xff) == 2:
                return True
    return False


FULL_SKIP_TOP = {'.b', '.done', '.file', '.nofollow', '.resolve', '.fseventsd'}


def selection(minimal, full=False):
    if minimal:
        chosen = [(rel, ROOT + '/' + rel) for rel in MIN_FILES if os.path.isfile(ROOT + '/' + rel)]
        for dp, dn, fns in os.walk(ROOT + '/private/etc'):     # the user database, and the rest of /etc
            for fn in fns:
                fullp = os.path.join(dp, fn)
                if os.path.isfile(fullp) and not os.path.islink(fullp):
                    chosen.append((fullp[len(ROOT) + 1:], fullp))
        return chosen
    chosen = []
    if full:
        staged_prefix = 'private/var/staged_system_apps/'
        for dp, dn, fns in os.walk(ROOT):
            if dp == ROOT:
                dn[:] = [d for d in dn if d not in FULL_SKIP_TOP]
            for fn in fns:
                if dp == ROOT and fn in FULL_SKIP_TOP:
                    continue
                fullp = os.path.join(dp, fn)
                if os.path.islink(fullp) or not os.path.isfile(fullp) or fn.endswith(A2S):
                    continue
                rel = fullp[len(ROOT) + 1:]
                if rel.startswith(staged_prefix):
                    rel = 'Applications/' + rel[len(staged_prefix):]
                elif rel.startswith('private/var/'):
                    continue
                chosen.append((rel, fullp))
    else:
        spec = importlib.util.spec_from_file_location('sel', HERE + '/select-system.py')
        sel = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(sel)
        # A launchd job is not usable without its executable. Framework-hosted daemons and large
        # /usr programs otherwise fall through the 16.5 resource-size limits and leave clients waiting.
        kept_files = set(KEPT_FILES)
        if os.environ.get('METAL'):
            kept_files.update(METAL_FILES)
        jobs = os.environ.get('LAUNCHDAEMONS')
        if jobs:
            for name in sorted(os.listdir(jobs)):
                if not name.endswith('.plist'):
                    continue
                with open(os.path.join(jobs, name), 'rb') as f:
                    job = plistlib.load(f)
                program = job.get('Program') or (job.get('ProgramArguments') or [None])[0]
                if program and program.startswith('/') and not program.startswith((f'/{IMAGE_ROOT}/', f'/{stage0_root()}/')):
                    kept_files.add(program[1:])
        for dp, dn, fns in os.walk(ROOT):
            for fn in fns:
                fullp = os.path.join(dp, fn)
                if os.path.islink(fullp) or not os.path.isfile(fullp) or fn.endswith(A2S):
                    continue
                rel = fullp[len(ROOT) + 1:]
                if rel.startswith(sel.STAGED_APPS):
                    rel = 'Applications/' + rel[len(sel.STAGED_APPS):]
                elif rel.startswith('private/var/'):
                    continue
                if sel.wanted_file(rel, os.path.getsize(fullp)) or rel in kept_files or \
                        rel.startswith(KEPT_BUNDLES) or (os.environ.get('METAL') and metal_small(rel, os.path.getsize(fullp))) or \
                        (METAL and rel.endswith('.metallib') and not rel.startswith(METAL_LEFT_OUT)) or \
                        (METAL and flash_resource(sel, rel)) or \
                        (RAM and ram_whole(sel, rel, fullp, os.path.getsize(fullp))):
                    chosen.append((rel, fullp))
    for sub, prefix, skip in (('os', 'System/Cryptexes/OS/', ('System/Library/Caches/com.apple.dyld/', 'System/DriverKit/')),
                              ('app', 'System/Cryptexes/App/', ())):
        base = f'{I}/cryptex/{sub}'
        if not os.path.isdir(base):
            continue
        for dp, dn, fns in os.walk(base):
            for fn in fns:
                fullp = os.path.join(dp, fn)
                if os.path.islink(fullp) or not os.path.isfile(fullp) or fn.endswith(A2S):
                    continue
                rel = fullp[len(base) + 1:]
                if not rel.startswith(skip):
                    chosen.append((prefix + rel, fullp))
    return chosen


def lproj_dirs(keep=None):
    """Create .lproj directories from ROOT matching keep (or all of them when keep is None)."""
    made = 0
    for dp, dn, fns in os.walk(ROOT):
        if dp == ROOT:
            dn[:] = [d for d in dn if d not in FULL_SKIP_TOP]
        for name in dn:
            if not name.endswith('.lproj'):
                continue
            if keep is not None and name[:-len('.lproj')] not in keep:
                continue
            full = os.path.join(dp, name)
            if os.path.islink(full):
                continue
            rel = full[len(ROOT) + 1:]
            if rel.startswith('private/var/staged_system_apps/'):
                rel = 'Applications/' + rel[len('private/var/staged_system_apps/'):]
            elif rel.startswith('private/var/'):
                continue
            bundle = os.path.join(WORK, os.path.dirname(rel))
            dst = os.path.join(WORK, rel)
            if os.path.isdir(bundle) and not os.path.lexists(dst):
                os.makedirs(dst)
                made += 1
    return made


def english_lprojs():
    """The English LANGUAGE.lproj directories of the bundles that went in, made where they are missing."""
    return lproj_dirs(('en', 'Base', 'English', 'en_US', 'en_GB'))


def device_target(target):
    """a link's target as the phone resolves it: the extraction wrote 190 of the IPSW's absolute links with this
    machine's path to the rootfs in front (/home/.../ios27/rootfs/System/...), which on the phone is nothing --
    /System/Library/LocationBundles/MercuryPosterExtension.appex among them, and locationd, asked for authorization in
    that bundle's name, failed CLAppMonitor's assert `bundle != nullptr` and died (the wallpaper gallery's crashes)"""
    if target == ROOT or target.startswith(ROOT + '/'):
        return target[len(ROOT):] or '/'
    return target


def links(minimal, full=False):
    """the symbolic links of the root filesystem (and cryptexes in --full mode)"""
    out = []
    for dp, dn, fns in os.walk(ROOT):
        if dp == ROOT:
            dn[:] = [d for d in dn if d not in FULL_SKIP_TOP]
        for name in dn + fns:
            fullp = os.path.join(dp, name)
            if os.path.islink(fullp):
                rel = fullp[len(ROOT) + 1:]
                if minimal and '/' in rel and not rel.startswith(('usr/lib/', 'System/Library/Frameworks/')):
                    continue
                out.append((rel, device_target(os.readlink(fullp))))
    if full:
        for sub, prefix, skip in (('os', 'System/Cryptexes/OS/', ('System/Library/Caches/com.apple.dyld/', 'System/DriverKit/')),
                                  ('app', 'System/Cryptexes/App/', ())):
            base = f'{I}/cryptex/{sub}'
            if not os.path.isdir(base):
                continue
            for dp, dn, fns in os.walk(base):
                for name in dn + fns:
                    fullp = os.path.join(dp, name)
                    if os.path.islink(fullp):
                        rel = fullp[len(base) + 1:]
                        if not rel.startswith(skip):
                            out.append((prefix + rel, device_target(os.readlink(fullp))))
    return out


def place(item):
    rel, src = item
    dst = os.path.join(WORK, rel)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.lexists(dst):
        os.remove(dst)
    if PRUNE and not TREE and rel.endswith('.loctable') and trim_loctable(src, dst):
        return 0
    if is_arm64e_macho(src):
        r = subprocess.run([PACSTRIP, 'macho', src, dst], capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError(f'pacstrip {rel}: {r.stderr.strip()}')
        shutil.copymode(src, dst)
        return 1
    # A hard link where it can be one, as the cache's files are (main()): the tree is a few GB of files the
    # image builder only reads, and the edits below (trim_emoji, default_wallpaper) replace a file rather
    # than write through it. A copy where the rootfs is on another file system.
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)
    return 0


# The Stripe collection: the colours there are, each drawn by CoreAnimation layers for any screen class
STRIPE_COLLECTION = '2939274C-F444-4AA8-806E-6E3FAFBA79B1'
STRIPE = {'green': 7365, 'yellow': 7370, 'orange': 7375, 'red': 7380, 'purple': 7385, 'blue': 7390, 'black': 7395}


def wallpaper_identifier(name):
    """the Stripe wallpaper named NAME (a colour of STRIPE, or its number)"""
    name = name.strip().lower()
    if name in STRIPE:
        return STRIPE[name]
    if name.isdigit() and int(name) in STRIPE.values():
        return int(name)
    raise SystemExit(f"WALLPAPER={name}: one of {', '.join(STRIPE)}")


# The screen class the window server draws (MiniIOMobileFramebuffer: 1125 x 2436, an iPhone X's), and the one the
# IPSW's own wallpapers are made for (iPhone12,1: 828 x 1792)
SCREEN_CLASS = '375w-812h@3x~iphone'
IPSW_CLASS = '414w-896h@2x~iphone'


def stock_wallpapers():
    """
    The IPSW's own wallpapers, the default among them (DefaultWallpapers~iphone.plist: 7565, "iOS 17"), offered for
    the screen class drawn here: each bundle made for IPSW_CLASS gets a twin for SCREEN_CLASS beside it -- the same
    files (hard links), named for that class, its Wallpaper.plist saying so. WallpaperKit takes a wallpaper only for
    its own screen class ("no compatible wallpaper" for the iPhone 11's on this one, and PosterBoard's fallback was
    black); the layered animations scale to the screen.
    """
    import plistlib

    root = os.path.join(WORK, 'Library/Wallpaper/Collections')
    made = 0
    for collection in sorted(os.listdir(root)) if os.path.isdir(root) else []:
        walls = os.path.join(root, collection, 'Wallpapers')
        if not os.path.isdir(walls):
            continue
        for name in sorted(os.listdir(walls)):
            if IPSW_CLASS not in name or not name.endswith('.wallpaper'):
                continue
            src, dst = os.path.join(walls, name), os.path.join(walls, name.replace(IPSW_CLASS, SCREEN_CLASS))
            if os.path.exists(dst):
                continue
            for top, _, files in os.walk(src):
                here = os.path.join(dst, os.path.relpath(top, src).replace(IPSW_CLASS, SCREEN_CLASS))
                os.makedirs(here, exist_ok=True)
                for f in files:
                    target = os.path.join(here, f.replace(IPSW_CLASS, SCREEN_CLASS))
                    if f == 'Wallpaper.plist' and top == src:
                        with open(os.path.join(top, f), 'rb') as h:
                            meta = plistlib.load(h)
                        meta['logicalScreenClass'] = SCREEN_CLASS

                        def renamed(v):
                            if isinstance(v, dict):
                                return {k: renamed(x) for k, x in v.items()}
                            return v.replace(IPSW_CLASS, SCREEN_CLASS) if isinstance(v, str) else v
                        meta['assets'] = renamed(meta.get('assets', {}))
                        with open(target, 'wb') as h:
                            plistlib.dump(meta, h)
                    else:
                        try:
                            os.link(os.path.join(top, f), target)
                        except OSError:
                            shutil.copy2(os.path.join(top, f), target)
            made += 1
    print(f'mkimage26: the stock wallpapers for {SCREEN_CLASS}: {made}')


def default_wallpaper():
    """(WALLPAPER=COLOUR: the default wallpaper a Stripe one instead of the stock one, as before Metal)
    The wallpaper Darwin gives a new device, one it can draw here. DefaultWallpapers~iphone.plist names
    7565 (collection "Darwin 17"), whose files are for the iPhone 11's screen class (414w-896h@2x) only,
    and pictures in HEIC; the display here is 375w-812h@3x, WallpaperKit finds "no compatible
    wallpaper" and PosterBoard falls back to a Mercury poster, which draws with Metal: a black screen.
    The Stripe wallpapers are drawn by CoreAnimation layers for any screen class: Stripe Yellow (7370),
    or the colour WALLPAPER= names (green, yellow, orange, red, purple, blue, black). (The file in WORK
    is a hard link to the extracted rootfs: replaced, not written through.)
    """
    import plistlib

    identifier = wallpaper_identifier(os.environ.get('WALLPAPER', 'yellow'))
    path = os.path.join(WORK, 'Library/Wallpaper/DefaultWallpapers~iphone.plist')
    with open(path, 'rb') as f:
        defaults = plistlib.load(f)
    defaults['default'] = {'wallpaperIdentifier': identifier, 'collectionIdentifier': STRIPE_COLLECTION}
    os.remove(path)
    with open(path, 'wb') as f:
        plistlib.dump(defaults, f)
    print(f'mkimage26: the default wallpaper is Stripe {identifier}')


JB = os.environ.get('JB') or REPO + '/components/tweaks/jb/root/var/jb'
# what Sileo moves, copies and removes files with as root, from /bin (userland/build.sh's SILEO_BIN)
SILEO_BIN = ('chmod', 'cp', 'mkdir', 'mv', 'rm')


def package_prefix():
    """
    The package manager's prefix, when userland/components/tweaks/tools/mk-jb.sh has fetched one (JB=DIR for another, JB=0 for none):
    the Procursus bootstrap with Sileo and ElleKit in it, as /jb, which init grafts onto /private/var/jb at every
    boot (userland/init/init.c; var_store leaves it out). Its applications are system applications here, in
    /Applications, where LaunchServices finds them by itself; and /bin gets the five programs Sileo runs from
    there as root, which iOS's /bin (df and ps) has not: without them every package Sileo downloaded stopped
    short of apt's archives ("Unable to fetch some archives"), as on 16.5.
    """
    if os.environ.get('JB') == '0' or not os.path.isdir(JB):
        return
    import glob

    dst = os.path.join(WORK, 'jb')
    shutil.copytree(JB, dst, symlinks=True)
    apps = []
    for app in sorted(glob.glob(os.path.join(dst, 'Applications', '*.app'))):
        shutil.copytree(app, os.path.join(WORK, 'Applications', os.path.basename(app)), symlinks=True)
        apps.append(os.path.basename(app))
    os.makedirs(os.path.join(WORK, 'bin'), exist_ok=True)
    for name in SILEO_BIN:
        link = os.path.join(WORK, 'bin', name)
        if not os.path.lexists(link):
            os.symlink('/var/jb/usr/bin/' + name, link)
    files = sum(len(f) + len(d) for _, d, f in os.walk(dst))
    print(f'mkimage26: the package manager\'s prefix as /jb ({files} entries), {", ".join(apps) or "no applications"} '
          f'in /Applications, /bin/{{{",".join(SILEO_BIN)}}} into it')


def macho_slices(path):
    """(cputype, subtype, cryptid) per slice of a Mach-O, [] if not one. LC_ENCRYPTION_INFO_64 is 0x2c."""
    try:
        with open(path, 'rb') as f:
            data = f.read(1 << 20)
    except OSError:
        return []
    if len(data) < 32:
        return []
    out = []

    def one(off):
        if struct.unpack_from('<I', data, off)[0] != 0xfeedfacf:
            return
        cputype, subtype, _, _, ncmds, sizeofcmds = struct.unpack_from('<iiIIII', data, off + 4)
        cryptid = 0
        p = off + 32
        for _ in range(ncmds):
            if p + 8 > len(data):
                break
            cmd, cmdsize = struct.unpack_from('<II', data, p)
            if cmd == 0x2c and p + 24 <= len(data):
                cryptid = struct.unpack_from('<I', data, p + 16)[0]
            if cmdsize < 8:
                break
            p += cmdsize
        out.append((cputype, subtype, cryptid))

    magic = struct.unpack_from('>I', data)[0]
    if magic in (0xcafebabe, 0xcafebabf):
        big = magic == 0xcafebabf
        count = struct.unpack_from('>I', data, 4)[0]
        size = 32 if big else 20
        for i in range(min(count, 16)):
            e = 8 + i * size
            if e + size > len(data):
                break
            off = struct.unpack_from('>Q' if big else '>I', data, e + 8)[0]
            if off < len(data):
                one(off)
    else:
        one(0)
    return out


def user_apps():
    """
    APPS=IPA[:IPA...] (or .app directories): the user's own applications, in /Applications as system
    applications, where LaunchServices finds them by itself (package_prefix's Sileo is the precedent; no
    installd, no container database). The IPA must be decrypted: an encrypted slice (cryptid 1) is
    refused here, by name, rather than dying on the phone. Every Mach-O is signed again ad hoc with
    ldid, keeping its entitlements (the kernel's AMFI stand-in takes CS_ADHOC for a platform binary,
    root26-darwin.sh); the main executable also gets platform-application, without which a system
    application is not launched. arm64e slices go through pacstrip first, as the system's own do.
    """
    spec = os.environ.get('APPS')
    if not spec:
        return
    import tempfile
    import zipfile

    ldid = os.environ.get('LDID') or os.path.expanduser('~/darwin_kernel/bin/ldid')
    if not os.access(ldid, os.X_OK):
        raise SystemExit(f'mkimage26: APPS needs ldid at {ldid} (tools/ios/prepare.sh, or LDID=FILE)')
    for item in spec.split(':'):
        if not item:
            continue
        tmp = None
        if item.endswith('.ipa'):
            if not os.path.isfile(item):
                raise SystemExit(f'mkimage26: APPS: no {item}')
            tmp = tempfile.mkdtemp(prefix='mkimage26-ipa-')
            with zipfile.ZipFile(item) as z:
                z.extractall(tmp)
            payload = os.path.join(tmp, 'Payload')
            apps = [os.path.join(payload, n) for n in sorted(os.listdir(payload)) if n.endswith('.app')] \
                if os.path.isdir(payload) else []
            if len(apps) != 1:
                raise SystemExit(f'mkimage26: {item}: Payload holds {len(apps)} .app bundles, want 1')
            src = apps[0]
        elif item.endswith('.app') and os.path.isdir(item):
            src = item
        else:
            raise SystemExit(f'mkimage26: APPS: {item} is neither an .ipa nor an .app directory')
        info = os.path.join(src, 'Info.plist')
        with open(info, 'rb') as f:
            plist = plistlib.load(f)
        exe_name = plist.get('CFBundleExecutable')
        bundle_id = plist.get('CFBundleIdentifier', '?')
        dst = os.path.join(WORK, 'Applications', os.path.basename(src))
        if os.path.lexists(dst):
            shutil.rmtree(dst)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copytree(src, dst, symlinks=True)
        if tmp:
            shutil.rmtree(tmp)
        # the main executable: arm64 present, decrypted
        exe = os.path.join(dst, exe_name or '')
        slices = macho_slices(exe)
        arm = [s for s in slices if s[0] == 0x0100000c]
        if not arm:
            raise SystemExit(f'mkimage26: {os.path.basename(src)} ({bundle_id}): no arm64 slice in {exe_name} '
                             f'(slices: {slices or "not a Mach-O"})')
        if any(s[2] for s in arm):
            raise SystemExit(f'mkimage26: {os.path.basename(src)} ({bundle_id}) is still encrypted (cryptid 1): '
                             'a decrypted IPA is needed')
        signed = 0
        for dp, _, fns in os.walk(dst):
            for name in fns:
                path = os.path.join(dp, name)
                if os.path.islink(path) or not macho_slices(path):
                    continue
                if is_arm64e_macho(path):
                    r = subprocess.run([PACSTRIP, 'macho', path, path + '.pac'], capture_output=True, text=True)
                    if r.returncode != 0:
                        raise RuntimeError(f'pacstrip {path}: {r.stderr.strip()}')
                    os.replace(path + '.pac', path)
                ent = subprocess.run([ldid, '-e', path], capture_output=True).stdout
                ents = {}
                if ent.strip():
                    try:
                        ents = plistlib.loads(ent)
                    except Exception:
                        ents = {}
                if path == exe:
                    ents['platform-application'] = True
                with tempfile.NamedTemporaryFile('wb', suffix='.entitlements', delete=False) as tf:
                    plistlib.dump(ents, tf)
                    ent_file = tf.name
                try:
                    r = subprocess.run([ldid, '-Cadhoc', '-S' + ent_file, path], capture_output=True, text=True)
                finally:
                    os.unlink(ent_file)
                if r.returncode != 0:
                    raise RuntimeError(f'ldid {path}: {r.stderr.strip()}')
                signed += 1
        size = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(dst) for f in fs)
        print(f'mkimage26: {os.path.basename(src)} ({bundle_id}) in /Applications, {size / 1e6:.0f} MB, '
              f'{signed} Mach-Os signed ad hoc')


def modem_firmware():
    """
    MODEM_FW=DIR: the phone's modem firmware as /fw of the image, where the modem driver (boot-arg modem=1,
    bsd/dev/board/modem/mpss.c) reads it: DIR/image is the phone's /vendor/firmware_mnt/image (with
    /vendor/firmware's yupik_ipa_fws.* put in it), served to the modem over TFTP as /fw/image, and the modem's own
    image, modem.mdt and its segments, is /fw/modem.* as well (85 MB: too much for the small image). The phone's
    own files (firmware/BOARD/, never published).
    """
    src = os.environ.get('MODEM_FW')
    if not src:
        return
    image = os.path.join(src, 'image')
    if not os.path.isfile(os.path.join(image, 'modem.mdt')):
        raise SystemExit(f'mkimage26: MODEM_FW={src} has no image/modem.mdt (the phone\'s /vendor/firmware_mnt/image)')
    dst = os.path.join(WORK, 'fw')
    shutil.copytree(image, os.path.join(dst, 'image'))
    for name in sorted(os.listdir(image)):
        if name.startswith('modem.'):
            shutil.copy2(os.path.join(image, name), os.path.join(dst, name))
    size = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(dst) for f in fs)
    print(f'mkimage26: the modem\'s firmware as /fw ({size / 1e6:.0f} MB)')


def angels_placed():
    """
    The names of the jobs that are launch angels (System/Library/LaunchAngels of the IPSW), which go back to that
    directory of the image instead of LaunchDaemons, and into the job cache by that directory's path (write_job_cache).
    launchd starts an angel in the user's domain (osservice<com.apple.PosterBoard(501)> on an iPhone); as a system
    daemon PosterBoard was a process FrontBoard did not know, and the lock screen's poster switcher, an application
    scene of it, ended SpringBoard ("process was nil" in -[SBApplicationSceneUpdateTransaction
    _notifyObserversOfClientConnection:]). LAUNCHANGELS=0: none, every job a daemon as before.
    """
    if os.environ.get('LAUNCHANGELS', '1') != '1':
        return set()
    src = ROOT + '/System/Library/LaunchAngels'
    return {name for name in os.listdir(src) if name.endswith('.plist')} if os.path.isdir(src) else set()


def write_job_cache(jobs):
    """
    System/Library/xpc/launchd.plist with our jobs. On a normal (not restore) boot launchd takes its jobs
    from this cache, which the boot task launchd_cache_loader hands it (RequireSuccess: without the file
    the boot ends). The cache is Apple's, with its LaunchDaemons replaced by ours; the boot-arg
    launchd_unsecure_cache=/System/Library/xpc/launchd.plist has it taken without the .sig and AMFI's
    trust cache, which this kernel has not got.
    """
    with open(ROOT + '/System/Library/xpc/launchd.plist', 'rb') as f:
        cache = plistlib.load(f)
    daemons = {}
    angels = angels_placed()
    for name in sorted(os.listdir(jobs)):
        if name.endswith('.plist'):
            # (an angel is in the same dictionary, by its own directory's path: that path is what launchd
            # knows an angel by, as Apple's cache has com.apple.PosterBoard; left out, it was no job at all,
            # and PosterBoard never ran)
            where = 'LaunchAngels' if name in angels else 'LaunchDaemons'
            with open(os.path.join(jobs, name), 'rb') as f:
                daemons[f'/System/Library/{where}/' + name] = plistlib.load(f)
    cache['LaunchDaemons'] = daemons
    os.makedirs(os.path.join(WORK, 'System/Library/xpc'), exist_ok=True)
    with open(os.path.join(WORK, 'System/Library/xpc/launchd.plist'), 'wb') as f:
        plistlib.dump(cache, f, fmt=plistlib.FMT_BINARY)
    print(f'mkimage26: launchd job cache with {len(daemons)} jobs')


def stage_hardware_bridges(stock_init):
    """Place HAL/Metal plugins and inject configuration cleanly on rootfs for stock launchd, or symlink to /darwin."""
    hal = os.path.join(WORK, 'System/Library/Audio/Plug-Ins/HAL/DarwinAudio.driver')
    if not stock_init:
        if not os.path.lexists(hal):
            os.makedirs(os.path.dirname(hal), exist_ok=True)
            os.symlink('/darwin/lib/DarwinAudio.driver', hal)
        for name in ('DarwinMetal.bundle', 'ArcturusEngine.bundle'):
            ext = os.path.join(WORK, 'System/Library/Extensions', name)
            if not os.path.lexists(ext):
                os.makedirs(os.path.dirname(ext), exist_ok=True)
                os.symlink('/darwin/lib/' + name, ext)
        return

    bridge_src = None
    for cand in (os.path.join(I, 'root26-darwin-tree', 'lib'), OBJ):
        if os.path.isdir(cand):
            bridge_src = cand
            break
    bridge_dst = os.path.join(WORK, 'usr/lib/darwin')
    os.makedirs(bridge_dst, exist_ok=True)
    if bridge_src:
        for fn in sorted(os.listdir(bridge_src)):
            sp = os.path.join(bridge_src, fn)
            dp = os.path.join(bridge_dst, fn)
            if fn.endswith('.dylib') and os.path.isfile(sp) and not os.path.lexists(dp):
                shutil.copy2(sp, dp)
                os.chmod(dp, 0o755)
        for bname in ('ArcturusEngine.bundle', 'DarwinMetal.bundle', 'DarwinAudio.driver'):
            sp = os.path.join(bridge_src, bname)
            dp = os.path.join(bridge_dst, bname)
            if os.path.lexists(sp) and not os.path.lexists(dp):
                if os.path.islink(sp):
                    os.symlink(os.readlink(sp), dp)
                elif os.path.isdir(sp):
                    shutil.copytree(sp, dp, symlinks=True)
    if os.path.lexists(os.path.join(bridge_dst, 'DarwinAudio.driver')) and not os.path.lexists(hal):
        os.makedirs(os.path.dirname(hal), exist_ok=True)
        os.symlink('/usr/lib/darwin/DarwinAudio.driver', hal)
    for bname in ('DarwinMetal.bundle', 'ArcturusEngine.bundle'):
        ext = os.path.join(WORK, 'System/Library/Extensions', bname)
        if os.path.lexists(os.path.join(bridge_dst, bname)) and not os.path.lexists(ext):
            os.makedirs(os.path.dirname(ext), exist_ok=True)
            os.symlink('/usr/lib/darwin/' + bname, ext)

    # /etc/darwin-inject.conf read by kernel bsd/dev/board/core/early_boot.c before PID 1 /sbin/launchd runs.
    conf_src = os.environ.get('INJECT_CONF')
    if not conf_src:
        cand = os.path.join(I, 'root26-darwin-tree', 'etc', 'inject.conf')
        if os.path.isfile(cand):
            conf_src = cand
    conf_dst = os.path.join(WORK, 'private/etc/darwin-inject.conf')
    os.makedirs(os.path.dirname(conf_dst), exist_ok=True)
    if conf_src and os.path.isfile(conf_src):
        with open(conf_src, 'r', encoding='utf-8') as f:
            lines = f.read().splitlines()
        out_lines = []
        for ln in lines:
            rewritten = ln.replace('/darwin/lib/', '/usr/lib/darwin/')
            parts = rewritten.split()
            if parts and parts[0].startswith('/usr/lib/darwin/'):
                lib_rel = parts[0].lstrip('/')
                if not os.path.isfile(os.path.join(WORK, lib_rel)):
                    continue
            out_lines.append(rewritten)
        with open(conf_dst, 'w', encoding='utf-8') as f:
            f.write('\n'.join(out_lines) + ('\n' if out_lines else ''))
    elif os.path.isfile(os.path.join(bridge_dst, 'libdarwin.dylib')):
        with open(conf_dst, 'w', encoding='utf-8') as f:
            f.write('/usr/lib/darwin/libdarwin.dylib backboardd containermanagerd containermanagerd_system\n')


def main():
    global PRUNE, METAL, RAM, WHOLE, TREE
    TREE = '--tree' in sys.argv
    minimal = '--min' in sys.argv
    RAM = '--ram' in sys.argv
    WHOLE = '--whole' in sys.argv
    clean = RAM or WHOLE            # nothing of the port's in the system but the way to its own volume
    PRUNE = '--prune' in sys.argv or RAM
    full = not minimal and not PRUNE
    METAL = '--metal' in sys.argv or full
    stock_init = (full and '--stage0' not in sys.argv and os.environ.get('STAGE0_INIT') != '1') or \
        '--stock-init' in sys.argv or RAM
    out = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(out) != 1:
        sys.exit(__doc__)
    if os.environ.get('WALLPAPER', 'stock') != 'stock':
        wallpaper_identifier(os.environ['WALLPAPER'])               # (a wrong name stops the build here, not after it)
    if not os.access(PACSTRIP, os.X_OK):                            # (and so does a missing pacstrip)
        sys.exit(f'mkimage26: no pacstrip at {PACSTRIP} (userland/darwin/userland/env.sh builds it; or PACSTRIP=FILE)')
    if os.path.exists(WORK):
        shutil.rmtree(WORK)
    os.makedirs(WORK)
    for d in ('dev', 'private/var', 'private/preboot/Cryptexes/OS', 'private/preboot/Cryptexes/App',
              'private/etc', 'private/tmp', 'System/Library', 'sbin', 'usr/lib', CACHE_DIR):
        os.makedirs(os.path.join(WORK, d), exist_ok=True)
    if not stock_init or clean:
        os.makedirs(os.path.join(WORK, IMAGE_ROOT), exist_ok=True)
        if not clean and stage0_root() != IMAGE_ROOT:
            print(f'mkimage26: this stage0 mounts the small image on /{stage0_root()}: a link to /{IMAGE_ROOT} there')
            os.symlink(IMAGE_ROOT, os.path.join(WORK, stage0_root()))
    chosen = list(dict(selection(minimal, full=full)).items())      # (one source for each path: the last)
    if PRUNE:
        chosen = [(rel, src) for rel, src in chosen
                  if not pruned(rel) or (RAM and not rel.startswith('Applications/') and is_program(rel, src))]
    if WHOLE:
        chosen = [(rel, src) for rel, src in chosen if not rel.startswith(WHOLE_LEFT_OUT)]
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        stripped = sum(pool.map(place, chosen))
    lprojs = lproj_dirs(None) if full else english_lprojs()
    # an identity of this image, new at every build: var_store keeps LaunchServices' database across boots only while the
    # image on the flash is the one it was made under, as Darwin makes it again after an update and not otherwise
    # (userland/init/var_store.c, launchservices_settle; userland/init/init.c for a data volume on the flash)
    core_dir = os.path.join(WORK, 'System/Library/CoreServices')
    os.makedirs(core_dir, exist_ok=True)
    with open(os.path.join(core_dir, 'DarwinImageID'), 'w') as f:
        f.write(str(uuid.uuid4()).upper() + '\n')
    if not stock_init:
        os.replace(os.path.join(WORK, 'sbin/launchd'), os.path.join(WORK, 'sbin/launchd.darwin'))
        shutil.copy2(STAGE0, os.path.join(WORK, 'sbin/launchd'))
    for rel, target in links(minimal, full=full):
        dst = os.path.join(WORK, rel)
        # (a link an earlier build left with the host's path in it is made again)
        if os.path.islink(dst) and os.readlink(dst) != target and device_target(os.readlink(dst)) == target:
            os.remove(dst)
        if os.path.lexists(dst) or (not stock_init and rel.startswith('System/Library/LaunchDaemons')):
            continue
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        os.symlink(target, dst)
    stage_hardware_bridges(stock_init and not clean)
    if clean:
        # the job list is in the port's own volume (stockjobs.py); launchd_cache_loader knows only this path
        cache = os.path.join(WORK, 'System/Library/xpc/launchd.plist')
        if os.path.lexists(cache):
            os.remove(cache)
        os.symlink(f'/{IMAGE_ROOT}/xpc/launchd.plist', cache)
        write_left_out(out[0] + '.left-out.txt', chosen)
    if not stock_init:
        # stage0 + userland/init/ jobs mode: replace Apple's stock plists and launchd cache with mkjobs.py output
        for rel in ('System/Library/NanoLaunchDaemons', 'System/Library/LaunchAngels', 'System/Library/xpc/launchd.plist'):
            path = os.path.join(WORK, rel)
            if os.path.isdir(path) and not os.path.islink(path):
                shutil.rmtree(path)
            elif os.path.lexists(path):
                os.remove(path)
        ld = os.path.join(WORK, 'System/Library/LaunchDaemons')
        if os.path.isdir(ld) and not os.path.islink(ld):
            shutil.rmtree(ld)
        jobs = os.environ.get('LAUNCHDAEMONS')
        if jobs:
            shutil.copytree(jobs, ld)
            angels = angels_placed()
            if angels:
                la = os.path.join(WORK, 'System/Library/LaunchAngels')
                os.makedirs(la, exist_ok=True)
                moved = 0
                for name in sorted(angels):
                    if os.path.exists(os.path.join(ld, name)):
                        os.replace(os.path.join(ld, name), os.path.join(la, name))
                        moved += 1
                print(f'mkimage26: {moved} launch angels in System/Library/LaunchAngels')
            write_job_cache(jobs)
        elif not os.path.lexists(ld):
            os.symlink('/darwin/LaunchDaemons', ld)
    if not minimal:
        stock_wallpapers()
        if os.environ.get('WALLPAPER', 'stock') != 'stock':
            default_wallpaper()
    if PRUNE and not TREE:
        trim_emoji()
    if not minimal:
        if not clean:
            package_prefix()
        user_apps()
        modem_firmware()
    for name in sorted(os.listdir(CACHE)) if os.path.isdir(CACHE) and not TREE else []:
        if name.endswith(('.symbols', '.atlas')):
            continue
        os.link(os.path.join(CACHE, name), os.path.join(WORK, CACHE_DIR, name))
    # SAPD_DIR (tools/sapd/build-ios.sh output): the on-phone SAP/Mescal signer (userland/components/apple-id/src/inject_mescal.m POSTs to it at
    # 127.0.0.1:8099). sapd and its 37 MB SAP asset cache are too big for the RAM ramdisk (the loader's
    # kernel+ramdisk download buffer is 62 MB), so they ride here on the darwin flash instead. The system part
    # is mounted read only, which is all sapd needs: readCache only reads when the files are present. rc.jobs
    # (userland/darwin/userland/root26-darwin.sh, STOREFRONT=1) starts it, and it sets HOME=/usr/local/sapd-home itself.
    sapd_dir = os.environ.get('SAPD_DIR')
    if sapd_dir:
        binary, cache = os.path.join(sapd_dir, 'sapd-ios'), os.path.join(sapd_dir, 'sap-cache')
        if os.path.isfile(binary) and os.path.isdir(cache):
            dst = os.path.join(WORK, 'usr/local/sapd')
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copy2(binary, dst)
            os.chmod(dst, 0o755)
            home = os.path.join(WORK, 'usr/local/sapd-home/Library/Caches/ipatool/sap')
            os.makedirs(os.path.dirname(home), exist_ok=True)
            shutil.copytree(cache, home)
            print(f'mkimage26: sapd + SAP cache placed at /usr/local/sapd (from {sapd_dir})')
        else:
            print(f'mkimage26: SAPD_DIR={sapd_dir} has no sapd-ios/sap-cache; sapd left out', file=sys.stderr)
    print(f'mkimage26: {len(chosen)} files ({stripped} arm64e Mach-Os rewritten by pacstrip), {lprojs} '
          f'.lproj directories, {"stock /sbin/launchd" if stock_init else "stage0 init"}, cache from {CACHE}')
    if TREE:
        print(f'mkimage26: the tree is {WORK}')
        return
    apfs_cmd = [sys.executable, APFS, '-z', '-o', out[0]]
    if full:
        apfs_cmd += ['--slack', '16384']
    apfs_cmd.append('System=' + WORK)
    subprocess.run(apfs_cmd, check=True)
    if os.path.getsize(out[0]) > 0xffffffff:
        # (--ram: "adb push" and "oem ramdisk append" bring what is past the 4 GiB of one fastboot download)
        if not METAL and not full and not RAM:
            raise SystemExit('System image exceeds fastboot\'s 4 GiB - 1 download limit')
        # (--full / --metal: an image for persistent flash or disk, past fastboot's 4 GiB RAM download limit)
        print(f'mkimage26: {os.path.getsize(out[0]) / 1e9:.2f} GB: ' +
              ('over the 4 GiB of one fastboot download' if RAM else 'persistent root image'))


if __name__ == '__main__':
    main()
