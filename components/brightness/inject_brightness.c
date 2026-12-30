/*
 * libhakios-brightness.dylib: Darwin's brightness slider and its automatic brightness switch, to the kernel's
 * backlight (hw.backlight.*: drivers/board/backlight.c).
 *
 * On iOS 27 CoreBrightness may pass "DisplayBrightness" / "DisplayBrightness2" as either a scalar CFNumber (0.0..1.0)
 * or a CFDictionary containing "Brightness", clients use setProperty:withKey:andDisplay: (not forKey:), Control Center's
 * DisplayModule registers for "CBBrightnessControlAvailable" and "CBAutoBrightnessAvailable", and Settings'
 * DisplayAndBrightnessSettings uses "DisplayBrightness2Available", "DisplayBrightness2",
 * "DisplayBrightnessAuto2Available", and "DisplayBrightnessAuto2".
 *
 * Boot-arg bl_trace=1: every key set, asked for, or registered through these methods, with its value (including
 * dictionary descriptions for non-numeric values), on standard error.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#ifdef __BLOCKS__
#include <Block.h>
#endif

typedef signed char (*set_fn)(id, SEL, id, id);
typedef id (*copy_fn)(id, SEL, id);
typedef signed char (*set_disp_fn)(id, SEL, id, id, unsigned long long);
typedef id (*copy_disp_fn)(id, SEL, id, unsigned long long);
#ifdef __BLOCKS__
typedef void (^notify_block_t)(id, id);
typedef void (*reg_fn)(id, SEL, notify_block_t, id);
#endif

/* the two classes: client (any process) and server (backboardd) */
enum { CLIENT, SERVER, CLASSES };
static const char *const class_names[CLASSES] = { "BrightnessSystemClient", "BrightnessSystem" };
static set_fn original_set[CLASSES];
static copy_fn original_copy[CLASSES];
static set_disp_fn original_set_disp[CLASSES];
static copy_disp_fn original_copy_disp[CLASSES];
#ifdef __BLOCKS__
static reg_fn original_reg[CLASSES];
#endif
static bool trace;
static char process[64] = "?";

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

static bool
read_value(const char *name, int *value)
{
	size_t size = sizeof(*value);

	return sysctlbyname(name, value, &size, NULL, 0) == 0;
}

static bool
write_value(const char *name, int value)
{
	return sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0;
}

/* a number or a boolean, as a double; false if it is neither */
static bool
number_of(CFTypeRef value, double *out)
{
	if (value == NULL) {
		return false;
	}
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		*out = CFBooleanGetValue((CFBooleanRef)value) ? 1.0 : 0.0;
		return true;
	}
	if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		return CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, out);
	}
	return false;
}

/* extract 0..1 brightness from either a scalar CFNumber or a CoreBrightness CFDictionary */
static bool
brightness_of(CFTypeRef value, double *out)
{
	if (number_of(value, out)) {
		return true;
	}
	if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		CFDictionaryRef d = (CFDictionaryRef)value;
		CFTypeRef v = CFDictionaryGetValue(d, CFSTR("Brightness"));
		if (v == NULL) {
			v = CFDictionaryGetValue(d, CFSTR("DisplayBrightness"));
		}
		if (number_of(v, out)) {
			return true;
		}
	}
	return false;
}

static bool
key_is(CFTypeRef key, CFStringRef name)
{
	return key != NULL && CFGetTypeID(key) == CFStringGetTypeID() && CFEqual(key, name);
}

static bool
is_brightness_key(CFTypeRef key)
{
	return key_is(key, CFSTR("DisplayBrightness")) || key_is(key, CFSTR("DisplayBrightness2"));
}

static bool
is_auto_key(CFTypeRef key)
{
	return key_is(key, CFSTR("DisplayBrightnessAuto")) || key_is(key, CFSTR("DisplayBrightnessAuto2"));
}

static bool
is_available_key(CFTypeRef key)
{
	return key_is(key, CFSTR("CBBrightnessControlAvailable")) ||
	    key_is(key, CFSTR("CBAutoBrightnessAvailable")) ||
	    key_is(key, CFSTR("DisplayBrightness2Available")) ||
	    key_is(key, CFSTR("DisplayBrightnessAuto2Available"));
}

static void
trace_key(const char *what, int which, CFTypeRef key, CFTypeRef value)
{
	char k[96] = "?", desc[220] = "", line[420];
	double number = 0;

	if (!trace) {
		return;
	}
	if (key != NULL && CFGetTypeID(key) == CFStringGetTypeID()) {
		CFStringGetCString((CFStringRef)key, k, sizeof(k), kCFStringEncodingUTF8);
	}
	if (number_of(value, &number)) {
		snprintf(line, sizeof(line), "hakios-brightness: %s: %s %s %s = %g\n", process, class_names[which], what, k, number);
	} else if (value != NULL) {
		CFStringRef s = CFCopyDescription(value);
		if (s != NULL) {
			CFStringGetCString(s, desc, sizeof(desc), kCFStringEncodingUTF8);
			CFRelease(s);
			for (char *p = desc; *p != '\0'; p++) {
				if (*p == '\n' || *p == '\r' || *p == '\t') {
					*p = ' ';
				}
			}
		}
		snprintf(line, sizeof(line), "hakios-brightness: %s: %s %s %s = %s\n", process, class_names[which], what, k, desc);
	} else {
		snprintf(line, sizeof(line), "hakios-brightness: %s: %s %s %s = nil\n", process, class_names[which], what, k);
	}
	say(line);
}

/* What the kernel is told, for a property of ours (any other is not looked at). */
static void
to_kernel(CFTypeRef key, CFTypeRef value)
{
	double number;

	if (is_brightness_key(key)) {
		if (!brightness_of(value, &number) || !(number == number)) {
			return;
		}
		number = number < 0.0 ? 0.0 : number > 1.0 ? 1.0 : number;
		write_value("hw.backlight.level", (int)(number * 1000.0 + 0.5));
	} else if (is_auto_key(key)) {
		if (!number_of(value, &number)) {
			return;
		}
		write_value("hw.backlight.auto", number != 0.0);
	}
}

/* The kernel's answer for one of ours, retained (a copy); NULL for any other key. */
static CFTypeRef
from_kernel(CFTypeRef key, CFTypeRef theirs)
{
	int value;

	if (is_available_key(key)) {
		return CFRetain(kCFBooleanTrue);
	}
	if (key_is(key, CFSTR("DisplayBrightnessFactor"))) {
		float one = 1.0f;
		return CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &one);
	}
	if (is_brightness_key(key)) {
		int automatic = 0;
		float level;
		CFNumberRef num;

		if (!read_value(read_value("hw.backlight.auto", &automatic) && automatic ? "hw.backlight.shown" : "hw.backlight.level",
		    &value)) {
			return NULL;
		}
		level = (float)value / 1000.0f;
		num = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloatType, &level);
		if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID() && num != NULL) {
			CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)theirs);
			if (m != NULL) {
				CFDictionarySetValue(m, CFSTR("Brightness"), num);
				CFRelease(num);
				return m;
			}
		}
		return num;
	}
	if (is_auto_key(key)) {
		if (!read_value("hw.backlight.auto", &value)) {
			return NULL;
		}
		return CFRetain(value ? kCFBooleanTrue : kCFBooleanFalse);
	}
	return NULL;
}

static signed char
set_property(int which, id self, SEL selector, id value, id key)
{
	trace_key("set", which, (CFTypeRef)key, (CFTypeRef)value);
	to_kernel((CFTypeRef)key, (CFTypeRef)value);
	return original_set[which](self, selector, value, key);
}

static id
copy_property(int which, id self, SEL selector, id key)
{
	id theirs = original_copy[which](self, selector, key);
	CFTypeRef ours = from_kernel((CFTypeRef)key, (CFTypeRef)theirs);

	if (ours != NULL) {
		if (theirs != nil) {
			CFRelease((CFTypeRef)theirs);
		}
		trace_key("copy (ours)", which, (CFTypeRef)key, ours);
		return (id)ours;
	}
	trace_key("copy", which, (CFTypeRef)key, (CFTypeRef)theirs);
	return theirs;
}

static signed char
set_property_disp(int which, id self, SEL selector, id value, id key, unsigned long long disp)
{
	trace_key("set[disp]", which, (CFTypeRef)key, (CFTypeRef)value);
	to_kernel((CFTypeRef)key, (CFTypeRef)value);
	return original_set_disp[which](self, selector, value, key, disp);
}

static id
copy_property_disp(int which, id self, SEL selector, id key, unsigned long long disp)
{
	id theirs = original_copy_disp[which](self, selector, key, disp);
	CFTypeRef ours = from_kernel((CFTypeRef)key, (CFTypeRef)theirs);

	if (ours != NULL) {
		if (theirs != nil) {
			CFRelease((CFTypeRef)theirs);
		}
		trace_key("copy[disp] (ours)", which, (CFTypeRef)key, ours);
		return (id)ours;
	}
	trace_key("copy[disp]", which, (CFTypeRef)key, (CFTypeRef)theirs);
	return theirs;
}

#ifdef __BLOCKS__
static void
reg_notify(int which, id self, SEL selector, notify_block_t block, id properties)
{
	CFArrayRef props_copy = NULL;
	notify_block_t copied = NULL;
	notify_block_t wrapped = NULL;

	if (properties != NULL && CFGetTypeID((CFTypeRef)properties) == CFArrayGetTypeID()) {
		CFIndex n = CFArrayGetCount((CFArrayRef)properties);
		props_copy = CFArrayCreateCopy(kCFAllocatorDefault, (CFArrayRef)properties);
		for (CFIndex i = 0; i < n; i++) {
			trace_key("reg", which, CFArrayGetValueAtIndex((CFArrayRef)properties, i), NULL);
		}
	}
	if (block != NULL) {
		copied = Block_copy(block);
		wrapped = Block_copy(^(id key, id value) {
			CFTypeRef ours = from_kernel((CFTypeRef)key, (CFTypeRef)value);
			if (ours != NULL) {
				trace_key("notify (ours)", which, (CFTypeRef)key, ours);
				copied(key, (id)ours);
				CFRelease(ours);
				return;
			}
			trace_key("notify", which, (CFTypeRef)key, (CFTypeRef)value);
			copied(key, value);
		});
	}
	original_reg[which](self, selector, wrapped, properties);
	if (copied != NULL && props_copy != NULL) {
		dispatch_async(dispatch_get_main_queue(), ^{
			CFIndex n = CFArrayGetCount(props_copy);
			for (CFIndex i = 0; i < n; i++) {
				CFTypeRef k = CFArrayGetValueAtIndex(props_copy, i);
				CFTypeRef ours = from_kernel(k, NULL);
				if (ours != NULL) {
					trace_key("notify-init (ours)", which, k, ours);
					copied((id)k, (id)ours);
					CFRelease(ours);
				}
			}
			CFRelease(props_copy);
		});
	} else if (props_copy != NULL) {
		CFRelease(props_copy);
	}
}
#endif

static signed char client_set(id s, SEL c, id v, id k) { return set_property(CLIENT, s, c, v, k); }
static signed char server_set(id s, SEL c, id v, id k) { return set_property(SERVER, s, c, v, k); }
static id client_copy(id s, SEL c, id k) { return copy_property(CLIENT, s, c, k); }
static id server_copy(id s, SEL c, id k) { return copy_property(SERVER, s, c, k); }
static signed char client_set_disp(id s, SEL c, id v, id k, unsigned long long d) { return set_property_disp(CLIENT, s, c, v, k, d); }
static signed char server_set_disp(id s, SEL c, id v, id k, unsigned long long d) { return set_property_disp(SERVER, s, c, v, k, d); }
static id client_copy_disp(id s, SEL c, id k, unsigned long long d) { return copy_property_disp(CLIENT, s, c, k, d); }
static id server_copy_disp(id s, SEL c, id k, unsigned long long d) { return copy_property_disp(SERVER, s, c, k, d); }
#ifdef __BLOCKS__
static void client_reg(id s, SEL c, notify_block_t b, id p) { reg_notify(CLIENT, s, c, b, p); }
static void server_reg(id s, SEL c, notify_block_t b, id p) { reg_notify(SERVER, s, c, b, p); }
#endif
static const IMP set_imps[CLASSES] = { (IMP)client_set, (IMP)server_set };
static const IMP copy_imps[CLASSES] = { (IMP)client_copy, (IMP)server_copy };
static const IMP set_disp_imps[CLASSES] = { (IMP)client_set_disp, (IMP)server_set_disp };
static const IMP copy_disp_imps[CLASSES] = { (IMP)client_copy_disp, (IMP)server_copy_disp };
#ifdef __BLOCKS__
static const IMP reg_imps[CLASSES] = { (IMP)client_reg, (IMP)server_reg };
#endif

/* a method's type encoding without the offsets ("B32@0:8@16@24" -> "B@:@@") */
static bool
types_of(Method m, char *out, size_t size)
{
	const char *t = method_getTypeEncoding(m);
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return true;
}

static bool looked[CLASSES];

static void
hook(int which)
{
	Class cls = __atomic_load_n(&looked[which], __ATOMIC_ACQUIRE) ? NULL : objc_getClass(class_names[which]);
	Method set = cls ? class_getInstanceMethod(cls, sel_registerName("setProperty:forKey:")) : NULL;
	Method copy = cls ? class_getInstanceMethod(cls, sel_registerName("copyPropertyForKey:")) : NULL;
	Method setd = cls ? class_getInstanceMethod(cls, sel_registerName("setProperty:withKey:andDisplay:")) : NULL;
	Method copyd = cls ? class_getInstanceMethod(cls, sel_registerName("copyPropertyForKey:andDisplay:")) : NULL;
#ifdef __BLOCKS__
	Method reg = cls ? class_getInstanceMethod(cls, sel_registerName("registerNotificationBlock:forProperties:")) : NULL;
	char reg_types[32] = "?";
#endif
	char set_types[32] = "?", copy_types[32] = "?", setd_types[32] = "?", copyd_types[32] = "?", line[360];

	if (cls == NULL) {
		return;
	}
	if (setd == NULL) {
		setd = class_getInstanceMethod(cls, sel_registerName("setProperty:forKey:andDisplay:"));
	}
	__atomic_store_n(&looked[which], true, __ATOMIC_RELEASE);
	if (set != NULL && types_of(set, set_types, sizeof(set_types)) &&
	    (strcmp(set_types, "B@:@@") == 0 || strcmp(set_types, "c@:@@") == 0)) {
		original_set[which] = (set_fn)method_getImplementation(set);
		method_setImplementation(set, set_imps[which]);
	}
	if (copy != NULL && types_of(copy, copy_types, sizeof(copy_types)) && strcmp(copy_types, "@@:@") == 0) {
		original_copy[which] = (copy_fn)method_getImplementation(copy);
		method_setImplementation(copy, copy_imps[which]);
	}
	if (setd != NULL && types_of(setd, setd_types, sizeof(setd_types)) &&
	    (strcmp(setd_types, "B@:@@Q") == 0 || strcmp(setd_types, "c@:@@Q") == 0)) {
		original_set_disp[which] = (set_disp_fn)method_getImplementation(setd);
		method_setImplementation(setd, set_disp_imps[which]);
	}
	if (copyd != NULL && types_of(copyd, copyd_types, sizeof(copyd_types)) && strcmp(copyd_types, "@@:@Q") == 0) {
		original_copy_disp[which] = (copy_disp_fn)method_getImplementation(copyd);
		method_setImplementation(copyd, copy_disp_imps[which]);
	}
#ifdef __BLOCKS__
	if (reg != NULL && types_of(reg, reg_types, sizeof(reg_types)) &&
	    (strcmp(reg_types, "v@:@?@") == 0 || strcmp(reg_types, "v@:@@") == 0)) {
		original_reg[which] = (reg_fn)method_getImplementation(reg);
		method_setImplementation(reg, reg_imps[which]);
	}
	snprintf(line, sizeof(line),
	    "hakios-brightness: %s: %s: set=%s(%s) copy=%s(%s) setd=%s(%s) copyd=%s(%s) reg=%s(%s)\n",
	    process, class_names[which],
	    original_set[which] ? "ours" : "no", set_types,
	    original_copy[which] ? "ours" : "no", copy_types,
	    original_set_disp[which] ? "ours" : "no", setd_types,
	    original_copy_disp[which] ? "ours" : "no", copyd_types,
	    original_reg[which] ? "ours" : "no", reg_types);
#else
	snprintf(line, sizeof(line),
	    "hakios-brightness: %s: %s: set=%s(%s) copy=%s(%s) setd=%s(%s) copyd=%s(%s)\n",
	    process, class_names[which],
	    original_set[which] ? "ours" : "no", set_types,
	    original_copy[which] ? "ours" : "no", copy_types,
	    original_set_disp[which] ? "ours" : "no", setd_types,
	    original_copy_disp[which] ? "ours" : "no", copyd_types);
#endif
	say(line);
}

static bool hook_queued;

static void
hook_late(void *context __attribute__((unused)))
{
	__atomic_store_n(&hook_queued, false, __ATOMIC_SEQ_CST);
	for (int which = 0; which < CLASSES; which++) {
		hook(which);
	}
}

static void
image_loaded(const struct mach_header *header __attribute__((unused)))
{
	bool wanted = false;

	for (int which = 0; which < CLASSES; which++) {
		wanted = wanted || !__atomic_load_n(&looked[which], __ATOMIC_ACQUIRE);
	}
	if (wanted && !__atomic_exchange_n(&hook_queued, true, __ATOMIC_SEQ_CST)) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, hook_late);
	}
}

__attribute__((constructor)) static void
brightness_init(void)
{
	char arguments[1024];
	size_t size = sizeof(arguments);
	int backend_ok;
	char backend[16] = "?";
	size_t backend_size = sizeof(backend);

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		arguments[sizeof(arguments) - 1] = '\0';
		trace = strstr(arguments, "bl_trace=1") != NULL;
	}
	{
		const char *name = getprogname();

		if (name != NULL) {
			strlcpy(process, name, sizeof(process));
		}
	}
	backend_ok = sysctlbyname("hw.backlight.backend", backend, &backend_size, NULL, 0) == 0;
	if (!backend_ok || strcmp(backend, "none") == 0) {
		char line[160];

		snprintf(line, sizeof(line), "hakios-brightness: %s: the kernel has no backlight (%s): CoreBrightness left alone\n",
		    process, backend_ok ? backend : "no hw.backlight");
		say(line);
		return;
	}
	for (int which = 0; which < CLASSES; which++) {
		hook(which);
	}
	objc_addLoadImageFunc(image_loaded);
}
