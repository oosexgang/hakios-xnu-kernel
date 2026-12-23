/*
 * libdarwin-island.dylib: the Dynamic Island, in SpringBoard.
 *
 * SpringBoard shows the island (its "system aperture") where SpringBoardServices' SBSIsSystemApertureAvailable() says
 * so, and that asks one thing of MobileGestalt: MGGetBoolAnswer("DeviceSupportsDynamicIsland") (24B119: the block of
 * SBSIsSystemApertureAvailable; TelephonyUtilities, QuartzCore and others ask the same key). The iPhone whose identity
 * this phone has (the device tree's /product, arch/arm64/boot/mkidentity.py) has no island, so the answer is no.
 * Answered yes here, SpringBoard makes the island; it is then drawn black where gain maps are not (draw_black()) and
 * placed round the punch hole this phone's camera has at the top of its screen (place()). The screen's size and class
 * stay as they are: the identity of an iPhone with an island would draw some twice the pixels.
 *
 * The callers are in the dyld shared cache, bound to libMobileGestalt directly, where __interpose does not reach (a
 * first try with it was never called: run 105706). So MGGetBoolAnswer and MGCopyAnswer themselves are made to branch
 * here (ldr x16, #8; br x16; the address), and every other key is answered by MGCopyAnswerWithError(key, NULL, NULL),
 * which does what MGCopyAnswer does (24B119: both are the lookup of the key in the global cache, the error left out),
 * MGGetBoolAnswer's answer being whether that is kCFBooleanTrue, as its own code has it.
 *
 * Boot-arg island=0 leaves MobileGestalt and SpringBoard as they are.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, void *unused, int *error) __attribute__((weak_import));

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

static bool
is_island(CFStringRef key)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() &&
	       CFStringCompare(key, CFSTR("DeviceSupportsDynamicIsland"), 0) == kCFCompareEqualTo;
}

static bool told;

static void
tell(const char *how)
{
	if (!told) {
		char line[128];

		told = true;
		snprintf(line, sizeof(line), "darwin: island: %s(DeviceSupportsDynamicIsland) -> yes\n", how);
		say(line);
	}
}

static bool
our_MGGetBoolAnswer(CFStringRef key)
{
	CFTypeRef answer;
	bool yes;

	if (is_island(key)) {
		tell("MGGetBoolAnswer");
		return true;
	}
	answer = MGCopyAnswerWithError(key, NULL, NULL);
	yes = answer != NULL && answer == kCFBooleanTrue;
	if (answer != NULL) {
		CFRelease(answer);
	}
	return yes;
}

static CFTypeRef
our_MGCopyAnswer(CFStringRef key)
{
	if (is_island(key)) {
		tell("MGCopyAnswer");
		return kCFBooleanTrue;   /* (a constant: the caller's CFRelease of it does nothing) */
	}
	return MGCopyAnswerWithError(key, NULL, NULL);
}

/* the function at NAME made to branch to TO: its first four words, made writable as a copy of the page */
static bool
branch(const char *name, const void *to)
{
	void *at = dlsym(RTLD_DEFAULT, name);
	uint64_t where, target = (uint64_t)(uintptr_t)ptrauth_strip(to, ptrauth_key_function_pointer);
	uint32_t words[4] = { 0x58000050, 0xd61f0200, (uint32_t)target, (uint32_t)(target >> 32) };   /* ldr x16, #8; br x16 */
	vm_address_t page;
	vm_size_t len;
	char line[160];

	if (at == NULL) {
		snprintf(line, sizeof(line), "darwin: island: no %s: left alone\n", name);
		say(line);
		return false;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		snprintf(line, sizeof(line), "darwin: island: %s not writable: left alone\n", name);
		say(line);
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	return true;
}

/*
 * What SpringBoard draws the island with. Its black is a CAGainMapLayer (_SBGainMapView: in the island's shapes, the
 * idle pill of _SBSystemApertureMagiciansCurtainView and the container's background), which an iPhone's display pipe
 * turns into dark pixels by itself and this phone's render server leaves out: the island was there, frame and all
 * (island_dump=1: a 94.67 x 36.67 point pill at 159.5, 11.33, run 112111), and nothing was seen of it. Beside each
 * gain map SpringBoard keeps a black view of the same shape for where gain maps are not shown (SBGainMapSubstituteView,
 * hidden, its layer kept off the main display by disableUpdateMask 3 until the island is cloned to another display).
 * Here that view is never hidden and its layer never kept off a display: the island is drawn black in the ordinary way.
 */
static IMP super_set_hidden;
static Class substitute_layer;

static void
substitute_set_hidden(id self, SEL _cmd, BOOL hidden)
{
	(void)hidden;
	((void (*)(id, SEL, BOOL))super_set_hidden)(self, _cmd, NO);
}

static Class
substitute_layer_class(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return substitute_layer;
}

static IMP super_disable_update_mask;

static void
substitute_layer_disable_update_mask(id self, SEL _cmd, unsigned long long mask)
{
	(void)mask;
	((void (*)(id, SEL, unsigned long long))super_disable_update_mask)(self, _cmd, 0);
}

/* a method's type encoding without the offsets ("v20@0:8B16" -> "v@:B") */
static void
types_of(Method m, char *out, size_t size)
{
	const char *t = m != NULL ? method_getTypeEncoding(m) : NULL;
	size_t n = 0;

	for (; t != NULL && *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
}

static bool
typed(Method m, const char *want)
{
	char types[64];

	types_of(m, types, sizeof(types));
	return strcmp(types, want) == 0;
}

/* a method of one integer argument and no result: "v@:" and one of I, i, Q, q (a mask's width is not assumed) */
static bool
typed_mask(Method m)
{
	return typed(m, "v@:I") || typed(m, "v@:i") || typed(m, "v@:Q") || typed(m, "v@:q");
}

static void
draw_black(void)
{
	Class view = objc_getClass("SBGainMapSubstituteView"), layer = objc_getClass("CALayer");
	SEL hidden = sel_registerName("setHidden:"), layer_class = sel_registerName("layerClass");
	SEL mask = sel_registerName("setDisableUpdateMask:");
	Method super_hidden = view != Nil ? class_getInstanceMethod(class_getSuperclass(view), hidden) : NULL;
	Method super_mask = layer != Nil ? class_getInstanceMethod(layer, mask) : NULL;

	if (view == Nil || layer == Nil || !typed(super_hidden, "v@:B") || !typed_mask(super_mask) ||
	    class_getInstanceMethod(view, hidden) != super_hidden) {
		say("darwin: island: SBGainMapSubstituteView or CALayer not as on 27.2: the island left to its gain maps\n");
		return;
	}
	substitute_layer = objc_allocateClassPair(layer, "DarwinIslandSubstituteLayer", 0);
	if (substitute_layer == Nil) {
		return;
	}
	super_disable_update_mask = method_getImplementation(super_mask);
	class_addMethod(substitute_layer, mask, (IMP)substitute_layer_disable_update_mask, method_getTypeEncoding(super_mask));
	objc_registerClassPair(substitute_layer);
	super_set_hidden = method_getImplementation(super_hidden);
	class_addMethod(view, hidden, (IMP)substitute_set_hidden, method_getTypeEncoding(super_hidden));
	class_addMethod(object_getClass((id)view), layer_class, (IMP)substitute_layer_class, "#16@0:8");
	say("darwin: island: drawn black by SpringBoard's substitute views, not by gain maps\n");
}

/*
 * Where and how large: SpringBoardUIServices' -[SBUISystemApertureLayoutMetrics sensorRegionSize] (the idle pill, and
 * what the compact and minimal sizes are made from) and -[... _minimumScreenEdgeInset] (its distance from the top), both
 * by the artwork subtype: an unknown one -- this phone's identity, 1792 -- gets 94.67 x 36.67 points 11.33 below the
 * top, an iPhone 14 Pro's island on a screen of 414 x 896 points. This phone's camera is a round hole much nearer the
 * top. The pill is given in the panel's pixels: boot-arg island_px=TOP,WIDTH,HEIGHT, default 8,230,88, round a hole
 * whose centre is some 52 pixels down on a panel of 1080 x 2400. They are made points by the screen's size in points
 * over the panel's in pixels (the kernel's /chosen/darwin-panel-size): 414 x 920 points on that panel, the kernel's
 * canvas of the panel's shape (MiniIOMobileFramebuffer.cpp), or 414 x 896 stretched onto it with boot-arg fbcanvas=0.
 */
static double island_top = 8, island_width = 230, island_height = 88;
static double points_x = 414.0 / 1080.0, points_y = 896.0 / 2400.0;

/* points_x and points_y from the screen and the panel, once SpringBoard asks where the island goes (UIKit is up) */
static void
measure(void)
{
	static bool measured, missed;
	uint32_t panel[2] = { 0, 0 };
	char line[160];

	if (measured) {
		return;
	}
	io_registry_entry_t chosen = IORegistryEntryFromPath(MACH_PORT_NULL, "IODeviceTree:/chosen");
	if (chosen) {
		CFTypeRef size = IORegistryEntryCreateCFProperty(chosen, CFSTR("darwin-panel-size"), kCFAllocatorDefault, 0);
		if (size != NULL && CFGetTypeID(size) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)size) == sizeof(panel)) {
			CFDataGetBytes((CFDataRef)size, CFRangeMake(0, sizeof(panel)), (UInt8 *)panel);
		}
		if (size != NULL) {
			CFRelease(size);
		}
		IOObjectRelease(chosen);
	}
	id screen = ((id (*)(Class, SEL))objc_msgSend)(objc_getClass("UIScreen"), sel_registerName("mainScreen"));
	CGRect bounds = screen != nil ? ((CGRect (*)(id, SEL))objc_msgSend)(screen, sel_registerName("bounds")) : CGRectZero;
	if (panel[0] == 0 || panel[1] == 0 || bounds.size.width <= 0 || bounds.size.height <= 0) {
		if (!missed) {
			missed = true;
			say("darwin: island: no panel size or no screen yet: points as on 414 x 896 over 1080 x 2400\n");
		}
		return;
	}
	measured = true;
	points_x = bounds.size.width / panel[0];
	points_y = bounds.size.height / panel[1];
	snprintf(line, sizeof(line), "darwin: island: %.2f x %.2f points, %.2f below the top (%gx%g points on %ux%u pixels)\n",
	         island_width * points_x, island_height * points_y, island_top * points_y, bounds.size.width,
	         bounds.size.height, panel[0], panel[1]);
	say(line);
}

static CGSize
our_sensor_region_size(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	measure();
	return CGSizeMake(island_width * points_x, island_height * points_y);
}

static double
our_minimum_screen_edge_inset(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	measure();
	return island_top * points_y;
}

static void
place(const char *args)
{
	Class metrics = objc_getClass("SBUISystemApertureLayoutMetrics");
	Method size = metrics != Nil ? class_getInstanceMethod(metrics, sel_registerName("sensorRegionSize")) : NULL;
	Method inset = metrics != Nil ? class_getInstanceMethod(metrics, sel_registerName("_minimumScreenEdgeInset")) : NULL;
	const char *at = strstr(args, "island_px=");
	char line[160];

	if (at != NULL) {
		int top, width, height;

		if (sscanf(at + strlen("island_px="), "%d,%d,%d", &top, &width, &height) == 3 && top >= 0 && width > 0 &&
		    height > 0) {
			island_top = top;
			island_width = width;
			island_height = height;
		}
	}
	if (!typed(size, "{CGSize=dd}@:") || !typed(inset, "d@:")) {
		say("darwin: island: SBUISystemApertureLayoutMetrics not as on 27.2: the island where SpringBoard puts it\n");
		return;
	}
	method_setImplementation(size, (IMP)our_sensor_region_size);
	method_setImplementation(inset, (IMP)our_minimum_screen_edge_inset);
	snprintf(line, sizeof(line), "darwin: island: %.0f x %.0f pixels, %.0f below the top\n", island_width, island_height,
	         island_top);
	say(line);
}

/*
 * Boot-arg island_dump=1: what SpringBoard made of it, a minute and three minutes after its start -- the aperture said
 * available, the artwork subtype, SpringBoardUIServices' metrics of the sensor region, and every window, those of the
 * aperture with their views.
 */
static SEL
sel(const char *name)
{
	return sel_registerName(name);
}

static bool
has(id o, const char *name)
{
	return o != nil && class_respondsToSelector(object_getClass(o), sel(name));
}

static id
call(id o, const char *name)
{
	return has(o, name) ? ((id (*)(id, SEL))objc_msgSend)(o, sel(name)) : nil;
}

static const char *
text_of(id s)
{
	const char *t = s != nil ? ((const char *(*)(id, SEL))objc_msgSend)(s, sel("UTF8String")) : NULL;

	return t != NULL ? t : "(nil)";
}

static void
sayf_lines(const char *head, const char *text, size_t most)
{
	char line[400];
	size_t n = 0;

	while (*text != '\0' && n < most) {
		const char *end = strchr(text, '\n');
		size_t len = end != NULL ? (size_t)(end - text) : strlen(text);

		snprintf(line, sizeof(line), "darwin: island: %s %.*s\n", head, (int)(len > 300 ? 300 : len), text);
		say(line);
		n += len + 1;
		text += len;
		if (*text == '\n') {
			text++;
		}
	}
}

static void
dump(void)
{
	bool (*available)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "SBSIsSystemApertureAvailable");
	long long (*subtype)(void) = (long long (*)(void))dlsym(RTLD_DEFAULT, "SBFEffectiveArtworkSubtype");
	Class metrics_class = objc_getClass("SBUISystemApertureLayoutMetrics"), window_class = objc_getClass("UIWindow");
	id m = metrics_class != nil ? call((id)metrics_class, "sharedInstanceForEmbeddedDisplay") : nil, all;
	char line[400];
	long count;

	snprintf(line, sizeof(line), "darwin: island: dump: available %d subtype %lld metrics %s\n",
	         available != NULL ? available() : -1, subtype != NULL ? subtype() : -1LL, m != nil ? "yes" : "no");
	say(line);
	if (m != nil) {
		CGSize s = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("sensorRegionSize"));
		CGRect r = ((CGRect (*)(id, SEL))objc_msgSend)(m, sel("interSensorRegionInWindowSpace"));
		CGSize c = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("maximumCompactSize"));
		CGSize mn = ((CGSize (*)(id, SEL))objc_msgSend)(m, sel("minimumMinimalSize"));
		long long v = ((long long (*)(id, SEL))objc_msgSend)(m, sel("sensorVariant"));

		snprintf(line, sizeof(line), "darwin: island: dump: sensor %.2fx%.2f intersensor %.2f,%.2f %.2fx%.2f variant %lld "
		         "compact %.2fx%.2f minimal %.2fx%.2f\n", s.width, s.height, r.origin.x, r.origin.y, r.size.width,
		         r.size.height, v, c.width, c.height, mn.width, mn.height);
		say(line);
	}
	if (window_class == nil) {
		return;
	}
	all = ((id (*)(id, SEL, BOOL, BOOL))objc_msgSend)((id)window_class,
	                                                  sel("allWindowsIncludingInternalWindows:onlyVisibleWindows:"), YES, NO);
	count = all != nil ? ((long (*)(id, SEL))objc_msgSend)(all, sel("count")) : 0;
	for (long i = 0; i < count; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel("objectAtIndex:"), (unsigned long)i);
		const char *name = class_getName(object_getClass(w));
		CGRect f = ((CGRect (*)(id, SEL))objc_msgSend)(w, sel("frame"));
		double level = ((double (*)(id, SEL))objc_msgSend)(w, sel("windowLevel"));
		double alpha = ((double (*)(id, SEL))objc_msgSend)(w, sel("alpha"));
		BOOL hidden = ((BOOL (*)(id, SEL))objc_msgSend)(w, sel("isHidden"));

		snprintf(line, sizeof(line), "darwin: island: dump: window %s %.1f,%.1f %.1fx%.1f level %.0f alpha %.2f%s root %s\n",
		         name, f.origin.x, f.origin.y, f.size.width, f.size.height, level, alpha, hidden ? " hidden" : "",
		         class_getName(object_getClass(call(w, "rootViewController"))));
		say(line);
		if (strstr(name, "Aperture") != NULL) {
			sayf_lines("view", text_of(call(w, "recursiveDescription")), 12000);
		}
	}
	for (long i = 0; i < count; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel("objectAtIndex:"), (unsigned long)i);
		id sa = call(call(w, "windowScene"), "systemApertureController");

		if (sa != nil) {
			sayf_lines("controller", text_of(call(sa, "description")), 3000);
			if (has(sa, "defaultIslandFrameInCoordinateSpace:")) {
				CGRect r = ((CGRect (*)(id, SEL, id))objc_msgSend)(sa, sel("defaultIslandFrameInCoordinateSpace:"), w);

				snprintf(line, sizeof(line), "darwin: island: dump: default island %.2f,%.2f %.2fx%.2f in %s\n",
				         r.origin.x, r.origin.y, r.size.width, r.size.height, class_getName(object_getClass(w)));
				say(line);
			}
			break;
		}
	}
}

__attribute__((constructor)) static void
island_start(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "island=0") != NULL) {
		return;
	}
	if (dlsym(RTLD_DEFAULT, "MGCopyAnswerWithError") == NULL) {
		say("darwin: island: no MGCopyAnswerWithError: MobileGestalt left alone\n");
		return;
	}
	/* (MGCopyAnswer first: our MGGetBoolAnswer goes past both, to MGCopyAnswerWithError) */
	if (branch("MGCopyAnswer", (const void *)our_MGCopyAnswer) && branch("MGGetBoolAnswer", (const void *)our_MGGetBoolAnswer)) {
		say("darwin: island: MobileGestalt says DeviceSupportsDynamicIsland\n");
	}
	draw_black();
	place(args);
	if (strstr(args, "island_dump=1") != NULL) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ dump(); });
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ dump(); });
	}
}
