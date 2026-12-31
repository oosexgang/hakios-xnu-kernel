/*
 * libdarwin-sb.dylib: code of ours inside SpringBoard (see inject.c for how it gets there).
 *
 *   - The phone is "activated". SpringBoard asks mobileactivationd, which is not running (and
 *     could not talk to Apple anyway); without an answer it treats the device as bricked and
 *     shows the first-boot setup ("hello") instead of the lock screen.
 *   - The setup assistant is never needed, whatever the reason: nobody is going to go through
 *     it here.
 *   - SpringBoard starts a few seconds late where the kernel's boot-args say so (sb_delay=N;
 *     "xl run" does for the phone). /private/var is empty at every boot, so the applications
 *     are registered anew each time, one after another; one that is registered after
 *     SpringBoard has laid out the home screen ends up on a later page, and which one that is
 *     differs from boot to boot. On the phone that happens; under QEMU, where everything takes
 *     five times as long, it does not -- and there the delay is harmful: for a reason not yet
 *     found the window server then never takes our touch screen service for its own.
 *     (A wrapper program in the launchd job would be the obvious way to wait; launchd panics
 *     the system when a system job runs anything that is not Apple's.)
 *   - The picture SpringBoard keeps of an application that leaves the screen (for the application
 *     switcher and the next launch) is saved as JPEG or PNG, not as an ASTC texture: see
 *     snapshot_output_format().
 *   - Where CoreAnimation draws with its software renderer (QEMU; the phone without gpu=1) the
 *     "vibrant" views draw their content as it is: see plain_vibrancy().
 *   - A press of the side button that is long over is not taken for a long press (Siri) because
 *     SpringBoard was busy waking the display: see lock_long_press().
 *   - A long press on the lock screen's wallpaper does not open the poster switcher, which the
 *     window server here shows as a black screen (16.5; iOS 27 opens it): see poster_switcher_allowed().
 *   - Darwin notifications as a remote control, for scripts (rwtouch notify NAME):
 *       com.darwin.unlock      what the lock screen does after "swipe up to open"
 *       com.darwin.layers      write down the layers SpringBoard has on the screen: see layers()
 *       com.darwin.switcher    open the switcher of running applications: see switcher()
 *     In any other program given this library (INJECT in build.sh) only the last of them is
 *     answered, with that program's layers.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <math.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* where what is said goes: the standard error, which is the console's for SpringBoard (an application's is nowhere) */
static int say_fd = 2;

static void
say(const char *format, ...)
{
	char line[1280];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(say_fd, line, (size_t)n);
}

/*
 * Boot-arg touch_lat=1: a line for every turn of SpringBoard's main run loop -- when it woke up (a
 * touch, a timer, the display link ...), when CoreAnimation's commit of what that turn changed
 * began and when it was done (our observers just before and after its own, of order 2000000), in
 * microseconds of mach_absolute_time, as the other "tl:" lines (tools/latency.py, tools/frames.py):
 *   tl: a WOKE COMMIT DONE CPU CORE CORE2
 * (a commit with nothing in it takes some microseconds; one that sends changes, a good deal more), and the main
 * thread's own processor time across the turn, microseconds -- a turn much longer than that waited (for another
 * process, a lock, a core) --, and the core it woke up on and the one it ended on (TPIDR_EL0's processor number)
 * In another program (LAYERS=NAME, root26-darwin.sh) the same, as "tl: o PID WOKE COMMIT DONE", for the turns that
 * took 4 ms or more or whose commit took 1 ms or more: where an application's own main thread held its frames back
 * (Settings' list stopped for 100 to 230 ms after a fling, the window server given nothing to draw)
 */
#define CA_COMMIT_ORDER 2000000
static uint64_t main_woke, commit_began, main_cpu_ns;
static unsigned main_core;
static bool main_other;
static mach_timebase_info_data_t timebase;

static unsigned
core_now(void)
{
	uint64_t tpidr;

	__asm__ volatile("mrs %0, TPIDR_EL0" : "=r"(tpidr));
	return (unsigned)(tpidr & 0xfff);
}

static uint64_t
now_us(void)
{
	return mach_absolute_time() * timebase.numer / timebase.denom / 1000;
}

static void traits_turn(uint64_t turn_us);

static void
main_loop_turn(__unused CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
	if (activity == kCFRunLoopAfterWaiting) {
		main_woke = now_us();
		main_cpu_ns = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
		main_core = core_now();
	} else if (activity == kCFRunLoopBeforeWaiting && info == NULL) {
		commit_began = now_us();
	} else if (activity == kCFRunLoopBeforeWaiting && main_woke != 0) {
		uint64_t done = now_us();

		if (!main_other) {
			say("tl: a %llu %llu %llu %llu %u %u\n", main_woke, commit_began, done,
			    (clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - main_cpu_ns) / 1000, main_core, core_now());
			traits_turn(done - main_woke);
		} else if (done - main_woke >= 4000 || (commit_began >= main_woke && done - commit_began >= 1000)) {
			say("tl: o %d %llu %llu %llu\n", getpid(), main_woke, commit_began, done);
		}
		main_woke = 0;
	}
}

static void
watch_main_loop(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *arg;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (arg = strstr(args, "touch_lat=1")) == NULL ||
	    (arg != args && arg[-1] != ' ')) {
		return;
	}
	mach_timebase_info(&timebase);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, CA_COMMIT_ORDER - 1,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	{
		CFRunLoopObserverContext after = { .info = (void *)1 };

		CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true,
		    CA_COMMIT_ORDER + 1, main_loop_turn, &after), kCFRunLoopCommonModes);
	}
}

/*
 * "rwtouch open BUNDLE": the application with that bundle identifier opened, by name and not by where its icon is
 * (rc.jobs.fps tapped "the third row's second icon", which on this phone's home screen is Games, not Settings: the
 * runs that were to measure Settings' list measured Games crashing and the home screen under the swipes). rwtouch
 * writes the identifier to OPEN_REQUEST and posts com.darwin.open; LSApplicationWorkspace opens it, as a tap would.
 * With a colon in it, it is an address ("prefs:root=General&path=About": one page of Settings, so that a job list can
 * walk through them all and the log says which one stops the application).
 */
#define OPEN_REQUEST "/private/var/tmp/darwin-open"

static void
open_requested(void)
{
	char bundle[256];
	int fd = open(OPEN_REQUEST, O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, bundle, sizeof(bundle) - 1) : -1;
	Class workspace = objc_getClass("LSApplicationWorkspace");
	CFStringRef name;
	BOOL opened = NO;

	if (fd >= 0) {
		close(fd);
	}
	while (n > 0 && (bundle[n - 1] == '\n' || bundle[n - 1] == ' ')) {
		n--;
	}
	if (n <= 0 || workspace == Nil) {
		say("darwin: open: nothing to open (%s: %s)\n", OPEN_REQUEST, workspace == Nil ? "no LSApplicationWorkspace" : "empty");
		return;
	}
	bundle[n] = 0;
	name = CFStringCreateWithCString(NULL, bundle, kCFStringEncodingUTF8);
	if (name == NULL) {
		return;
	}
	if (strchr(bundle, ':') != NULL) {
		/* (-[SpringBoard applicationOpenURL:] is there and takes it, and nothing comes of it: UIKit's own way, whose
		 * answer says whether something did) */
		id shell = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("UIApplication"), sel_registerName("sharedApplication"));
		SEL way = sel_registerName("openURL:options:completionHandler:");
		CFURLRef url = CFURLCreateWithString(NULL, name, NULL);
		CFDictionaryRef none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		char *which = strdup(bundle);

		if (url != NULL && none != NULL && which != NULL && shell != nil &&
		    ((BOOL (*)(id, SEL, SEL))objc_msgSend)(shell, sel_registerName("respondsToSelector:"), way)) {
			say("darwin: open: %s asked for\n", bundle);
			((void (*)(id, SEL, id, id, void (^)(BOOL)))objc_msgSend)(shell, way, (id)url, (id)none, ^(BOOL done) {
				say("darwin: open: %s %s\n", which, done ? "opened" : "NOT opened");
				free(which);
			});
		} else {
			say("darwin: open: %s: no way to open an address here\n", bundle);
			free(which);
		}
		if (url != NULL) {
			CFRelease(url);
		}
		if (none != NULL) {
			CFRelease(none);
		}
		CFRelease(name);
		return;
	}
	/* (LSApplicationWorkspace's answer inside SpringBoard was NO and nothing opened: SpringBoard's own way first,
	 * -[UIApplication launchApplicationWithIdentifier:suspended:], which SpringBoard implements; then FrontBoard's
	 * service, which SpringBoard serves) */
	const char *how = "nothing";
	id app = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("UIApplication"), sel_registerName("sharedApplication"));
	SEL launch = sel_registerName("launchApplicationWithIdentifier:suspended:");
	if (app != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(app, sel_registerName("respondsToSelector:"), launch)) {
		opened = ((BOOL (*)(id, SEL, id, BOOL))objc_msgSend)(app, launch, (id)name, NO);
		how = "launchApplicationWithIdentifier:suspended:";
	}
	Class fbs = objc_getClass("FBSSystemService");
	if (!opened && fbs != Nil) {
		id service = ((id (*)(Class, SEL))objc_msgSend)(fbs, sel_registerName("sharedService"));
		SEL open = sel_registerName("openApplication:options:withResult:");
		if (service != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(service, sel_registerName("respondsToSelector:"), open)) {
			((void (*)(id, SEL, id, id, id))objc_msgSend)(service, open, (id)name, nil, nil);
			opened = YES;           /* (asked: its answer comes later, to no one) */
			how = "FBSSystemService";
		}
	}
	id w = ((id (*)(Class, SEL))objc_msgSend)(workspace, sel_registerName("defaultWorkspace"));
	if (!opened && w != nil) {
		opened = ((BOOL (*)(id, SEL, id))objc_msgSend)(w, sel_registerName("openApplicationWithBundleID:"), (id)name);
		how = "LSApplicationWorkspace";
	}
	say("darwin: open: %s %s (%s)\n", bundle, opened ? "opened" : "NOT opened", how);
	CFRelease(name);
}

/* ---- methods of SpringBoard's classes, replaced --------------------------------------------------- */

extern const void *_dyld_get_shared_cache_range(size_t *length);

#include "coremotion_fix.h"
#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/*
 * Replace -[CLASS SELECTOR] (or +[CLASS SELECTOR]: `kind` is that first character), whose code must now
 * be at the build's verified unslid address `expected` (what a replacement does depends on what the
 * original did). The original goes into *original_out (when that is not NULL) before the replacement is
 * set, because another thread can call the replacement at once; returns whether it was replaced.
 * (dyld interposing of the C functions underneath does not reach calls made from inside the
 * shared cache: there one library branches straight into the other.)
 */
static bool
replace_method_of_kind(char kind, const char *class_name, const char *selector, uintptr_t expected, IMP replacement,
    IMP *original_out)
{
	Class cls = objc_getClass(class_name);
	Method method = cls == NULL ? NULL : kind == '+' ? class_getClassMethod(cls, sel_registerName(selector)) :
	    class_getInstanceMethod(cls, sel_registerName(selector));
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != expected + slide) {
		say("darwin: %c[%s %s]: found %#lx, expected %#lx; left alone\n", kind, class_name, selector,
		    original ? (uintptr_t)original - slide : 0, expected);
		return false;
	}
	if (original_out != NULL) {
		*original_out = original;
	}
	method_setImplementation(method, replacement);
	return true;
}

static bool
replace_method(const char *class_name, const char *selector, uintptr_t expected, IMP replacement, IMP *original_out)
{
	return replace_method_of_kind('-', class_name, selector, expected, replacement, original_out);
}

/* UIKitCore 24B119 (iOS 27.2); the values below are unslid IMPs from its dyld shared cache. */
#if defined(DARWIN_IOS27)
#define UIDeviceBatteryLevelIMP             0x1855c6becUL
#define UIDeviceBatteryStateIMP             0x184c6c448UL
#define UIBatteryViewShowsPercentageIMP     0x184dd3838UL
#define UIBatteryViewSetShowsPercentageIMP  0x1847a8908UL
#define UIBatteryViewShouldShowBoltIMP      0x184d8deacUL
#define UIBatteryViewChargePercentIMP       0x184a90bbcUL
#define UIBatteryViewSetChargePercentIMP    0x184e58184UL
#else
#define UIDeviceBatteryLevelIMP             0x1897021b0UL
#define UIDeviceBatteryStateIMP             0x189209794UL
#define UIBatteryViewShowsPercentageIMP     0x189a9370cUL
#define UIBatteryViewSetShowsPercentageIMP  0x18926e150UL
#define UIBatteryViewShouldShowBoltIMP      0x189203e28UL
#define UIBatteryViewChargePercentIMP       0x189a935d8UL
#define UIBatteryViewSetChargePercentIMP    0x18928d310UL
#endif

/*
 * -[SBLockdownManager _setupActivationState] asks MobileActivation and keeps the answer in the
 * int at +8: 2 = activated, 1 = not, 3 = unknown; it stays 0 when there is no answer.
 */
#define LOCKDOWN_STATE(manager)         (*(int *)((char *)(manager) + 8))
#define LOCKDOWN_ACTIVATED              2

static void
setup_activation_state(id self, __unused SEL selector)
{
	LOCKDOWN_STATE(self) = LOCKDOWN_ACTIVATED;
}

/* -[SBSetupManager _setSetupRequiredReason:]: 0 = no need for the setup assistant */
static void (*original_set_setup_required_reason)(id self, SEL selector, long reason);
static int setup_wanted;                /* boot-arg setup=1: SpringBoard shows the setup assistant when it is not done */

static void
set_setup_required_reason(id self, SEL selector, long reason)
{
	if (reason != 0) {
		say("darwin: SpringBoard wants the setup assistant (reason %ld); not here\n", reason);
	}
	original_set_setup_required_reason(self, selector, 0);
}

/*
 * +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:] chooses the file format of the picture
 * SpringBoard takes of an application that leaves the screen: 0 = PNG, 1 and 2 = ATX (an ASTC texture),
 * 3 = JPEG. A device with a wide colour display that can decode ASTC gets ATX, and Darwin compresses it on
 * the processor: fast with the vector code of Apple's cores, but here it takes one core more than ten
 * seconds per picture (under QEMU; seconds on the phone) -- and all that time the application waits for
 * the answer, until the watchdog for scene updates (10 s, there is no setting to scale it) kills it:
 * no application survived going to the background. JPEG takes a fraction of a second; it has no
 * transparency, so a picture that needs it becomes a PNG (which is what Darwin itself does on a device
 * without ASTC).
 */
#define SNAPSHOT_FORMAT_PNG             0
#define SNAPSHOT_FORMAT_JPEG            3

static long
snapshot_output_format(__unused id self, __unused SEL selector, id snapshot)
{
	SEL opaque = sel_registerName("isImageOpaque");

	if (snapshot != NULL && class_getInstanceMethod(object_getClass(snapshot), opaque) != NULL &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(snapshot, opaque)) {
		return SNAPSHOT_FORMAT_JPEG;
	}
	return SNAPSHOT_FORMAT_PNG;
}

/* ---- battery state from the Qualcomm charger stack --------------------------------------------------- */

/*
 * Darwin reads battery level through UIDevice.batteryLevel and UIDevice.batteryState; SpringBoard's
 * status bar reads it the same way via SBBatteryController. Where the battery has no power source
 * of its own in the kernel (battery=1, the loader's way through Qualcomm's UEFI charger protocols),
 * we hook the UIDevice accessors to return what XNU publishes as kern.redwood.battery_soc (0..100)
 * and kern.redwood.battery_charging.
 * When the sysctl is missing (battery=1 not in boot-args, or the driver never started) we hand
 * back the value the real implementation computed; the status bar then shows whatever Darwin last
 * knew, which is better than crashing.
 * With adsp=1 the battery is a power source (the service DarwinBattery, an IOPMPowerSource:
 * iokit/Kernel/BoardBattery.cpp), which powerd reads like an iPhone's own, and from it Darwin knows
 * everything by itself; once that service is there, the hooks hand everything to Darwin's own code.
 */
static float  (*original_battery_level)(id self, SEL sel);
static long   (*original_battery_state)(id self, SEL sel);
static BOOL   (*original_battery_view_shows_percentage)(id self, SEL sel);
static void   (*original_battery_view_set_shows_percentage)(id self, SEL sel, BOOL shows);
static BOOL   (*original_battery_view_should_show_bolt)(id self, SEL sel);
static double (*original_battery_view_charge_percent)(id self, SEL sel);
static void   (*original_battery_view_set_charge_percent)(id self, SEL sel, double p);
static double (*original_ring_charging_level)(id self, SEL sel);

static int
sysctl_int(const char *name)
{
	int value = -1;
	size_t size = sizeof(value);

	sysctlbyname(name, &value, &size, NULL, 0);
	return value;
}

/* Is the battery a power source that Darwin reads by itself (see above)? Once it is, it stays one. */
static bool
battery_power_source(void)
{
	static bool found;
	io_service_t service;

	if (!found && (service = IOServiceGetMatchingService(0, IOServiceMatching("DarwinBattery"))) != 0) {
		IOObjectRelease(service);
		found = true;
	}
	return found;
}

/* UIDevice.batteryLevel: 0.0..1.0; -1.0 if monitoring not enabled */
static float
battery_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_level ? original_battery_level(self, sel) : -1.0f;
	}
	return (float)soc / 100.0f;
}

/* UIDevice.batteryState: 0=unknown 1=unplugged 2=charging 3=full */
static long
battery_state(id self, SEL sel)
{
	int charging = sysctl_int("kern.redwood.battery_charging");
	int present = sysctl_int("kern.redwood.battery_present");
	int plugged = sysctl_int("kern.redwood.battery_charger_present");
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (charging == -1 || present == -1 || plugged == -1 || soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_state ? original_battery_state(self, sel) : 0;
	}
	if (!present) return 0;
	if (plugged && soc >= 100) return 3;
	return charging ? 2 : 1;
}

/*
 * UIKitCore's status-bar view has its own presentation policy, separate from UIDevice. With the power
 * source it is Darwin's own again: the switch Battery Percentage in Settings > Battery, which the image
 * turns on (SBShowBatteryPercentage in userland/var/mobile/Library/Preferences/com.apple.springboard.plist).
 */
static BOOL
battery_view_shows_percentage(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return YES;
	return original_battery_view_shows_percentage ? original_battery_view_shows_percentage(self, sel) : NO;
}

static void
battery_view_set_shows_percentage(id self, SEL sel, BOOL shows)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	original_battery_view_set_shows_percentage(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? YES : shows);
}

static BOOL
battery_view_should_show_bolt(id self, SEL sel)
{
	int charging = sysctl_int("kern.redwood.battery_charging");
	int present = sysctl_int("kern.redwood.battery_present");
	int plugged = sysctl_int("kern.redwood.battery_charger_present");

	if (charging != -1 && present != -1 && plugged != -1 && !battery_power_source()) return charging && present && plugged;
	return original_battery_view_should_show_bolt ? original_battery_view_should_show_bolt(self, sel) : NO;
}

/*
 * The actual number the status bar draws. _UIBatteryView keeps the fill fraction (0.0..1.0) in
 * chargePercent; it is set through setChargePercent: and read back for layout. Darwin feeds it from
 * BatteryCenter / IOPowerSources, which is empty on this phone, so without us it sits near zero
 * (the "1%" the user saw). We override both sides: setChargePercent: so the stored value is ours
 * no matter who writes it, and the getter so any layout path that reads it agrees.
 */
static double
battery_view_charge_percent(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_battery_view_charge_percent ? original_battery_view_charge_percent(self, sel) : 0.0;
}

static void
battery_view_set_charge_percent(id self, SEL sel, double p)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	original_battery_view_set_charge_percent(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? (double)soc / 100.0 : p);
}

/* The big charging ring on the lock screen (CoverSheet) reads its fill level the same way. */
static double
ring_charging_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.redwood.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_ring_charging_level ? original_ring_charging_level(self, sel) : 0.0;
}

/* Keep SpringBoard's normal battery observers awake while the XNU cache changes. */
static void
battery_post_notifications(void)
{
	Class uidev = objc_getClass("UIDevice");
	Class notification_center = objc_getClass("NSNotificationCenter");
	id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, sel_registerName("currentDevice")) : nil;
	id center = notification_center ? ((id (*)(Class, SEL))objc_msgSend)(notification_center,
	    sel_registerName("defaultCenter")) : nil;

	if (center != nil && !battery_power_source()) {
		SEL post = sel_registerName("postNotificationName:object:");
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryLevelDidChangeNotification"), device);
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryStateDidChangeNotification"), device);
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		battery_post_notifications();
	});
}

/* ---- the lock screen's clock without a GPU ------------------------------------------------------- */

#define DARWIN_GL "/darwin/lib/libdarwin-gl.dylib"

/*
 * Does the window server draw on a GPU? With Metal when the accelerator names a Metal plug-in (boot-arg metal=1:
 * MetalPluginName on IOAcceleratorES, MiniIOMobileFramebuffer.cpp -- the GSI's GPU, reims-vgpu's over the phone's
 * Vulkan, has nothing else to be found by); with OpenGL ES otherwise, the same question, asked the same way, as
 * opengl_es() in inject.c.
 */
static bool
gpu_draws(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;

	gpu = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"));
	if (gpu != 0) {
		CFTypeRef plugin = IORegistryEntryCreateCFProperty(gpu, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0);

		IOObjectRelease(gpu);
		if (plugin != NULL) {
			CFRelease(plugin);
			return true;
		}
	}
	if (access(DARWIN_GL, R_OK) != 0) {
		return false;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				return argument[3] != '0';
			}
		}
	}
	gpu = IOServiceGetMatchingService(0, IOServiceMatching("DarwinGPU"));
	if (gpu != 0) {
		IOObjectRelease(gpu);
	}
	return gpu != 0;
}

/*
 * The clock of the lock screen is a "vibrant" view (BSUIVibrancyEffectView in BaseBoardUI): its
 * digits are not drawn, they are a mask -- a copy of them through a colour matrix that keeps red
 * as alpha -- through which the filter vibrantColorMatrix lets the wallpaper behind come out
 * lighter; and a gradient over the whole screen, red at the top, tones the wallpaper down the
 * same way. On the GPU that is what is seen (eagl.c draws the two filters). CoreAnimation's
 * software renderer shows neither: the digits come out red, and the top of the wallpaper as it
 * was. Why was not found out; that renderer is in QuartzCore, not here.
 * Such views have a switch, the user default BSUIVibrancyEffectViewDisabled: with it they show
 * their content as it is drawn, the clock in plain white. It is set for this run of SpringBoard
 * alone (nothing is written), and only where the software renderer draws.
 */
static void
plain_vibrancy(void)
{
	if (gpu_draws()) {
		return;
	}
	CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
	say("darwin: SpringBoard: no GPU draws, vibrant views are plain (the lock screen's clock is white)\n");
}

/* ---- the side button's long press ---------------------------------------------------------------- */

/*
 * -[SBLockHardwareButton longPress:] is what the side button's long press recognizer calls: Siri
 * (here, its "turn on Siri" sheet, nobody having turned it on). The recognizer is a timer of
 * SpringBoard's own: started when the main thread sees the press, stopped when it sees the release
 * -- and a release it has not got round to is no release. A press of the side button with the
 * display off wakes the display from inside the handling of that very press, which on an iPhone
 * takes no time. Here it takes as long as the software renderer needs for the first picture of the
 * lock screen: a tenth of a second on the phone, a second under QEMU. That is longer than a long
 * press, so there every wake by the button (and by a tap, which is a press of that button made in
 * inject.c) ended with Siri's sheet over the lock screen, however short the press had been.
 * Where the button's events come from -- inject.c, in backboardd -- it is known whether the button
 * is still held; a long press of a button that is not is dropped here.
 */
#define GESTURE_BEGAN                   1       /* UIGestureRecognizerState */
#define GESTURE_ENDED                   3       /* and cancelled, failed after it */

static void (*original_lock_long_press)(id self, SEL selector, id recognizer);

static bool
lock_button_held(void)
{
	static int token = NOTIFY_TOKEN_INVALID;
	uint64_t state = 0;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.darwin.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return true;
	}
	/* 1 = released; held, or not known: as SpringBoard has it */
	return notify_get_state(token, &state) != NOTIFY_STATUS_OK || state != 1;
}

static void
lock_long_press(id self, SEL selector, id recognizer)
{
	static bool dropping;
	SEL state_selector = sel_registerName("state");
	long state = recognizer != NULL && class_getInstanceMethod(object_getClass(recognizer), state_selector) != NULL ?
	    ((long (*)(id, SEL))objc_msgSend)(recognizer, state_selector) : 0;

	if (state == GESTURE_BEGAN) {
		dropping = !lock_button_held();
		if (dropping) {
			say("darwin: SpringBoard: a long press of the side button, which was released long ago: dropped\n");
		}
	}
	if (dropping) {
		if (state >= GESTURE_ENDED) {
			dropping = false;
		}
		return;
	}
	original_lock_long_press(self, selector, recognizer);
}

/* ---- remote control ------------------------------------------------------------------------------ */

#define UNLOCK_SOURCE_COVER_SHEET       24      /* what the lock screen itself passes */

static void
unlock(void)
{
	Class cls = objc_getClass("SBLockScreenManager");
	SEL shared = sel_registerName("sharedInstance"), locked = sel_registerName("isUILocked");
	SEL unlock_ui = sel_registerName("unlockUIFromSource:withOptions:");
	id manager;

	if (cls == NULL || class_getClassMethod(cls, shared) == NULL || class_getInstanceMethod(cls, locked) == NULL ||
	    class_getInstanceMethod(cls, unlock_ui) == NULL) {
		say("darwin: unlock: SBLockScreenManager is not what it was\n");
		return;
	}
	manager = ((id (*)(Class, SEL))objc_msgSend)(cls, shared);
	if (manager == NULL) {
		say("darwin: unlock: no lock screen manager yet\n");
	} else if (!((BOOL (*)(id, SEL))objc_msgSend)(manager, locked)) {
		say("darwin: unlock: not locked\n");
	} else {
		BOOL done = ((BOOL (*)(id, SEL, long, id))objc_msgSend)(manager, unlock_ui, UNLOCK_SOURCE_COVER_SHEET, NULL);

		say("darwin: unlock: asked, answer %d\n", done);
	}
}

/*
 * The poster switcher: on Darwin 16 a long press on the lock screen's wallpaper shrinks it into a
 * row of posters to choose from or customize. The row is PosterBoard's, an application scene of
 * that process which the lock screen hosts (CSPosterSwitcherViewController, a CALayerHost of the
 * context of PosterBoard's window over an opaque black layer). PosterBoard does lay it out -- its
 * window has the posters, "Customize" and "+", the hosted context is that window's, the scene is
 * in the foreground -- but the window server draws nothing of that context, with either
 * renderer, so what is left is the black layer under it, until a swipe up takes the switcher
 * away. Why is not known: the display is not in secure mode, SpringBoard counts the user as
 * authenticated, the same nesting of hosted contexts works for the wallpaper itself.
 * Until it is, the switcher is not offered, the way SpringBoard itself withholds it where it has
 * none (an iPad, Guided Access): its policy says the capability is not there, and the long press
 * does nothing.
 *
 * iOS 27 (DARWIN_POSTER_SWITCHER=1, userland/darwin/userland/inj26.sh): offered as iOS offers it. There the long
 * press restarted SpringBoard ("process was nil" in -[SBApplicationSceneUpdateTransaction
 * _notifyObserversOfClientConnection:]) as long as PosterBoard ran as a system daemon, a process
 * FrontBoard did not know; it is a launch angel again (userland/darwin/tools/mkimage26.py), started in the user's
 * domain as on an iPhone, and the switcher opens: the row of posters with "Customize" and "+", and a
 * swipe up takes it away. Boot-arg poster_switcher=0 withholds it, poster_switcher=1 offers it.
 */
#ifndef DARWIN_POSTER_SWITCHER
#define DARWIN_POSTER_SWITCHER  0
#endif
static BOOL (*original_poster_switcher_allowed)(id self, SEL selector, id *explanation);

static BOOL
poster_switcher_allowed(id self, SEL selector, id *explanation)
{
	static int wanted = -1;         /* offered as iOS offers it: DARWIN_POSTER_SWITCHER, or boot-arg poster_switcher=0/1 */

	if (wanted < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at = NULL;

		wanted = DARWIN_POSTER_SWITCHER;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0) {
			for (at = strstr(args, "poster_switcher="); at != NULL && at != args && at[-1] != ' ';
			    at = strstr(at + 1, "poster_switcher=")) {
			}
		}
		if (at != NULL && (at[16] == '0' || at[16] == '1')) {
			wanted = at[16] == '1';
		}
	}
	if (wanted && original_poster_switcher_allowed != NULL) {
		return original_poster_switcher_allowed(self, selector, explanation);
	}
	if (explanation != NULL) {
		*explanation = (id)CFSTR("the poster switcher is not shown here (see inject_sb.c)");
	}
	return NO;
}

/*
 * What SpringBoard has put on the screen, as CoreAnimation has it: every layer of every window, a
 * line each -- class and name, place, opacity, what it shows (an image, a colour, another
 * process's layers), and what is done to it: its filters by type with their inputs, in order,
 * the compositing filter, the mask. That is where a picture that comes out wrong on one renderer
 * and right on another is described: the same description goes to both.
 */
#define SEND(type, object, name)        ((type (*)(id, SEL))objc_msgSend)((id)(object), sel_registerName(name))
#define SEND1(type, object, name, argument_type, argument) \
	((type (*)(id, SEL, argument_type))objc_msgSend)((id)(object), sel_registerName(name), argument)

static const char *layers_of = "";               /* in another program than SpringBoard: " of" and its name */

static const char *
text_of(id object)
{
	id text = object ? SEND(id, object, "description") : NULL;

	return text ? SEND(const char *, text, "UTF8String") : "-";
}

/*
 * The switcher of running applications lays a wash of wallpaper over every card behind the front
 * one, above the dimming: -[SBAppSwitcherPageView _createOrDestroyWallpaperOverlayView] makes it,
 * PaperBoardUI fills it from the image provider of the wallpaper, and the result is drawn at about
 * fifteen per cent (the layer tree: SBWallpaperEffectView at opacity 0.1497 -> PBUIFakeBlurView ->
 * PBUIWallpaperView -> PBUISnapshotReplicaView -> a UIImageView).
 *
 * Here there is no picture of the wallpaper to put in it. The wallpaper itself is drawn live by
 * PosterBoard, in another process, and hosted into SpringBoard's layer tree; SpringBoard has no
 * bitmap of it, and nothing ever bakes one -- after three and a half minutes of an idle phone
 * /var/mobile/Library holds sixty directories and not one of them is PaperBoard, PosterBoard or
 * Wallpaper. So the provider hands over a placeholder: 846 x 1827 pixels of one colour,
 * (179, 77, 179), which CoreAnimation compresses to ASTC and draws over the two cards on the left
 * at 14.9 per cent. That is what made them purple instead of merely dimmed.
 *
 * The dimming itself is right and stays: two draws of a flat black at 11.4 per cent, which is the
 * shadow one expects to see. Only the wash is left out, because a wash of a colour that is not the
 * wallpaper's is worse than no wash at all. When something here can give PaperBoardUI a real
 * picture of the wallpaper, this hook is what should go -- and until then switcher_wallpaper=1
 * among the boot-args puts it back as Darwin asks for it, so that whoever works on the wallpaper can
 * see at once whether their picture arrives, without rebuilding an image to find out.
 */
static void (*original_switcher_wallpaper_overlay)(id self, SEL selector);

static void
switcher_wallpaper_overlay(id self, SEL selector)
{
	static int wanted = -1;         /* boot-arg switcher_wallpaper=1: have it back, placeholder and all */
	static unsigned told;

	if (wanted < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		wanted = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
		    (at = strstr(args, "switcher_wallpaper=1")) != NULL && (at == args || at[-1] == ' ');
	}
	if (told++ == 0) {
		say("darwin: the switcher's wash of wallpaper is %s\n", wanted ?
		    "drawn as Darwin asks (switcher_wallpaper=1)" : "left out: there is no picture of the wallpaper for it");
	}
	if (wanted) {
		original_switcher_wallpaper_overlay(self, selector);
	}
}

/*
 * SIRI'S ORB, which is where SpringBoard dies on this port.
 *
 * -[SpringBoard applicationDidFinishLaunching:] builds the banner manager, which builds
 * SBAssistantController, which builds Siri's presentation controller, whose -prewarmOrbViewShaders
 * makes a SUICOrbView whose -_updateMetalTextureRasterSize: asks Metal for something Metal will not
 * give: _MTLReportFailure, then abort. 48 times in the boot of 21 October, every 8.3 seconds, with
 * backboardd alive throughout for the first time.
 *
 * The message Metal reported is in none of our logs -- SpringBoard's own os_log output never
 * reaches them, where backboardd's did -- so this stands one frame above the fall and says what the
 * process has to work with: whether MTLCreateSystemDefaultDevice() answers in SpringBoard at all,
 * and with which class. That one line separates two very different diseases: our device never
 * reaching this process, and our device reaching it and refusing something.
 *
 * With siri_orb=0 among the boot-args the prewarm is skipped. That fixes nothing and is not meant
 * to: it asks what SpringBoard does NEXT, which is the only way to see the wall behind this one
 * while this one still stands.
 */
static void (*original_prewarm_orb_view_shaders)(id self, SEL selector);

static bool
boot_arg_is_set(const char *word)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
	    (at = strstr(args, word)) != NULL && (at == args || at[-1] == ' ');
}

static void
prewarm_orb_view_shaders(id self, SEL selector)
{
	static int skip = -1;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id device = create ? create() : nil;

	if (skip < 0) {
		skip = boot_arg_is_set("siri_orb=0");
	}
	if (create == NULL) {
		say("darwin: Siri's orb: MTLCreateSystemDefaultDevice is not even a symbol here\n");
	} else {
		say("darwin: Siri's orb prewarms its shaders; MTLCreateSystemDefaultDevice() = %s\n",
		    device ? object_getClassName(device) : "nil");
	}
	if (skip) {
		say("darwin: Siri's orb: the prewarm is skipped (siri_orb=0), so what follows is the next wall\n");
		return;
	}
	original_prewarm_orb_view_shaders(self, selector);
	say("darwin: Siri's orb: the prewarm RETURNED -- it did not abort this time\n");
}

/*
 * Control Center's glass, kept from one presentation to the next (boot-arg cc_glass=0: as Apple has it, given back).
 *
 * iOS 26's glass is taken down from a view that is not visible, unless the view's trait InvisibilitySuppressesGlass
 * says otherwise. Control Center's presentation provider (CCUIOverlayStatusBarPresentationProvider, and the slide-up
 * one) sets it to 2 ("no") on each module's container at the start of a presentation -- the modules start out
 * invisible and are to have their glass as they come in -- and back to 0 (as UIKit decides) when the dismissal is
 * cleaned up, which with Control Center gone takes the glass of all of them down. So every dismissal took twelve
 * containers' glass apart (some 55 ms of SpringBoard's main thread, 3 December, sb_traits=1) and every presentation
 * built it again before its first frame (80-90 ms of the 230-270 between the touch and that frame). Apple's trade is
 * memory for that time, on processors two to three times faster than these; here the time is the worse of the two.
 * The value 0 that the cleanup sets (-cleanupForDismissal, which hands back what is left to do) is left out, to a view
 * of Control Center's own: the containers keep 2, their glass stays, and the next presentation's 2 is no change at all. (Their window is hidden while Control Center is dismissed, so glass kept costs no drawing.)
 */
#define CC_PROVIDERS 2
static const char *const cc_provider_names[CC_PROVIDERS] = { "CCUIOverlayStatusBarPresentationProvider", "CCUIOverlaySlideUpPresentationProvider" };
static IMP cc_original_cleanups[CC_PROVIDERS];
static void (*original_set_invisibility_suppresses_glass)(id, SEL, unsigned long long);
static bool cc_cleaning_up;
static unsigned cc_glass_kept;

static bool
is_control_centers(id view)
{
	return strncmp(object_getClassName(view), "CCUI", 4) == 0;
}

static void
set_invisibility_suppresses_glass(id self, SEL selector, unsigned long long value)
{
	/* (in the cleanup itself, or from what it handed on to be done later: a view of Control Center's own either way) */
	if (value == 0 && (cc_cleaning_up || is_control_centers(self))) {
		if (cc_glass_kept++ < 13) {
			say("darwin: Control Center: the glass of %s kept (%s; cc_glass=0 would take it down)\n", object_getClassName(self),
			    cc_cleaning_up ? "in the cleanup" : "after it");
		}
		return;
	}
	original_set_invisibility_suppresses_glass(self, selector, value);
}

static id
cc_cleanup(id self, SEL selector)
{
	/* (the nearest of the providers the object's class is or comes from: a subclass finds this in its superclass) */
	for (Class c = object_getClass(self); c != NULL; c = class_getSuperclass(c)) {
		for (unsigned i = 0; i < CC_PROVIDERS; i++) {
			if (cc_original_cleanups[i] != NULL && c == objc_getClass(cc_provider_names[i])) {
				id done;

				cc_cleaning_up = true;
				done = ((id (*)(id, SEL))cc_original_cleanups[i])(self, selector);
				cc_cleaning_up = false;
				return done;
			}
		}
	}
	return nil;
}

/*
 * And its status bar, kept as well (boot-arg cc_statusbar=0: built for each presentation, as Apple has it). The header of
 * Control Center (CCUIHeaderPocketView) holds the status bar it shows on top -- a CCUIStatusBar -- in its mode 1:
 * -setMode:orientationHint: takes the old one away and makes a new one whenever the mode changes, and
 * -[CCUIMainViewController _endDismissalWithUUID:animated:] sets mode 0 once Control Center is gone (and hidden). So each
 * presentation's mode 1 made a status bar anew: made, registered with the status bar server as it went into the window,
 * given all the server's data and laid out item by item -- a third of SpringBoard's turn between the touch and the
 * first frame (waitstack=sbfull, 3 December: 31 % of 363 samples of nine openings). The mode 0 of the dismissal's end
 * is left out: the header keeps its status bar, hidden with the rest of Control Center, and the next presentation's
 * mode 1 is no change.
 */
static IMP cc_original_end_dismissal, cc_original_set_mode;
static bool cc_ending_dismissal;
static unsigned cc_modes_kept;

static void
cc_end_dismissal(id self, SEL selector, id uuid, bool animated)
{
	cc_ending_dismissal = true;
	((void (*)(id, SEL, id, bool))cc_original_end_dismissal)(self, selector, uuid, animated);
	cc_ending_dismissal = false;
}

static void
cc_header_set_mode(id self, SEL selector, unsigned long long mode, long long hint)
{
	if (cc_ending_dismissal && mode == 0) {
		if (cc_modes_kept++ < 3) {
			say("darwin: Control Center: its status bar kept (cc_statusbar=0 would take it down)\n");
		}
		return;
	}
	((void (*)(id, SEL, unsigned long long, long long))cc_original_set_mode)(self, selector, mode, hint);
}

static void
control_center_status_bar_kept(void)
{
	Method end = class_getInstanceMethod(objc_getClass("CCUIMainViewController"), sel_registerName("_endDismissalWithUUID:animated:"));
	Method mode = class_getInstanceMethod(objc_getClass("CCUIHeaderPocketView"), sel_registerName("setMode:orientationHint:"));

	if (boot_arg_is_set("cc_statusbar=0")) {
		say("darwin: Control Center: its status bar is made again for each presentation (cc_statusbar=0)\n");
		return;
	}
	if (end == NULL || mode == NULL || strcmp(method_getTypeEncoding(end), "v28@0:8@16B24") != 0 ||
	    strcmp(method_getTypeEncoding(mode), "v32@0:8Q16q24") != 0) {
		say("darwin: Control Center: -_endDismissalWithUUID:animated: %s, -[CCUIHeaderPocketView setMode:orientationHint:] %s: "
		    "its status bar is made again for each presentation\n", end ? method_getTypeEncoding(end) : "not there",
		    mode ? method_getTypeEncoding(mode) : "not there");
		return;
	}
	cc_original_end_dismissal = method_setImplementation(end, (IMP)cc_end_dismissal);
	cc_original_set_mode = method_setImplementation(mode, (IMP)cc_header_set_mode);
	say("darwin: Control Center: its status bar is kept between presentations\n");
}

static void
control_center_glass_kept(void)
{
	static bool done;
	Method set = class_getInstanceMethod(objc_getClass("UIView"), sel_registerName("_setInvisibilitySuppressesGlass:"));
	const char *types = set != NULL ? method_getTypeEncoding(set) : NULL;
	unsigned found = 0;

	if (done || objc_getClass(cc_provider_names[0]) == NULL) {
		return;
	}
	done = true;
	control_center_status_bar_kept();
	if (boot_arg_is_set("cc_glass=0")) {
		say("darwin: Control Center: its glass is taken down at each dismissal (cc_glass=0)\n");
		return;
	}
	if (types == NULL || strcmp(types, "v24@0:8Q16") != 0) {
		say("darwin: Control Center: -[UIView _setInvisibilitySuppressesGlass:] is %s: its glass is taken down as before\n",
		    types ? types : "not there");
		return;
	}
	for (unsigned i = 0; i < CC_PROVIDERS; i++) {
		Class provider = objc_getClass(cc_provider_names[i]);
		Method cleanup = provider != NULL ? class_getInstanceMethod(provider, sel_registerName("cleanupForDismissal")) : NULL;

		/* (its own method, not one inherited: replacing an inherited one would replace it for the superclass too) */
		if (cleanup == NULL || class_getSuperclass(provider) == NULL ||
		    class_getInstanceMethod(class_getSuperclass(provider), sel_registerName("cleanupForDismissal")) == cleanup ||
		    strcmp(method_getTypeEncoding(cleanup), "@16@0:8") != 0) {
			continue;
		}
		cc_original_cleanups[i] = method_setImplementation(cleanup, (IMP)cc_cleanup);
		found++;
	}
	if (found == 0) {
		say("darwin: Control Center: no -cleanupForDismissal of its presentation providers: its glass is taken down as before\n");
		return;
	}
	original_set_invisibility_suppresses_glass = (void (*)(id, SEL, unsigned long long))method_setImplementation(set,
	    (IMP)set_invisibility_suppresses_glass);
	say("darwin: Control Center: its glass is kept between presentations (%u of %u providers)\n", found, CC_PROVIDERS);
}

/*
 * SiriUIActivation arrives only when SpringBoard first wants Siri, which is after everything else
 * this library replaces at startup. So this waits for the class rather than for a named image: the
 * notifier runs once per image already loaded and once per image afterwards, and the first time the
 * class is there the replacement goes in.
 */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t image_slide)
{
	static bool tried;      /* (once: an address that did not match the first time will not match on a later image) */

	control_center_glass_kept();         /* (ControlCenterUI: there from the start, but its classes are waited for as Siri's) */
	if (tried || objc_getClass("SiriPresentationViewController") == NULL) {
		return;
	}
	tried = true;
	replace_method("SiriPresentationViewController", "prewarmOrbViewShaders", 0x1f0144c30UL, (IMP)prewarm_orb_view_shaders,
	    (IMP *)&original_prewarm_orb_view_shaders);
	say("darwin: Siri's orb: the prewarm is %s\n",
	    original_prewarm_orb_view_shaders ? "watched" : "NOT watched (the address moved)");
}

static void
layer_filter(id filter, const char *what, int depth)
{
	static const char *const inputs[] = { "inputColorMatrix", "inputRadius", "inputAmount", "inputColor", "inputAngle",
		                              "inputPremultipliedValues", "inputNormalizeEdges", "inputReversed" };
	char line[1024];
	size_t n;

	if (!class_respondsToSelector(object_getClass(filter), sel_registerName("type"))) {
		say("darwin: layers%s: %*s  %s %s\n", layers_of, 2 * depth, "", what, text_of(filter));     /* a name alone */
		return;
	}
	n = (size_t)snprintf(line, sizeof(line), "%s %s \"%s\"%s", what, text_of(SEND(id, filter, "type")),
	    text_of(SEND(id, filter, "name")), SEND(BOOL, filter, "isEnabled") ? "" : " (disabled)");
	for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]) && n < sizeof(line); i++) {
		id key = SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, inputs[i]);
		id value = SEND1(id, filter, "valueForKey:", id, key);
		float m[20];

		if (value == NULL) {
			continue;
		}
		if (i == 0 && class_respondsToSelector(object_getClass(value), sel_registerName("CAColorMatrixValue"))) {
			SEND1(void, value, "getValue:", void *, m);
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s [%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g | "
			    "%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g]", inputs[i], m[0], m[1], m[2], m[3], m[4], m[5], m[6],
			    m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], m[16], m[17], m[18], m[19]);
		} else {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s %s", inputs[i], text_of(value));
		}
	}
	say("darwin: layers%s: %*s  %s\n", layers_of, 2 * depth, "", line);
}

/* (what snprintf says it would have written, held to the buffer: else the next size left wraps round) */
#define HELD_MORE(n) ((n) = (n) >= sizeof(more) ? sizeof(more) - 1 : (n))
/*
 * How deep layer_line() goes: each level is a frame of more than a kilobyte and a half (more, flat) on the main
 * thread's stack, which is 1 MB; a tree (or a chain of masks) deeper than this is said to be, not walked.
 */
#define LAYERS_DEPTH_MAX 128

static void
layer_line(id layer, const char *role, int depth)
{
	struct { double x, y, w, h; } frame = SEND(typeof(frame), layer, "frame");
	const char *class_name = object_getClassName(layer);
	id contents = SEND(id, layer, "contents"), filters = SEND(id, layer, "filters"), mask = SEND(id, layer, "mask");
	id compositing = SEND(id, layer, "compositingFilter"), sublayers = SEND(id, layer, "sublayers");
	id background = SEND(id, layer, "backgroundFilters");
	void *colour = SEND(void *, layer, "backgroundColor");
	char more[1024] = "";
	size_t n = 0;

	if (SEND(BOOL, layer, "isHidden")) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HIDDEN"); HELD_MORE(n);
	}
	if (contents != NULL) {
		id text = (id)CFCopyDescription((CFTypeRef)contents);
		const char *from = text_of(text);
		char flat[300];
		size_t k = 0;

		/*
		 * What a CGImage says about itself runs over several lines -- its colour space, how big
		 * it is, how its pixels are laid out -- and all of that is worth having on the one line,
		 * because the size and the colour space are the first things to look at when a picture
		 * comes out wrong. Every run of spaces and newlines becomes one space.
		 */
		while (from != NULL && *from != 0 && k + 1 < sizeof(flat)) {
			if (*from == ' ' || *from == '\n' || *from == '\t' || *from == '\r') {
				if (k > 0 && flat[k - 1] != ' ') {
					flat[k++] = ' ';
				}
				from++;
				continue;
			}
			flat[k++] = *from++;
		}
		flat[k] = 0;
		n += (size_t)snprintf(more + n, sizeof(more) - n, " contents %s", flat); HELD_MORE(n);
		CFRelease((CFTypeRef)text);
	}
	if (contents != NULL && class_respondsToSelector(object_getClass(layer), sel_registerName("contentsMultiplyColor")) &&
	    SEND(void *, layer, "contentsMultiplyColor") != NULL) {
		id text = (id)CFCopyDescription(SEND(void *, layer, "contentsMultiplyColor"));
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " times %.40s", numbers ? numbers : "?"); HELD_MORE(n);
		CFRelease((CFTypeRef)text);
	}
	if (colour != NULL) {
		id text = (id)CFCopyDescription(colour);
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " colour %.40s", numbers ? numbers : "?"); HELD_MORE(n);
		CFRelease((CFTypeRef)text);
	}
	if (strcmp(class_name, "CAPortalLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " PORTAL of %p%s%s", (void *)SEND(id, layer, "sourceLayer"),
		    SEND(BOOL, layer, "hidesSourceLayer") ? " (hides it)" : "", SEND(BOOL, layer, "matchesOpacity") ? " (its opacity)" : ""); HELD_MORE(n);
	} else if (strcmp(class_name, "CABackdropLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " BACKDROP group \"%s\" scale %g%s", text_of(SEND(id, layer, "groupName")),
		    SEND(double, layer, "scale"), SEND(BOOL, layer, "captureOnly") ? " (capture only)" : ""); HELD_MORE(n);
	} else if (strcmp(class_name, "CAGradientLayer") == 0) {
		struct { double x, y; } from = SEND(typeof(from), layer, "startPoint"), to = SEND(typeof(to), layer, "endPoint");
		id colours = SEND(id, layer, "colors");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " GRADIENT %s from %g,%g to %g,%g at %.40s:", text_of(SEND(id, layer, "type")),
		    from.x, from.y, to.x, to.y, text_of(SEND(id, layer, "locations"))); HELD_MORE(n);
		for (long i = 0; colours != NULL && i < SEND(long, colours, "count") && n < sizeof(more); i++) {
			id text = (id)CFCopyDescription((CFTypeRef)SEND1(id, colours, "objectAtIndex:", long, i));
			const char *numbers = strstr(text_of(text), "( ");

			n += (size_t)snprintf(more + n, sizeof(more) - n, " %.30s", numbers ? numbers : "?"); HELD_MORE(n);
			CFRelease((CFTypeRef)text);
		}
	} else if (strcmp(class_name, "CAShapeLayer") == 0) {
		void *stroke = SEND(void *, layer, "strokeColor"), *fill = SEND(void *, layer, "fillColor");
		id text_stroke = stroke ? (id)CFCopyDescription(stroke) : NULL, text_fill = fill ? (id)CFCopyDescription(fill) : NULL;
		const char *ns = text_stroke ? strstr(text_of(text_stroke), "( ") : NULL, *nf = text_fill ? strstr(text_of(text_fill), "( ") : NULL;

		n += (size_t)snprintf(more + n, sizeof(more) - n, " SHAPE line %g stroke %.30s fill %.30s ends %g-%g", SEND(double, layer,
		    "lineWidth"), ns ? ns : "-", nf ? nf : "-", SEND(double, layer, "strokeStart"), SEND(double, layer, "strokeEnd")); HELD_MORE(n);
		if (text_stroke != NULL) {
			CFRelease((CFTypeRef)text_stroke);
		}
		if (text_fill != NULL) {
			CFRelease((CFTypeRef)text_fill);
		}
	} else if (strcmp(class_name, "CALayerHost") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HOST of context %#x%s%s", SEND(unsigned, layer, "contextId"),
		    SEND(BOOL, layer, "inheritsSecurity") ? " (inherits security)" : "",
		    SEND(BOOL, layer, "rendersAsynchronously") ? " (asynchronously)" : ""); HELD_MORE(n);
	}
	{
		/* the view a layer belongs to, which is the only thing that names a layer UIKit left
		   unnamed -- and the switcher's wash of wallpaper is such a layer */
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " of %s", object_getClassName(delegate)); HELD_MORE(n);
		}
	}
	{
		id keys = SEND(id, layer, "animationKeys");

		if (SEND(BOOL, layer, "shouldRasterize")) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " RASTERIZED"); HELD_MORE(n);
		}
		for (long i = 0; keys != NULL && i < SEND(long, keys, "count") && n < sizeof(more); i++) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, "%s%s", i == 0 ? " ANIMATIONS " : ",",
			    text_of(SEND1(id, keys, "objectAtIndex:", long, i))); HELD_MORE(n);
		}
	}
	say("darwin: layers%s: %*s%s%s %p \"%s\" %g,%g %gx%g opacity %g%s\n", layers_of, 2 * depth, "", role, class_name, (void *)layer,
	    text_of(SEND(id, layer, "name")), frame.x, frame.y, frame.w, frame.h, (double)SEND(float, layer, "opacity"), more);
	for (long i = 0; filters != NULL && i < SEND(long, filters, "count"); i++) {
		layer_filter(SEND1(id, filters, "objectAtIndex:", long, i), "filter", depth);
	}
	for (long i = 0; background != NULL && i < SEND(long, background, "count"); i++) {
		layer_filter(SEND1(id, background, "objectAtIndex:", long, i), "background filter", depth);
	}
	if (compositing != NULL) {
		layer_filter(compositing, "compositing filter", depth);
	}
	if (depth >= LAYERS_DEPTH_MAX && (mask != NULL || (sublayers != NULL && SEND(long, sublayers, "count") > 0))) {
		say("darwin: layers%s: %*s  (its mask and sublayers left out: deeper than %d)\n", layers_of, 2 * depth, "",
		    LAYERS_DEPTH_MAX);
		return;
	}
	if (mask != NULL) {
		layer_line(mask, "MASK ", depth + 1);
	}
	for (long i = 0; sublayers != NULL && i < SEND(long, sublayers, "count"); i++) {
		layer_line(SEND1(id, sublayers, "objectAtIndex:", long, i), "", depth + 1);
	}
}

/* Every WKWebView under a view: whether WebKit takes it for one in the background, its web process and whether that answers. */
static void
web_views(id view, int depth)
{
	Class web = objc_getClass("WKWebView");
	id subviews;
	bool is_web = false;

	if (view == NULL || depth > 40) {
		return;
	}

	for (Class c = object_getClass(view); web != NULL && c != NULL && !is_web; c = class_getSuperclass(c)) {
		is_web = c == web;
	}
	if (is_web) {
		SEL background = sel_registerName("_isBackground"), pid = sel_registerName("_webProcessIdentifier");
		SEL responsive = sel_registerName("_webProcessIsResponsive");

		say("darwin: layers%s: a WKWebView %p: in the background %s, web process %d, responsive %s, in a window %s, hidden %s\n",
		    layers_of, (void *)view, class_respondsToSelector(object_getClass(view), background) ?
		    (SEND(BOOL, view, "_isBackground") ? "YES" : "no") : "?", class_respondsToSelector(object_getClass(view), pid) ?
		    SEND(int, view, "_webProcessIdentifier") : -1, class_respondsToSelector(object_getClass(view), responsive) ?
		    (SEND(BOOL, view, "_webProcessIsResponsive") ? "yes" : "NO") : "?", SEND(id, view, "window") ? "yes" : "NO",
		    SEND(BOOL, view, "isHidden") ? "YES" : "no");
	}
	subviews = SEND(id, view, "subviews");
	for (long i = 0; subviews != NULL && i < SEND(long, subviews, "count"); i++) {
		web_views(SEND1(id, subviews, "objectAtIndex:", long, i), depth + 1);
	}
}

static void
layers(void)
{
	Class window = objc_getClass("UIWindow");
	SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	id windows = window && class_getClassMethod(window, all) ? ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, all, 1, 1) : NULL;
	id application = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id authentication = application && class_respondsToSelector(object_getClass(application),
	    sel_registerName("authenticationController")) ? SEND(id, application, "authenticationController") : NULL;

	say("darwin: layers%s: %ld windows\n", layers_of, windows ? SEND(long, windows, "count") : 0L);
	if (authentication != NULL) {
		/* (each asked only where the controller has it: Darwin 27's has no inSecureDisplayMode, and asking it ended
		 * SpringBoard, an unrecognized selector, at every com.darwin.layers) */
		Class controller = object_getClass(authentication);
		int authenticated = class_respondsToSelector(controller, sel_registerName("isAuthenticated")) ?
		    SEND(BOOL, authentication, "isAuthenticated") : -1;
		int passcode = class_respondsToSelector(controller, sel_registerName("hasPasscodeSet")) ?
		    SEND(BOOL, authentication, "hasPasscodeSet") : -1;
		int secure = class_respondsToSelector(controller, sel_registerName("inSecureDisplayMode")) ?
		    SEND(BOOL, authentication, "inSecureDisplayMode") : -1;

		say("darwin: layers: the user is %s, %s passcode, the display %s\n",
		    authenticated < 0 ? "?" : authenticated ? "authenticated" : "NOT authenticated",
		    passcode < 0 ? "? a" : passcode ? "a" : "no", secure < 0 ? "? in secure mode" : secure ? "in secure mode" : "not in secure mode");
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		id w = SEND1(id, windows, "objectAtIndex:", long, i);
		id scene = class_respondsToSelector(object_getClass(w), sel_registerName("windowScene")) ? SEND(id, w, "windowScene") : NULL;
		id context = class_respondsToSelector(object_getClass(w), sel_registerName("_boundContext")) ? SEND(id, w, "_boundContext") : NULL;

		say("darwin: layers%s: window %s level %g, context %#x (%ssecure, %u commits), scene %s (activation state %ld)\n",
		    layers_of, object_getClassName(w), SEND(double, w, "windowLevel"), context ? SEND(unsigned, context, "contextId") : 0,
		    context && SEND(BOOL, context, "isSecure") ? "" : "not ", context ? (unsigned)SEND(unsigned long long, context, "commitId") : 0,
		    scene ? text_of(SEND(id, scene, "_persistenceIdentifier")) : "none", scene ? SEND(long, scene, "activationState") : -1L);
		layer_line(SEND(id, w, "layer"), "", 1);
	}
	if (application != NULL) {
		say("darwin: layers%s: the application's state %ld (0 active, 1 inactive, 2 in the background)\n", layers_of,
		    SEND(long, application, "applicationState"));
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		web_views(SEND1(id, windows, "objectAtIndex:", long, i), 0);
	}
	say("darwin: layers%s: end\n", layers_of);
}

/*
 * The switcher of running applications, on the notification com.darwin.switcher (rwtouch notify).
 * A drag up from the bottom edge is the way to it on a phone, but the touches a script puts in do
 * not reach Darwin's system gestures -- nothing comes of such a drag, not even going home -- and two
 * presses of the home button only go home (there is no home button on a phone of this shape, and
 * what is sent as one goes home and no more). SpringBoard opens it itself for anything that is
 * not a gesture (a hardware keyboard, accessibility): SBMainSwitcherControllerCoordinator, which
 * is one for the whole program, takes "activate the main switcher not interactively, from this
 * source". The source is an analytics label; zero is "none", which is what the ones that have no
 * gesture behind them pass.
 * As it stands this is not enough: with three applications running it answers that it took the
 * request (source 0, animated and not animated alike) and the screen does not change -- the
 * application in front stays, and SpringBoard says nothing more. So the switcher still cannot be
 * reached from a script; what is left to try is the transition with a window scene
 * (_activateSwitcherValidatorWithEventLabel:animated:windowScene:), which is what its own
 * gestures use.
 */
static void
switcher(void)
{
	Class coordinator = objc_getClass("SBMainSwitcherControllerCoordinator");
	SEL activate = sel_registerName("activateMainSwitcherNoninteractivelyWithSource:animated:");
	/* (any program can post the notification: what this build's SpringBoard has not got is not asked of it) */
	id shared = coordinator != NULL && class_getClassMethod(coordinator, sel_registerName("sharedInstance")) != NULL ?
	    SEND(id, coordinator, "sharedInstance") : NULL;
	Method method = shared != NULL ? class_getInstanceMethod(object_getClass(shared), activate) : NULL;
	char source_type[2] = "", animated_type[2] = "";

	if (method == NULL) {
		say("darwin: the switcher: %s has no %s\n",
		    coordinator != NULL ? "SBMainSwitcherControllerCoordinator" : "nothing", sel_getName(activate));
		return;
	}
	/* the source is passed as an integer and animated as a BOOL: a method that takes anything else is left alone */
	method_getArgumentType(method, 2, source_type, sizeof(source_type));
	method_getArgumentType(method, 3, animated_type, sizeof(animated_type));
	if (method_getNumberOfArguments(method) != 4 || source_type[0] == 0 || strchr("qQlLiI", source_type[0]) == NULL ||
	    (animated_type[0] != 'B' && animated_type[0] != 'c')) {
		say("darwin: the switcher: %s takes %s here; left alone\n", sel_getName(activate),
		    method_getTypeEncoding(method) != NULL ? method_getTypeEncoding(method) : "?");
		return;
	}
	say("darwin: the switcher: opening it (%s, %s)\n", object_getClassName(shared),
	    method_getTypeEncoding(method) != NULL ? method_getTypeEncoding(method) : "?");
	/*
	 * It answers whether it took the request. The source is an analytics label and not every one
	 * of them is allowed from every state, so they are tried in turn until one is taken.
	 */
	/*
	 * Not animated: the animated one is taken and then nothing comes of it -- the transition it
	 * starts is the gesture's to carry, and there is no gesture here.
	 */
	for (long source = 0; source < 10; source++) {
		BOOL taken = ((BOOL (*)(id, SEL, long, BOOL))objc_msgSend)(shared, activate, source, NO);

		say("darwin: the switcher: from source %ld: %s\n", source, taken ? "taken" : "refused");
		if (taken) {
			return;
		}
	}
}

/*
 * Control Center's glyphs whole from its first frames. Its modules and their parts fade in as it
 * comes down: opacity animations, mostly springs that take up to a second to settle at 1. While a
 * layer's opacity is below 1, the window server's OpenGL ES renderer draws the vibrant glyphs in it
 * from a flattened copy that lacks the strokes composited against what is behind them, and draws them
 * whole only at full opacity: the strokes of the media controls, orientation lock, screen mirroring
 * and Focus came in only when the springs had settled, at the end of the presentation. (On an iPhone
 * they are whole all along.) So in Control Center's window an opacity animation is replaced with an
 * eased-out fade of cc_fade=MS between the same values: the modules still fade in and out, and are at
 * full opacity, glyphs whole, after a few frames. Off by default (Darwin's own animations stay as they
 * are; the real fix belongs in the drawing, not in the animations): a workaround, for checks only.
 */
#define CC_FADE_MS      0
static void (*original_add_animation_cc)(id self, SEL selector, id animation, id key);
static double cc_fade_s = CC_FADE_MS / 1000.0;
static unsigned cc_fades;

static bool
in_control_center(id layer)
{
	for (int depth = 0; layer != NULL && depth < 64; depth++) {
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL && strcmp(object_getClassName(delegate), "SBControlCenterWindow") == 0) {
			return true;
		}
		layer = SEND(id, layer, "superlayer");
	}
	return false;
}

static void
add_animation_cc(id self, SEL selector, id animation, id key)
{
	Class basic = objc_getClass("CABasicAnimation");
	id path = animation != NULL && class_respondsToSelector(object_getClass(animation), sel_registerName("keyPath")) ?
	    SEND(id, animation, "keyPath") : NULL;

	if (path != NULL && strcmp(text_of(path), "opacity") == 0 &&
	    class_respondsToSelector(object_getClass(animation), sel_registerName("fromValue")) && in_control_center(self)) {
		id fade = SEND1(id, basic, "animationWithKeyPath:", id, path);
		id ease = SEND1(id, objc_getClass("CAMediaTimingFunction"), "functionWithName:", id,
		    SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, "easeOut"));

		SEND1(void, fade, "setFromValue:", id, SEND(id, animation, "fromValue"));
		SEND1(void, fade, "setToValue:", id, SEND(id, animation, "toValue"));
		SEND1(void, fade, "setByValue:", id, SEND(id, animation, "byValue"));
		SEND1(void, fade, "setAdditive:", BOOL, SEND(BOOL, animation, "isAdditive"));
		SEND1(void, fade, "setBeginTime:", double, SEND(double, animation, "beginTime"));
		SEND1(void, fade, "setFillMode:", id, SEND(id, animation, "fillMode"));
		SEND1(void, fade, "setRemovedOnCompletion:", BOOL, SEND(BOOL, animation, "isRemovedOnCompletion"));
		SEND1(void, fade, "setDelegate:", id, SEND(id, animation, "delegate"));
		SEND1(void, fade, "setDuration:", double, cc_fade_s);
		SEND1(void, fade, "setTimingFunction:", id, ease);
		if (cc_fades++ < 3) {
			say("darwin: Control Center: an opacity animation of %.3f s (%s) made a fade of %.3f s\n",
			    SEND(double, animation, "duration"), object_getClassName(animation), cc_fade_s);
		}
		animation = fade;
	}
	original_add_animation_cc(self, selector, animation, key);
}

static void
control_center_fades(const char *arguments)
{
	const char *setting = strstr(arguments, "cc_fade=");
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (setting != NULL) {
		cc_fade_s = atof(setting + 8) / 1000.0;
	}
	if (cc_fade_s <= 0 || add == NULL) {
		return;
	}
	original_add_animation_cc = (void (*)(id, SEL, id, id))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_animation_cc);
}

/*
 * Boot-arg sb_traits=1, with touch_lat=1 (a diagnostic): where SpringBoard's trait changes go. UIKit processes a view's
 * changed traits when the view's layer is next laid out after they changed -- the view moved into a window or out of
 * one, an override set --, in -[UIView _performPreLayoutUpdateOfLayer:], and that calls what was registered for them
 * (iOS 26's glass registers there and rebuilds its views). (The processing itself, _processChangesFromOldTraits:...,
 * is a direct method on 27.2, out of the runtime's reach; these two are not.) The time of each outermost such call
 * is added up by the view's class, and at the end of a main loop turn of 100 ms and more the classes that took most
 * are said, with the traits that had changed for the one call that took longest (as -_traitCollectionDidChangeInternal:
 * was told them: its description's first two words are the collections before and after):
 *   darwin: traits: a TURN ms turn: N calls, MS ms of it; CLASS COUNT/MS ms, ...
 *   darwin: traits: longest CLASS MS ms: + TRAIT (now) - TRAIT (before) ...
 */
static bool traits_on;
static unsigned traits_depth, traits_kinds, traits_calls;
static struct { const char *name; unsigned calls; uint64_t us; } traits_by[64];
static uint64_t traits_us, traits_longest_us;
static const char *traits_longest_class;
static CFTypeRef traits_old, traits_new, traits_pending_old, traits_pending_new;
static unsigned traits_flags, traits_pending_flags;     /* the description's last five Bools, a hex digit each */
static uint64_t traits_tokens[4], traits_pending_tokens[4];     /* and its set of changed trait tokens, as bits */
static void (*original_pre_layout)(id, SEL, id);
static void (*original_traits_changed)(id, SEL, const void *);

static void
traits_drop(CFTypeRef *a, CFTypeRef *b)
{
	if (*a != NULL) CFRelease(*a);
	if (*b != NULL) CFRelease(*b);
	*a = *b = NULL;
}

static void
traits_changed(id self, SEL selector, const void *description)
{
	if (traits_depth != 0 && traits_pending_old == NULL && description != NULL) {
		const id *words = description;

		if (words[0] != nil && words[1] != nil) {
			const uint8_t *flags = (const uint8_t *)description + 56;

			traits_pending_old = CFRetain((CFTypeRef)words[0]);
			traits_pending_new = CFRetain((CFTypeRef)words[1]);
			traits_pending_flags = (unsigned)flags[0] << 16 | (unsigned)flags[1] << 12 | (unsigned)flags[2] << 8 | (unsigned)flags[3] << 4 | flags[4];
			memcpy(traits_pending_tokens, &words[3], sizeof(traits_pending_tokens));
		}
	}
	original_traits_changed(self, selector, description);
}

static void
pre_layout(id self, SEL selector, id layer)
{
	if (traits_depth++ != 0) {
		original_pre_layout(self, selector, layer);
		traits_depth--;
		return;
	}
	const uint64_t began = now_us();
	original_pre_layout(self, selector, layer);
	const uint64_t us = now_us() - began;
	const char *name = object_getClassName(self);
	unsigned k;

	traits_depth--;
	traits_calls++;
	traits_us += us;
	for (k = 0; k < traits_kinds && traits_by[k].name != name; k++) {
	}
	if (k == traits_kinds && traits_kinds < sizeof(traits_by) / sizeof(traits_by[0])) {
		traits_by[traits_kinds++] = (typeof(traits_by[0])){ name, 0, 0 };
	}
	if (k < traits_kinds) {
		traits_by[k].calls++;
		traits_by[k].us += us;
	}
	if (us > traits_longest_us && traits_pending_old != NULL) {
		traits_drop(&traits_old, &traits_new);
		traits_old = traits_pending_old;
		traits_new = traits_pending_new;
		traits_flags = traits_pending_flags;
		memcpy(traits_tokens, traits_pending_tokens, sizeof(traits_tokens));
		traits_pending_old = traits_pending_new = NULL;
		traits_longest_us = us;
		traits_longest_class = name;
	}
	traits_drop(&traits_pending_old, &traits_pending_new);
}

/*
 * The name of a trait token (a bit of the change's set): +[UITraitCollection _nameForTraitToken:], a direct method of
 * 27.2's UIKitCore (the class, then the token -- an NSNumber of the bit's place --; no selector), called where 24B119 has it when its code is what was read
 * there (its first instruction, pacibsp, is pacstrip's to rewrite: the next three are compared)
 */
#define NAME_FOR_TRAIT_TOKEN    0x1855d04a8UL

static const char *
trait_token_name(unsigned token, char *name, size_t size)
{
	const uint32_t *code = (const uint32_t *)(NAME_FOR_TRAIT_TOKEN + slide);
	CFStringRef text;

	if (slide == 0 || code[1] != 0xd10143ffu || code[2] != 0xa9034ff4u || code[3] != 0xa9047bfdu) {
		snprintf(name, size, "#%u", token);
		return name;
	}
	long value = token;
	CFNumberRef number = CFNumberCreate(NULL, kCFNumberLongType, &value);

	text = ((CFStringRef (*)(Class, CFNumberRef))(uintptr_t)code)(objc_getClass("UITraitCollection"), number);
	CFRelease(number);
	if (text == NULL || !CFStringGetCString(text, name, (CFIndex)size, kCFStringEncodingUTF8)) {
		snprintf(name, size, "#%u?", token);
	}
	return name;
}

static void
traits_turn(uint64_t turn_us)
{
	if (!traits_on || traits_calls == 0) {
		return;
	}
	if (turn_us >= 100000) {
		char line[1024];
		int at = snprintf(line, sizeof(line), "darwin: traits: a %llu ms turn: %u calls, %llu ms of it;", (unsigned long long)turn_us / 1000,
		    traits_calls, (unsigned long long)traits_us / 1000);

		for (unsigned shown = 0; shown < 10; shown++) {
			unsigned best = traits_kinds;

			for (unsigned k = 0; k < traits_kinds; k++) {
				if (traits_by[k].calls != 0 && (best == traits_kinds || traits_by[k].us > traits_by[best].us)) best = k;
			}
			if (best == traits_kinds || at >= (int)sizeof(line) - 1) break;
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %s %u/%.1f ms", traits_by[best].name, traits_by[best].calls,
			    traits_by[best].us / 1000.0);
			traits_by[best].calls = 0;
		}
		say("%s\n", line);
		if (traits_old != NULL) {
			static char change[2048], changed[1024];
			CFStringRef text = (CFStringRef)((id (*)(id, SEL, id, id))objc_msgSend)((id)objc_getClass("UITraitCollection"),
			    sel_registerName("_descriptionForChangeFromTraitCollection:toTraitCollection:"), (id)traits_old, (id)traits_new);
			id set = ((id (*)(id, SEL, id))objc_msgSend)((id)traits_new, sel_registerName("changedTraitsFromTraitCollection:"), (id)traits_old);
			CFStringRef set_text = set != nil ? (CFStringRef)SEND(id, set, "description") : NULL;

			if (text == NULL || !CFStringGetCString(text, change, sizeof(change), kCFStringEncodingUTF8)) strlcpy(change, "?", sizeof(change));
			if (set_text == NULL || !CFStringGetCString(set_text, changed, sizeof(changed), kCFStringEncodingUTF8)) strlcpy(changed, "?", sizeof(changed));
			for (char *c = change; *c; c++) if (*c == '\n') *c = ' ';
			for (char *c = changed; *c; c++) if (*c == '\n') *c = ' ';
			char names[512] = "", name[128];
			for (unsigned bit = 0; bit < 256; bit++) {
				if (traits_tokens[bit / 64] >> (bit % 64) & 1) {
					strlcat(names, " ", sizeof(names));
					strlcat(names, trait_token_name(bit, name, sizeof(name)), sizeof(names));
				}
			}
			snprintf(line, sizeof(line), "darwin: traits: longest %s %.1f ms: flags %05x tokens%s; change %s; changed %s",
			    traits_longest_class, traits_longest_us / 1000.0, traits_flags, names, change, changed);
			say("%s\n", line);
		}
	}
	traits_drop(&traits_old, &traits_new);
	traits_kinds = traits_calls = 0;
	traits_us = traits_longest_us = 0;
}

static void
trait_changes_timed(void)
{
	Class view = objc_getClass("UIView");
	Method pre = class_getInstanceMethod(view, sel_registerName("_performPreLayoutUpdateOfLayer:"));
	Method changed = class_getInstanceMethod(view, sel_registerName("_traitCollectionDidChangeInternal:"));
	const char *pre_types = pre != NULL ? method_getTypeEncoding(pre) : NULL;
	const char *changed_types = changed != NULL ? method_getTypeEncoding(changed) : NULL;

	if (!boot_arg_is_set("sb_traits=1")) {
		return;
	}
	/* (one object, and one pointer: anything else, and the calls would not be passed on as they came) */
	if (pre_types == NULL || strcmp(pre_types, "v24@0:8@16") != 0 || changed_types == NULL || changed_types[0] != 'v' ||
	    (strstr(changed_types, "@0:8^") == NULL && strstr(changed_types, "@0:8r^") == NULL)) {
		say("darwin: traits: not timed (%s, %s)\n", pre_types ? pre_types : "no pre-layout update", changed_types ? changed_types : "no trait change");
		return;
	}
	original_traits_changed = (void (*)(id, SEL, const void *))method_setImplementation(changed, (IMP)traits_changed);
	original_pre_layout = (void (*)(id, SEL, id))method_setImplementation(pre, (IMP)pre_layout);
	traits_on = true;
	say("darwin: traits: timed by class\n");
}

/*
 * Open the tweak loader of the package manager's prefix, when there is one. Nothing here depends on
 * it: without a prefix (or without ElleKit in it) the file is not there and this does nothing.
 * Whether its tweaks are opened is the loader's to say: not with the boot-arg notweaks=1, nor in a
 * SpringBoard started after one that did not get far past opening them (userland/components/tweaks/inject_tweaks.c).
 */
#define DARWIN_TWEAK_LOADER    "/darwin/lib/libdarwin-tweaks.dylib"

static void
load_tweaks(void)
{
	struct stat st;

	if (stat("/var/jb/usr/lib/TweakInject", &st) != 0) {
		return;                 /* no package manager's prefix here, so no tweaks */
	}
	if (dlopen(DARWIN_TWEAK_LOADER, RTLD_NOW | RTLD_GLOBAL) == NULL) {
		say("darwin: the tweak loader %s: %s\n", DARWIN_TWEAK_LOADER, dlerror());
	} else {
		say("darwin: tweaks: %s opened\n", DARWIN_TWEAK_LOADER);
	}
}

/*
 * The frame rates SpringBoard's display links ask for. After a page of the home screen settles, something of
 * SpringBoard's goes on drawing at exactly 30 a second for most of a second (its run loop and the window server's
 * frames 33.3 ms apart, tl: a and tl: g). It is UIKit's: the display link of UIViewInProcessAnimationManager, which
 * runs the animations done in the application's own process, asks for 20..30. With dl_max=1 (the default) the rates
 * asked of that one are dropped and it runs at the panel's rate; on an iPhone with ProMotion the lower rate saves
 * power, here the panel refreshes at 120 whatever is drawn. The other display links keep what they ask (the clock's
 * 10 and 60, the motion effects' 32): run at 120 they woke SpringBoard six times as often for nothing.
 * With touch_lat=1 every display link made and every rate asked of one is said ("darwin: display link ...").
 */
typedef struct {
	float minimum, maximum, preferred;
} frame_rate_range;

static id (*original_display_link_with)(id self, SEL selector, id target, SEL action);
static void (*original_set_fps)(id self, SEL selector, long fps);
static void (*original_set_range)(id self, SEL selector, frame_rate_range range);
static bool dl_say, dl_max = true;
static unsigned dl_said;
#define DL_SAY_MAX 300
#define DL_FULL_FOR "UIViewInProcessAnimationManager"
static char dl_full;                    /* the key of the mark a display link made for DL_FULL_FOR carries */

/* (a mark on the link itself: UIKit makes one of these for every animation, and a list of them filled up at once) */
static bool
full_rate(id link)
{
	return dl_max && objc_getAssociatedObject(link, &dl_full) != NULL;
}

static const char *
caller(const void *address, char *buffer, size_t size)
{
	Dl_info info;
	const char *image;

	if (dladdr(address, &info) == 0 || info.dli_fname == NULL) {
		snprintf(buffer, size, "%p", address);
		return buffer;
	}
	image = strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname;
	snprintf(buffer, size, "%s+%#lx", image, (unsigned long)((uintptr_t)address - (uintptr_t)info.dli_fbase));
	return buffer;
}

static id
display_link_with(id self, SEL selector, id target, SEL action)
{
	id link = original_display_link_with(self, selector, target, action);
	char who[256];

	if (link != NULL && target != NULL && strcmp(object_getClassName(target), DL_FULL_FOR) == 0) {
		objc_setAssociatedObject(link, &dl_full, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	}
	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("darwin: display link %p made for -[%s %s] by %s\n", (void *)link, target ? object_getClassName(target) : "nil",
		    action ? sel_getName(action) : "", caller(__builtin_return_address(0), who, sizeof(who)));
	}
	return link;
}

/*
 * iOS 27 runs SpringBoard's own animations through AnimationKit (InProcessAnimationManager), whose display links it makes
 * itself (not through +displayLinkWithTarget:selector:, so never marked above) and asks a rate by the animation's speed:
 * a page of the home screen settling after the finger is lifted asked for 20..120, 30 a second, and went at exactly 30
 * (frames 33.3 ms apart, the window server's work 3 ms of them, 27.11: animA). That is ProMotion's power saving --
 * UIKit's C2LowRefreshRateEnabled -- on a panel that refreshes at 120 whatever is drawn, and the phone it passes for
 * has a 60 Hz panel and no lower rates at all. So a display link AnimationKit sets a rate on is marked as UIKit's in-process
 * one is, and runs at the panel's rate (dl_max=1, the default).
 */
static void
mark_animationkit_link(id link, const void *caller_address)
{
	Dl_info info;

	if (dl_max && link != NULL && !full_rate(link) && dladdr(caller_address, &info) != 0 && info.dli_fname != NULL &&
	    strstr(info.dli_fname, "/AnimationKit.framework/") != NULL) {
		objc_setAssociatedObject(link, &dl_full, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	}
}

static void
set_fps(id self, SEL selector, long fps)
{
	char who[256];

	mark_animationkit_link(self, __builtin_return_address(0));

	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("darwin: display link %p asked for %ld a second%s by %s\n", (void *)self, fps, full_rate(self) ? " (dropped)" : "",
		    caller(__builtin_return_address(0), who, sizeof(who)));
	}
	original_set_fps(self, selector, full_rate(self) ? 0 : fps);
}

static void
set_range(id self, SEL selector, frame_rate_range range)
{
	char who[256];

	mark_animationkit_link(self, __builtin_return_address(0));

	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("darwin: display link %p asked for %.0f..%.0f, %.0f a second%s by %s\n", (void *)self, range.minimum,
		    range.maximum, range.preferred, full_rate(self) ? " (dropped)" : "", caller(__builtin_return_address(0), who, sizeof(who)));
	}
	if (full_rate(self)) {
		range = (frame_rate_range){ 0, 0, 0 };
	}
	original_set_range(self, selector, range);
}

static bool
boot_arg(const char *arguments, const char *name)
{
	const char *at = strstr(arguments, name);

	return at != NULL && (at == arguments || at[-1] == ' ');
}

/*
 * The animations SpringBoard hands the window server (an application opening from its icon and closing to it, the
 * home screen coming back, folders): the window server moves them at the rate each asks for (CAAnimation's
 * preferredFrameRateRange). Through Metal (the plug-in) it keeps to that, and what asks for nothing went at 24 a
 * second -- frames exactly 41.7 ms apart with the GPU 0.3 ms busy each; through OpenGL ES it did not. With anim_max=1
 * every animation added to a layer of SpringBoard's asks for 80..120 (a copy of it: one already added is read-only,
 * and setting it raised). touch_lat=1 says the first ones and what they asked, and each that has no end, with the layers
 * it is in: one on the screen has the window server drawing for as long as it stays there, touched or not.
 */
static void (*original_add_animation)(id self, SEL selector, id animation, id key);
static bool anim_max;
static unsigned anim_said, anim_endless_said;

/* The layers from LAYER up to a view's, and from that view on whoever is asked next: its superviews and their controllers. */
static void
say_where(unsigned number, id layer)
{
	char where[200] = "";
	size_t used = 0;
	id at = layer, view = NULL;

	for (; at != NULL && view == NULL; at = SEND(id, at, "superlayer")) {
		id owner = SEND(id, at, "delegate");

		view = owner != NULL && class_respondsToSelector(object_getClass(owner), sel_registerName("nextResponder")) ? owner : NULL;
	}
	for (at = view; ; at = SEND(id, at, "nextResponder")) {
		const char *name = at != NULL ? object_getClassName(at) : "";

		if (at == NULL || used + strlen(name) + 5 > sizeof(where)) {
			if (used != 0) {
				say("darwin: animation without an end, %u: %s\n", number, where);
			}
			used = 0;
		}
		if (at == NULL) {
			return;
		}
		used += (size_t)snprintf(where + used, sizeof(where) - used, "in %s ", name);
	}
}

static void
say_endless(id layer, id animation, id key)
{
	double seconds;
	unsigned number;

	if (!class_respondsToSelector(object_getClass(animation), sel_registerName("repeatCount"))) {
		return;
	}
	seconds = ((double (*)(id, SEL))objc_msgSend)(animation, sel_registerName("duration"));
	if (!(((float (*)(id, SEL))objc_msgSend)(animation, sel_registerName("repeatCount")) >= 1000) &&
	    !(((double (*)(id, SEL))objc_msgSend)(animation, sel_registerName("repeatDuration")) >= 3600)) {
		return;
	}
	if ((number = ++anim_endless_said) > 60) {
		return;
	}
	say("darwin: animation without an end, %u: %s (%s), %.2f s a turn\n", number, object_getClassName(animation), key != NULL ? text_of(key) : "", seconds);
	/* (a little later: what is being made now is put on the screen after this) */
	CFRetain((CFTypeRef)layer);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		say_where(number, layer);
		CFRelease((CFTypeRef)layer);
	});
}

static void
add_animation_full_rate(id self, SEL selector, id animation, id key)
{
	SEL range_of = sel_registerName("preferredFrameRateRange"), set_range_of = sel_registerName("setPreferredFrameRateRange:");

	if (dl_say && animation != NULL) {
		say_endless(self, animation, key);
	}
	if (animation != NULL && class_respondsToSelector(object_getClass(animation), set_range_of)) {
		frame_rate_range asked = ((frame_rate_range (*)(id, SEL))objc_msgSend)(animation, range_of);

		if (dl_say && anim_said++ < 40) {
			say("darwin: animation %s (%s) asked for %.0f..%.0f, %.0f a second\n", object_getClassName(animation),
			    key != NULL ? text_of(key) : "", asked.minimum, asked.maximum, asked.preferred);
		}
		if (anim_max && (asked.maximum == 0 || asked.maximum < 120 || asked.minimum < 80)) {
			id copy = SEND(id, animation, "copy");

			((void (*)(id, SEL, frame_rate_range))objc_msgSend)(copy, set_range_of, (frame_rate_range){ 80, 120, 120 });
			original_add_animation(self, selector, copy, key);
			SEND(void, copy, "release");
			return;
		}
	}
	original_add_animation(self, selector, animation, key);
}

static void
animation_rates(const char *arguments)
{
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	anim_max = !boot_arg(arguments, "anim_max=0");
	if ((!anim_max && !dl_say) || add == NULL) {
		return;
	}
	original_add_animation = (void (*)(id, SEL, id, id))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_animation_full_rate);
	if (anim_max) {
		say("darwin: SpringBoard's animations ask for 80..120 a second (anim_max=0 to cap)\n");
	}
}

/* two type encodings alike but for the offsets and sizes in them, which are the compiler's to choose */
static bool
same_types(const char *a, const char *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}
	for (;;) {
		while (*a >= '0' && *a <= '9') a++;
		while (*b >= '0' && *b <= '9') b++;
		if (*a != *b) {
			return false;
		}
		if (*a == 0) {
			return true;
		}
		a++, b++;
	}
}

static void
display_link_rates(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class link = objc_getClass("CADisplayLink");
	Method made, fps, range;

	if (link == NULL || sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	dl_say = boot_arg(arguments, "touch_lat=1");
	dl_max = !boot_arg(arguments, "dl_max=0");
	animation_rates(arguments);
	if (!dl_say && !dl_max) {
		return;
	}
	/* (in each, the original is kept before the replacement is set: another thread can call it at once) */
	if ((made = class_getClassMethod(link, sel_registerName("displayLinkWithTarget:selector:"))) != NULL) {
		original_display_link_with = (id (*)(id, SEL, id, SEL))method_getImplementation(made);
		method_setImplementation(made, (IMP)display_link_with);
	}
	if ((fps = class_getInstanceMethod(link, sel_registerName("setPreferredFramesPerSecond:"))) != NULL) {
		original_set_fps = (void (*)(id, SEL, long))method_getImplementation(fps);
		method_setImplementation(fps, (IMP)set_fps);
	}
	/* set_range takes the range as three floats by value: with any other argument it would pass on garbage */
	if ((range = class_getInstanceMethod(link, sel_registerName("setPreferredFrameRateRange:"))) != NULL &&
	    !same_types(method_getTypeEncoding(range), "v28@0:8{CAFrameRateRange=fff}16")) {
		say("darwin: display links: -setPreferredFrameRateRange: takes %s here, not a CAFrameRateRange; left alone\n",
		    method_getTypeEncoding(range) != NULL ? method_getTypeEncoding(range) : "?");
		range = NULL;
	}
	if (range != NULL) {
		original_set_range = (void (*)(id, SEL, frame_rate_range))method_getImplementation(range);
		method_setImplementation(range, (IMP)set_range);
	}
	say("darwin: display links: made %s, fps %s, range %s%s\n", made ? "ok" : "NO", fps ? "ok" : "NO", range ? "ok" : "NO",
	    dl_max ? "; " DL_FULL_FOR "'s at the panel's rate (dl_max=1)" : "");
}

/*
 * UIKit's focus system in SpringBoard: its updates do nothing. With a hardware keyboard connected -- a Bluetooth
 * game pad in its keyboard mode is one -- UIKit moves focus with the keys, and while the home screen's pages scroll it
 * looks for the item to focus over and over (-[UIFocusSystem _updateFocusUpdateThrottle], updateFocusIfNeeded:
 * -[UIFocusUpdateContext nextFocusedItem], the deepest preferred focusable item searched through every icon): 48 % of
 * the main thread's samples in its turns of 30 ms and more, frames of 25 to 60 ms as a page swipe begins and ends, and
 * 0.6 to 1.1 s more of SpringBoard's processor time in ten swipes than with the pad off (28.11, waitstack=sbfull).
 * The keys still work in SpringBoard and in the applications, whose focus is their own; what is lost is moving
 * between the home screen's icons with the arrow keys. Boot-arg sb_focus=1: as it was.
 */
static void
focus_update_nothing(__unused id self, __unused SEL selector)
{
}

static void
focus_updates_off(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class focus = objc_getClass("UIFocusSystem");
	static const char *const selectors[] = { "updateFocusIfNeeded", "_updateFocusUpdateThrottle" };
	unsigned done = 0;

	if (focus == NULL || (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && boot_arg(arguments, "sb_focus=1"))) {
		return;
	}
	for (unsigned i = 0; i < sizeof(selectors) / sizeof(selectors[0]); i++) {
		Method m = class_getInstanceMethod(focus, sel_registerName(selectors[i]));

		if (m != NULL) {
			method_setImplementation(m, (IMP)focus_update_nothing);
			done++;
		}
	}
	say("darwin: SpringBoard's focus system updates nothing (%u of 2 methods; sb_focus=1: as it was)\n", done);
}

/*
 * The home screen's pages without the work of a swipe's start and end. SpringBoardHome keeps icon views for the grid
 * cells in view and a few "prefetched" past them (-[SBIconListView setCellVisibility:visibleGridCellIndexes:
 * prefetchedGridCellIndexes:]): a page's icon views go back to a pool as it scrolls away and are made anew as it
 * comes back -- 20 to 40 ms each here, an icon's gesture recognizers, label, image and, for a widget, its controller
 * and scene -- in the update cycle's idle time while the page moves (-[SBFolderView _updateCycleIdleUntil:] ->
 * _prefetchNextIconIfPossible:) or as the cells come into view; and every icon's content visibility goes "visible
 * (transitioning)" as a swipe begins and back as it settles, and a page's out of view "hidden", each change taking a
 * widget through its appearance and its scene's settings (-[SBHWidgetStackViewController viewIsAppearing:],
 * -[CHUISWidgetHostViewController setPresentationMode:], setAnimationsPaused:, -[FBScene updateSettings...]). On the
 * phone that was a turn of 35 to 60 ms of the main thread as the pan began and frames of 25 to 60 ms through and after
 * the swipe (28.11, waitstack=sbfull waitstack_ms=6). So, for the home screen (root folder) pages:
 *   - every cell counted prefetched: icon views made once and kept;
 *   - while the folder itself is visible, a page and its icons scrolled out of view stay "visible", and no icon goes
 *     "visible (transitioning)" (an application in front still hides them, through the folder's own visibility);
 *   - no idle-time prefetching, which has nothing left to make.
 * Ten swipes there and back: frames over 20 ms 33-35 (930-993 ms in them) -> 15 (465 ms), the way back with none.
 * (Tried and left: keeping the neighbouring pages in view, -additionalPartialPagesToKeepVisible 1, which made the Today
 * view's widgets anew at each return to the first page, 400 ms; prefetching while settled, which moved the work to
 * the swipe's end; every cell counted in view, which kept the clock and widgets of the page out of view drawing.)
 * Boot-arg sb_pages=0: as it was.
 */
typedef struct { unsigned long location, length; } index_range;
static Class root_folder_view, icon_view_class;
static id every_cell;
static SEL icon_location;
static void (*original_set_cell_visibility)(id, SEL, long, id, id);
static void (*original_idle_until)(id, SEL, uint64_t);
static void (*original_update_visible_cells)(id, SEL, BOOL, long, id);
static void (*original_set_icon_visibility)(id, SEL, long);
static void (*original_set_list_visibility)(id, SEL, long);
static long updating_cells_visibility = -1;     /* (the folder's own visibility, inside the class method below; main thread) */

static bool
is_root_folder_view(id self)
{
	for (Class c = object_getClass(self); c != NULL && root_folder_view != NULL; c = class_getSuperclass(c)) {
		if (c == root_folder_view) {
			return true;
		}
	}
	return false;
}

/*
 * (and a page's icon views kept as the whole home screen goes out of view: the cell visibility "none", 2, takes every
 * icon view of a list away -- -[SBIconListView _updateVisibleIconViewsWithOldCellVisibility:...] -> removeAllIconViews
 * -- and the next "some" makes them all anew. Control Center did that: once presented, -[SBHomeScreenController
 * _controlCenterDidPresent:] adds the icon occlusion reason 4, the home screen's content goes "obscured" and its pages'
 * cells "none"; the dismissal takes the reason away as it begins, and remade the icon views of every page (all cells
 * prefetched, above) in the dismissal's turn -- -[SBIconListView _addIconViewsForIcons:metrics:], each icon's label,
 * image and gesture recognizers: 57 % of a turn of 132 ms (waitstack=sbfull, 3 December). The pages keep their cells as
 * they were; the content visibility, which pauses the widgets and the clock out of view, still goes to every icon.
 * Boot-arg sb_keep_icons=0: as it was.)
 *
 * (and Control Center's own pages, which are such lists too since its modules can be moved about, iconLocation
 * "controlCenter": dismissed, all twelve icon views of the page went, and were made anew 90 ms later for the next time --
 * 70 % of a turn of 85 looks, the longest of a run of gestures, 25 December.)
 */
static bool keep_icons = true;
static unsigned icons_kept;

static void
set_cell_visibility(id self, SEL selector, long cells, id visible, id prefetched)
{
	id location = ((id (*)(id, SEL))objc_msgSend)(self, icon_location);
	static unsigned told;
	static int log_cells = -1;

	/* (sb_cells=1: which list of icons is asked for which cells when that changes -- the cell visibility, 0 none culled, as
	 * -_iconVisibilityAssertions makes it, 1 by the index sets or 2 none at all --, and how many cells each set has: an
	 * application opened and closed makes and drops icon views here) */
	if (log_cells < 0) {
		log_cells = boot_arg_is_set("sb_cells=1");
	}
	if (log_cells && told < 200) {
		const long now = ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("cellVisibility"));

		if (now != cells) {
			told++;
			say("darwin: sb_cells: list %p in %s: cells %ld -> %ld, visible %lu, prefetched %lu, %lu icon views at %llu\n",
			    (void *)self, location != nil ? text_of(location) : "nothing", now, cells,
			    visible ? ((unsigned long (*)(id, SEL))objc_msgSend)(visible, sel_registerName("count")) : 0ul,
			    prefetched ? ((unsigned long (*)(id, SEL))objc_msgSend)(prefetched, sel_registerName("count")) : 0ul,
			    ((unsigned long (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("subviews")),
			    sel_registerName("count")), clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000);
		}
	}
	const bool named = location != nil && CFGetTypeID((CFTypeRef)location) == CFStringGetTypeID();
	const bool root = named && CFEqual((CFStringRef)location, CFSTR("SBIconLocationRoot"));

	if (root || (named && CFEqual((CFStringRef)location, CFSTR("controlCenter")))) {
		prefetched = root ? every_cell : prefetched;
		if (cells == 2 && keep_icons) {
			const long now = ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("cellVisibility"));

			if (now != 2) {
				if (icons_kept++ < 4) {
					say("darwin: a page's icon views kept as it went out of view (cell visibility 2 -> %ld; "
					    "sb_keep_icons=0: as it was)\n", now);
				}
				cells = now;
				visible = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("visibleGridCellIndexes"));
				if (!root && class_respondsToSelector(object_getClass(self), sel_registerName("prefetchedGridCellIndexes"))) {
					prefetched = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("prefetchedGridCellIndexes"));
				}
			}
		}
	}
	original_set_cell_visibility(self, selector, cells, visible, prefetched);
}

static void
idle_until(id self, SEL selector, uint64_t deadline)
{
	if (is_root_folder_view(self)) {
		return;
	}
	original_idle_until(self, selector, deadline);
}

static void
update_visible_cells(id self, SEL selector, BOOL prefetch, long visibility, id context)
{
	long saved = updating_cells_visibility;

	updating_cells_visibility = visibility;
	original_update_visible_cells(self, selector, prefetch, visibility, context);
	updating_cells_visibility = saved;
}

/* (-[SBIconListView updateIconViewVisibility] too, which hides the icons of a page that left view as the swipe
 * settles, under the page's own visibility: while that is "visible", so are they) */
static void (*original_update_icon_view_visibility)(id, SEL);
static SEL content_visibility;

static void
update_icon_view_visibility(id self, SEL selector)
{
	long saved = updating_cells_visibility;

	updating_cells_visibility = ((long (*)(id, SEL))objc_msgSend)(self, content_visibility);
	original_update_icon_view_visibility(self, selector);
	updating_cells_visibility = saved;
}

/* (SBHContentVisibility: 0 visible, 1 obscured, 2 hidden, 3 visible while transitioning) */
static void
set_list_visibility(id self, SEL selector, long visibility)
{
	if (updating_cells_visibility == 0 && (visibility == 1 || visibility == 2)) {
		visibility = 0;
	}
	original_set_list_visibility(self, selector, visibility);
}

static void
set_icon_visibility(id self, SEL selector, long visibility)
{
	if ((updating_cells_visibility == 0 && (visibility == 1 || visibility == 2)) ||
	    (visibility == 3 && object_getClass(self) == icon_view_class)) {
		visibility = 0;
	}
	original_set_icon_visibility(self, selector, visibility);
}

/*
 * (and a widget's icon on a page out of view not taken for obscured by its being paused: -[SBIconView
 * effectiveContentVisibility] is its content visibility, one step less while -isPaused, which an icon out of view is --
 * and the widget's controller disappeared as its page left view and appeared again as it came back, at the start of
 * the swipe back: -[SBIconView updateContentVisibilityOnCurrentImageView] -> +updateAppearStateForViewController:
 * forContentVisibility: -> -[SBHWidgetStackViewController viewIsAppearing:]. An icon without such a controller -- the
 * clock's, any application's -- is left paused as it was, its animations stopped out of view.)
 */
static long (*original_effective_visibility)(id, SEL);
static SEL custom_controller;

static long
effective_visibility(id self, SEL selector)
{
	long visibility = original_effective_visibility(self, selector);

	if (visibility == 1 && object_getClass(self) == icon_view_class &&
	    ((id (*)(id, SEL))objc_msgSend)(self, custom_controller) != nil &&
	    ((long (*)(id, SEL))objc_msgSend)(self, sel_registerName("contentVisibility")) == 0) {
		visibility = 0;
	}
	return visibility;
}

/*
 * (and the App Library, the page after the last, left warm: arriving at the last page asks it to prewarm its content
 * and leaving asks it not to -- -[SBRootFolderView setShouldPrewarmContent:ofNonIconPageAtIndex:] ->
 * -[SBHLibraryViewController setShouldPrewarmContent:] -> updateIconVisibility over every pod's icons, a turn of 21 to
 * 38 ms as a swipe to the last page settled, each time (28.11). Once warm, it stays so.)
 */
static void (*original_library_prewarm)(id, SEL, BOOL);
static bool library_warm;

static void
library_prewarm(id self, SEL selector, BOOL warm)
{
	if (!warm && library_warm) {
		return;
	}
	library_warm = library_warm || warm;
	original_library_prewarm(self, selector, warm);
}

/*
 * (and the home screen not told that Control Center covers it: with the icon views kept, its widgets still went as it had
 * been presented -- each one's picture taken by the window server for the main thread to wait for,
 * -[_UISceneSnapshotPresentationView capture] --, half of a turn of more than 30 ms right after the opening. Nothing of it is seen:
 * the home screen is behind Control Center either way. The other reasons for icons to be out of sight -- an application,
 * the lock screen -- are as they were. Boot-arg sb_cc_covers=1: this one too.)
 */
#define OCCLUDED_BY_CONTROL_CENTER      4ul     /* (-[SBHomeScreenController _controlCenterDidPresent:]) */
static void (*original_add_occlusion)(id, SEL, unsigned long, BOOL);

static void
add_occlusion(id self, SEL selector, unsigned long reasons, BOOL update)
{
	if ((reasons &= ~OCCLUDED_BY_CONTROL_CENTER) != 0) {
		original_add_occlusion(self, selector, reasons, update);
	}
}

/*
 * Boot-arg sb_layers=1: how many layers SpringBoard's windows have, each of which the window server goes over for every
 * frame it draws while anything moves -- those under a hidden one it does not, and they are not counted --, and in which
 * views they are: each with SB_LAYERS_MANY or more, once a second, when the number has changed by a tenth.
 * (Hiding the pages of the home screen and of Control Center that are out of view took 1894 layers to 846 and only 0.35 ms of
 * 3.6 off a frame's walk over them: one off the screen costs little. The run with it was much slower besides, 32 frames a
 * second as Control Center opened for 57, the window server waiting twice as long at its commit; not kept. 25 December.)
 */
#define SB_LAYERS_MANY  100
static unsigned
layers_shown(id layer)
{
	id sublayers;
	unsigned n = 1;

	if (SEND(BOOL, layer, "isHidden")) {
		return 0;
	}
	sublayers = SEND(id, layer, "sublayers");
	for (long i = 0; sublayers != NULL && i < SEND(long, sublayers, "count"); i++) {
		n += layers_shown(SEND1(id, sublayers, "objectAtIndex:", long, i));
	}
	return n;
}

static void
layers_say(id layer, unsigned depth)
{
	const unsigned n = layers_shown(layer);
	id sublayers, owner;
	CGRect frame;

	if (n < SB_LAYERS_MANY || depth > 40) {
		return;
	}
	owner = SEND(id, layer, "delegate");
	frame = ((CGRect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("frame"));
	say("darwin: sb_layers: %*s%u in %s at %.0f,%.0f %.0fx%.0f\n", (int)depth, "", n, object_getClassName(owner != NULL ? owner : layer),
	    frame.origin.x, frame.origin.y, frame.size.width, frame.size.height);
	sublayers = SEND(id, layer, "sublayers");
	for (long i = 0; sublayers != NULL && i < SEND(long, sublayers, "count"); i++) {
		layers_say(SEND1(id, sublayers, "objectAtIndex:", long, i), depth + 1);
	}
}

static void
layers_look(void)
{
	static unsigned before;
	Class window = objc_getClass("UIWindow");
	id windows = ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:"), 1, 1);
	unsigned all = 0;

	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		all += layers_shown(SEND(id, SEND1(id, windows, "objectAtIndex:", long, i), "layer"));
	}
	if (all > before + before / 10 || all + all / 10 < before) {
		before = all;
		say("darwin: sb_layers: %u in %ld windows\n", all, SEND(long, windows, "count"));
		for (long i = 0; i < SEND(long, windows, "count"); i++) {
			layers_say(SEND(id, SEND1(id, windows, "objectAtIndex:", long, i), "layer"), 1);
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		layers_look();
	});
}

static void
home_screen_pages(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class folder = objc_getClass("SBFolderView"), list = objc_getClass("SBIconListView"), index_set = objc_getClass("NSIndexSet");
	Method cells = list ? class_getInstanceMethod(list, sel_registerName("setCellVisibility:visibleGridCellIndexes:prefetchedGridCellIndexes:")) : NULL;
	Method idle = folder ? class_getInstanceMethod(folder, sel_registerName("_updateCycleIdleUntil:")) : NULL;
	Method update = folder ? class_getClassMethod(folder,
	    sel_registerName("updateVisibleCellsPrefetchingNextIconIfPossible:defaultContentVisibility:prefetchingContext:")) : NULL;
	Method list_visibility = list ? class_getInstanceMethod(list, sel_registerName("setContentVisibility:")) : NULL;
	Method icon_visibility;

	root_folder_view = objc_getClass("SBRootFolderView");
	icon_view_class = objc_getClass("SBIconView");
	icon_location = sel_registerName("iconLocation");
	icon_visibility = icon_view_class ? class_getInstanceMethod(icon_view_class, sel_registerName("setContentVisibility:")) : NULL;
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && boot_arg(arguments, "sb_pages=0")) {
		say("darwin: the home screen's pages: as they were (sb_pages=0)\n");
		return;
	}
	if (cells == NULL || idle == NULL || update == NULL || list_visibility == NULL || icon_visibility == NULL || index_set == NULL ||
	    root_folder_view == NULL || !class_respondsToSelector(list, icon_location)) {
		say("darwin: the home screen's pages: as they were (methods not found)\n");
		return;
	}
	keep_icons = !boot_arg(arguments, "sb_keep_icons=0") && class_respondsToSelector(list, sel_registerName("cellVisibility")) &&
	    class_respondsToSelector(list, sel_registerName("visibleGridCellIndexes"));
	every_cell = ((id (*)(Class, SEL, index_range))objc_msgSend)(index_set, sel_registerName("indexSetWithIndexesInRange:"),
	    (index_range){ 0, 64 });
	CFRetain((CFTypeRef)every_cell);
	original_set_cell_visibility = (void (*)(id, SEL, long, id, id))method_setImplementation(cells, (IMP)set_cell_visibility);
	original_idle_until = (void (*)(id, SEL, uint64_t))method_setImplementation(idle, (IMP)idle_until);
	original_update_visible_cells = (void (*)(id, SEL, BOOL, long, id))method_setImplementation(update, (IMP)update_visible_cells);
	original_set_list_visibility = (void (*)(id, SEL, long))method_setImplementation(list_visibility, (IMP)set_list_visibility);
	original_set_icon_visibility = (void (*)(id, SEL, long))method_setImplementation(icon_visibility, (IMP)set_icon_visibility);
	{
		Method m = class_getInstanceMethod(objc_getClass("SBHLibraryViewController"), sel_registerName("setShouldPrewarmContent:"));

		if (m != NULL) {
			original_library_prewarm = (void (*)(id, SEL, BOOL))method_setImplementation(m, (IMP)library_prewarm);
		}
	}
	{
		Class home = objc_getClass("SBHomeScreenController");
		Method m = home ? class_getInstanceMethod(home, sel_registerName("addIconOcclusionReason:updateVisibleIcons:")) : NULL;

		if (m != NULL && !boot_arg(arguments, "sb_cc_covers=1")) {
			original_add_occlusion = (void (*)(id, SEL, unsigned long, BOOL))method_setImplementation(m, (IMP)add_occlusion);
		}
	}
	if (boot_arg(arguments, "sb_layers=1")) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			layers_look();
		});
	}
	content_visibility = sel_registerName("contentVisibility");
	{
		Method m = class_getInstanceMethod(list, sel_registerName("updateIconViewVisibility"));

		if (m != NULL && class_respondsToSelector(list, content_visibility)) {
			original_update_icon_view_visibility = (void (*)(id, SEL))method_setImplementation(m, (IMP)update_icon_view_visibility);
		}
	}
	custom_controller = sel_registerName("customIconImageViewController");
	{
		Method effective = class_getInstanceMethod(icon_view_class, sel_registerName("effectiveContentVisibility"));

		if (effective != NULL && class_respondsToSelector(icon_view_class, custom_controller)) {
			original_effective_visibility = (long (*)(id, SEL))method_setImplementation(effective, (IMP)effective_visibility);
		}
	}
	say("darwin: the home screen keeps its pages' icons and their visibility through swipes (sb_pages=0: as it was)\n");
}

/*
 * The card's clip held through the close gesture's end. When the finger lets go of an app being closed, SpringBoard
 * lays the switcher out for the end of the close -- the card's clipping view (_SBFActualClippingView) goes to its final
 * bounds, 414x414 of the 896 points the card is tall -- and commits that (-[SBFluidSwitcherGestureWorkspaceTransaction
 * handleTransitionRequestForGestureComplete:fromGestureManager:] flushes; else UIKit's next update cycle does); the
 * presentation modifiers that animate the clip there from the whole card are attached only after that commit
 * (BSRunLoopPerformAfterCACommit), by a later update cycle. On an iPhone the clip has modifiers already, from the finger
 * dragging the card. Here, for a close begun right after the app opened, SpringBoard's main thread is still busy with
 * the opening (150-400 ms of processor time a transition, app-open-limits) and the drag never got its modifiers: the
 * window server drew the card clipped to its upper 46% -- the "half" of the close animation, straight across under
 * Bluetooth, 2-4 frames (01.12: 2 of 18 such closes, the commits logged in SpringBoard, the frames recorded). So a
 * clip that jumps with no modifiers and no animation of its own keeps its old bounds and position on screen (an
 * animation from the old value to the old value) until its first modifier comes, 0.6 s at most.
 * /private/var/tmp/darwin-no-clip-hold turns it off.
 */
#define SB_HOLD_SECONDS 0.6
static void (*sb_uiview_set_bounds)(id, SEL, CGRect);
static void (*sb_uiview_set_center)(id, SEL, CGPoint);
static void (*sb_old_add_modifier)(id, SEL, id);

static bool
sb_hold_off(void)
{
	static int off = -1;
	if (off < 0) off = access("/private/var/tmp/darwin-no-clip-hold", F_OK) == 0;
	return off;
}

static long
sb_modifier_count(id layer)
{
	id mods = ((id (*)(id, SEL))objc_msgSend)(layer, sel_registerName("presentationModifiers"));
	return mods != nil ? ((long (*)(id, SEL))objc_msgSend)(mods, sel_registerName("count")) : 0;
}

static bool sb_animated(id layer, const char *keyPath);

static void
sb_hold(id layer, const char *keyPath, const void *value, const char *type, size_t size)
{
	(void)size;
	/* (a hold already there is what the screen shows: layout sets the frame several times over, the later old values
	 * are the new ones -- replacing it held the clip at its final 414 points, the very "half") */
	{
		char k[48];
		snprintf(k, sizeof(k), "darwin.hold.%s", keyPath);
		if (sb_animated(layer, k)) return;
	}
	id key = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), keyPath);
	char holdKey[48];
	snprintf(holdKey, sizeof(holdKey), "darwin.hold.%s", keyPath);
	id hk = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), holdKey);
	id v = ((id (*)(id, SEL, const void *, const char *))objc_msgSend)((id)objc_getClass("NSValue"), sel_registerName("valueWithBytes:objCType:"), value, type);
	id a = ((id (*)(id, SEL, id))objc_msgSend)((id)objc_getClass("CABasicAnimation"), sel_registerName("animationWithKeyPath:"), key);
	((void (*)(id, SEL, id))objc_msgSend)(a, sel_registerName("setFromValue:"), v);
	((void (*)(id, SEL, id))objc_msgSend)(a, sel_registerName("setToValue:"), v);
	((void (*)(id, SEL, double))objc_msgSend)(a, sel_registerName("setDuration:"), SB_HOLD_SECONDS);
	((void (*)(id, SEL, id, id))objc_msgSend)(layer, sel_registerName("addAnimation:forKey:"), a, hk);
}

static bool
sb_animated(id layer, const char *keyPath)
{
	id key = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), keyPath);
	return ((id (*)(id, SEL, id))objc_msgSend)(layer, sel_registerName("animationForKey:"), key) != nil;
}

static void
sb_clip_set_bounds(id self, SEL cmd, CGRect b)
{
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	CGRect old = ((CGRect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
	long nm = sb_modifier_count(layer);

	sb_uiview_set_bounds(self, cmd, b);
	if (sb_hold_off() || nm != 0 || old.size.height < 100 || fabs(b.size.height - old.size.height) < old.size.height * 0.2 ||
	    sb_animated(layer, "bounds")) {
		return;
	}
	sb_hold(layer, "bounds", &old, "{CGRect={CGPoint=dd}{CGSize=dd}}", sizeof(old));
}

static void
sb_clip_set_center(id self, SEL cmd, CGPoint c)
{
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	CGPoint old = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("position"));
	long nm = sb_modifier_count(layer);
	bool holding = ((id (*)(id, SEL, id))objc_msgSend)(layer, sel_registerName("animationForKey:"),
	    ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "darwin.hold.bounds")) != nil;

	sb_uiview_set_center(self, cmd, c);
	/* (with its bounds: the position that went with them) */
	if (sb_hold_off() || nm != 0 || !holding || sb_animated(layer, "position")) {
		return;
	}
	sb_hold(layer, "position", &old, "{CGPoint=dd}", sizeof(old));
}

static void (*sb_uiview_set_frame)(id, SEL, CGRect);

static void
sb_clip_set_frame(id self, SEL cmd, CGRect f)
{
	id layer = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("layer"));
	CGRect old = ((CGRect (*)(id, SEL))objc_msgSend)(layer, sel_registerName("bounds"));
	CGPoint oldp = ((CGPoint (*)(id, SEL))objc_msgSend)(layer, sel_registerName("position"));
	long nm = sb_modifier_count(layer);

	sb_uiview_set_frame(self, cmd, f);
	if (sb_hold_off() || nm != 0 || old.size.height < 100 || fabs(f.size.height - old.size.height) < old.size.height * 0.2 ||
	    sb_animated(layer, "bounds")) {
		return;
	}
	sb_hold(layer, "bounds", &old, "{CGRect={CGPoint=dd}{CGSize=dd}}", sizeof(old));
	if (!sb_animated(layer, "position")) sb_hold(layer, "position", &oldp, "{CGPoint=dd}", sizeof(oldp));
}

static void
sb_add_modifier(id self, SEL cmd, id modifier)
{
	sb_old_add_modifier(self, cmd, modifier);
	for (int k = 0; k < 2; k++) {
		id hk = ((id (*)(id, SEL, const char *))objc_msgSend)((id)objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"),
		    k == 0 ? "darwin.hold.bounds" : "darwin.hold.position");
		if (((id (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("animationForKey:"), hk) != nil) {
			((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("removeAnimationForKey:"), hk);
		}
	}
}

static void
sb_clip_hold_install(void)
{
	Class clip = objc_getClass("_SBFActualClippingView"), view = objc_getClass("UIView"), layer = objc_getClass("CALayer");
	Method b = class_getInstanceMethod(view, sel_registerName("setBounds:")), c = class_getInstanceMethod(view, sel_registerName("setCenter:"));
	Method fr = class_getInstanceMethod(view, sel_registerName("setFrame:"));
	Method m = class_getInstanceMethod(layer, sel_registerName("addPresentationModifier:"));

	if (clip == Nil || b == NULL || c == NULL || m == NULL) {
		say("darwin: SpringBoard: the card's clip hold: %s\n", clip == Nil ? "no _SBFActualClippingView" : "a method is missing");
		return;
	}
	sb_uiview_set_bounds = (void (*)(id, SEL, CGRect))method_getImplementation(b);
	sb_uiview_set_center = (void (*)(id, SEL, CGPoint))method_getImplementation(c);
	/* (the clipping view's own setBounds:/setCenter:, calling UIView's: no other view pays for it) */
	class_addMethod(clip, sel_registerName("setBounds:"), (IMP)sb_clip_set_bounds, method_getTypeEncoding(b));
	class_addMethod(clip, sel_registerName("setCenter:"), (IMP)sb_clip_set_center, method_getTypeEncoding(c));
	if (fr != NULL) {
		sb_uiview_set_frame = (void (*)(id, SEL, CGRect))method_getImplementation(fr);
		class_addMethod(clip, sel_registerName("setFrame:"), (IMP)sb_clip_set_frame, method_getTypeEncoding(fr));
	}
	sb_old_add_modifier = (void (*)(id, SEL, id))method_getImplementation(m);
	method_setImplementation(m, (IMP)sb_add_modifier);
}

__attribute__((constructor))
static void
darwin_springboard_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	bool activation, snapshot_format, poster_switcher;
	IMP battery_lvl, battery_st;
	int token;

	if (name == NULL) {
		return;
	}
	if (strcmp(name, "SpringBoard") != 0) {
		static char who[64];

		snprintf(who, sizeof(who), " of %s", name);
		layers_of = who;
		if ((say_fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
			say_fd = 2;
		}
		say("darwin: in %s[%d]: its layers are said on the notification com.darwin.layers\n", name, getpid());
		notify_register_dispatch("com.darwin.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
			layers();
		});
		main_other = true;
		watch_main_loop();
		return;
	}
	/*
	 * The tweaks of the package manager's prefix, if one is installed: ElleKit's loader
	 * (/var/jb/usr/lib/TweakLoader.dylib) reads /var/jb/usr/lib/TweakInject and opens the tweaks
	 * whose Filter names this process. The kernel could insert it as well (etc/inject.conf), but
	 * only one inserted library per program is reliable here, and SpringBoard's is this one; so
	 * this one opens it, the way a jailbreak's own hook does.
	 */
	load_tweaks();
	/* (the rates SpringBoard's display links and animations ask the window server for: dl_max, anim_max) */
	display_link_rates();
	focus_updates_off();
	home_screen_pages();
	trait_changes_timed();
	/*
	 * Everything the Metal driver says, it says with printf, and SpringBoard's standard output
	 * goes nowhere -- so inside this process every refusal our driver prints has been invisible.
	 * That is not a small blindness: the boot of 22 October showed SpringBoard dying in Siri's
	 * orb with MTLCreateSystemDefaultDevice() answering DarwinMetalDevice, which means our
	 * device was there and refused something, and the sentence naming what was written to a
	 * file descriptor that is closed. Pointing stdout at stderr, which IS the console here, is
	 * the whole fix and it costs nothing: the driver keeps its printf, and we get to read it.
	 */
	if (dup2(say_fd, 1) < 0) {
		say("darwin: stdout could not be pointed at the console; the driver's own lines stay lost\n");
	}
	/*
	 * And unbuffered, which is the half of this that is easy to leave out and would waste the
	 * boot it is meant to serve: stdio chose its buffering when stdout was still going nowhere,
	 * so it is fully buffered, and the process we are trying to hear from ABORTS -- the buffer
	 * would go with it, holding exactly the sentence we wanted.
	 */
	setvbuf(stdout, NULL, _IONBF, 0);
	slide = (uintptr_t)_dyld_get_shared_cache_range(&length) - CACHE_BASE;
	coremotion_orientation_fix(slide, say);
	activation = replace_method("SBLockdownManager", "_setupActivationState", 0x1c4bc8dfcUL, (IMP)setup_activation_state,
	    NULL);
	_dyld_register_func_for_add_image(image_added);         /* Siri's orb, whose framework comes late */
	/* boot-arg setup=1: the setup assistant ("Hello") as on an iPhone, when the purplebuddy state says it is not done
	 * (a new data volume: the small image carries no such state, root26-darwin.sh SETUP=1). Metal draws it, and
	 * activation is answered above and by mobileactivationd (libdarwin-mad). Without it: refused, as before. */
	{
		char args[1024] = { 0 };
		size_t size = sizeof(args) - 1;

		setup_wanted = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "setup=1") != NULL;
	}
	if (!setup_wanted) {
		replace_method("SBSetupManager", "_setSetupRequiredReason:", 0x1c4cdd3a4UL, (IMP)set_setup_required_reason,
		    (IMP *)&original_set_setup_required_reason);
	}
	snapshot_format = replace_method_of_kind('+', "XBApplicationSnapshotManifestImpl", "_outputFormatForSnapshot:",
	    0x1f1c91480UL, (IMP)snapshot_output_format, NULL);
	plain_vibrancy();
	replace_method("SBLockHardwareButton", "longPress:", 0x1c4f6ab44UL, (IMP)lock_long_press,
	    (IMP *)&original_lock_long_press);
	poster_switcher = replace_method("SBMainDisplayPolicyAggregator", "_allowsCapabilityPosterSwitcherWithExplanation:",
	    0x1c507e0fcUL, (IMP)poster_switcher_allowed, (IMP *)&original_poster_switcher_allowed);
	replace_method("SBAppSwitcherPageView", "_createOrDestroyWallpaperOverlayView", 0x1c4af7860UL,
	    (IMP)switcher_wallpaper_overlay, (IMP *)&original_switcher_wallpaper_overlay);
	/*
	 * Battery hooks on UIDevice: these are the methods every app and SpringBoard itself calls, so
	 * hooking them here in the SpringBoard process covers both the status bar and any app that
	 * reads [UIDevice currentDevice].batteryLevel. The addresses are for Darwin 16.5 (20F66).
	 */
	replace_method("UIDevice", "batteryLevel", UIDeviceBatteryLevelIMP, (IMP)battery_level, (IMP *)&original_battery_level);
	replace_method("UIDevice", "batteryState", UIDeviceBatteryStateIMP, (IMP)battery_state, (IMP *)&original_battery_state);
	replace_method("_UIBatteryView", "showsPercentage", UIBatteryViewShowsPercentageIMP, (IMP)battery_view_shows_percentage,
	    (IMP *)&original_battery_view_shows_percentage);
	replace_method("_UIBatteryView", "setShowsPercentage:", UIBatteryViewSetShowsPercentageIMP, (IMP)battery_view_set_shows_percentage,
	    (IMP *)&original_battery_view_set_shows_percentage);
	replace_method("_UIBatteryView", "_shouldShowBolt", UIBatteryViewShouldShowBoltIMP, (IMP)battery_view_should_show_bolt,
	    (IMP *)&original_battery_view_should_show_bolt);
	replace_method("_UIBatteryView", "chargePercent", UIBatteryViewChargePercentIMP, (IMP)battery_view_charge_percent,
	    (IMP *)&original_battery_view_charge_percent);
	replace_method("_UIBatteryView", "setChargePercent:", UIBatteryViewSetChargePercentIMP, (IMP)battery_view_set_charge_percent,
	    (IMP *)&original_battery_view_set_charge_percent);
	replace_method("CSBatteryChargingRingView", "batteryChargingLevel", 0x1c48c2cf4UL, (IMP)ring_charging_level,
	    (IMP *)&original_ring_charging_level);
	battery_lvl = (IMP)original_battery_level;
	battery_st  = (IMP)original_battery_state;
	sb_clip_hold_install();
	say("darwin: SpringBoard: activation %s, setup assistant %s, application snapshots %s, the side button's long press %s, "
	    "battery level %s, battery state %s, poster switcher %s\n",
	    activation ? "answered here" : "NOT replaced",
	    setup_wanted ? "as on an iPhone (setup=1)" : original_set_setup_required_reason ? "refused" : "NOT replaced",
	    snapshot_format ? "as JPEG" : "NOT changed", original_lock_long_press ? "checked" : "NOT checked",
	    battery_lvl ? "from QG" : "NOT replaced", battery_st ? "from QG" : "NOT replaced",
	    poster_switcher ? "not offered" : "NOT withheld");
	say("darwin: battery UI: shows%% %s, set-shows%% %s, bolt %s, chargePercent %s, setChargePercent %s, lockscreen ring %s\n",
	    original_battery_view_shows_percentage ? "ok" : "NO",
	    original_battery_view_set_shows_percentage ? "ok" : "NO",
	    original_battery_view_should_show_bolt ? "ok" : "NO",
	    original_battery_view_charge_percent ? "ok" : "NO",
	    original_battery_view_set_charge_percent ? "ok" : "NO",
	    original_ring_charging_level ? "ok" : "NO");
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *delay;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (delay = strstr(args, "sb_delay=")) != NULL &&
		    (delay == args || delay[-1] == ' ')) {
			usleep((useconds_t)(atof(delay + 9) * 1e6));
		}
	}
	/*
	 * UIDevice won't call batteryLevel/batteryState unless monitoring is enabled. Flip it on once
	 * SpringBoard's run loop is running (the dispatch_after fires on the main queue, which means
	 * we are past UIApplication startup).
	 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		Class uidev = objc_getClass("UIDevice");
		SEL current = sel_registerName("currentDevice");
		SEL monitoring = sel_registerName("setBatteryMonitoringEnabled:");
		id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, current) : nil;

		if (device && class_getInstanceMethod(object_getClass(device), monitoring)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(device, monitoring, YES);
		}
		watch_main_loop();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
				control_center_fades(arguments);
			}
		}
		say("darwin: battery: SOC=%d%% battery=%d charger=%d charging=%d\n",
	    sysctl_int("kern.redwood.battery_soc"), sysctl_int("kern.redwood.battery_present"),
	    sysctl_int("kern.redwood.battery_charger_present"), sysctl_int("kern.redwood.battery_charging"));
		battery_post_notifications();
	});
	notify_register_dispatch("com.darwin.unlock", &token, dispatch_get_main_queue(), ^(__unused int t) {
		unlock();
	});
	notify_register_dispatch("com.darwin.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
		layers();
	});
	notify_register_dispatch("com.darwin.switcher", &token, dispatch_get_main_queue(), ^(__unused int t) {
		switcher();
	});
	notify_register_dispatch("com.darwin.open", &token, dispatch_get_main_queue(), ^(__unused int t) {
		open_requested();
	});
	/*
	 * Belt-and-suspenders unlock. The user can always swipe up to open the home screen -- that
	 * works fine when the touch driver is doing its job. But if touch is still probing, has
	 * failed, or the panel is a FocalTech and the firmware upload is still chewing through
	 * ~114 KB of SPI (that takes a hot second during bring-up), the user ends up staring at a
	 * dark lock screen with nothing to swipe. So we just forcibly dismiss it after 10 seconds
	 * so Darwin always lands on the home screen even in the worst case. Harmless if touch is
	 * already working: the user just doesn't need to swipe themselves.
	 * With autounlock=0 among the kernel's arguments the lock screen stays until it is swiped away
	 * (to show the phone starting the way an iPhone does).
	 */
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *arg;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (arg = strstr(args, "autounlock=0")) != NULL &&
		    (arg == args || arg[-1] == ' ')) {
			say("darwin: the lock screen stays until it is swiped away (autounlock=0)\n");
			return;
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		unlock();
	});
}
