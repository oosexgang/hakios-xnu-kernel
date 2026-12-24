/*
 * devname_test [NAME]: the device's name, as Settings > General > About has it. With NAME, it is set the way that pane
 * sets it -- SetDeviceName() of Preferences.framework, which asks lockdownd (lockdown_set_value, DeviceName), which
 * writes the system configuration's ComputerName, HostName and LocalHostName -- and then read back from each of those
 * who keep it: Preferences' DeviceName() (MobileGestalt's UserAssignedDeviceName, what About shows), configd's
 * ComputerName (what bluetoothd follows, and Settings' Bluetooth pane shows), and the preferences, where it is kept
 * between boots. (lockdownd itself does not say it to a client on the device: "must use MGCopyAnswer instead".) The entitlements (devname_test.entitlements): lockdownd's for a client that sets it,
 * com.apple.private.lockdown.finegrained-set NULL/DeviceName; and configd's for one that reads it,
 * com.apple.developer.device-information.user-assigned-device-name -- without it configd's store has no name to show
 * (Setup:/System is there, its value NULL), nor has MobileGestalt.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef const struct __SCDynamicStore *SCDynamicStoreRef;
typedef const struct __SCPreferences *SCPreferencesRef;
extern SCPreferencesRef SCPreferencesCreate(CFAllocatorRef allocator, CFStringRef name, CFStringRef prefsID);
extern CFDictionaryRef SCPreferencesPathGetValue(SCPreferencesRef prefs, CFStringRef path);
extern CFStringRef SCDynamicStoreCopyComputerName(SCDynamicStoreRef store, CFStringEncoding *encoding);

static void
show(const char *what, CFTypeRef value)
{
	char text[256] = "(none)";

	if (value != NULL && CFGetTypeID(value) == CFStringGetTypeID()) {
		CFStringGetCString(value, text, sizeof(text), kCFStringEncodingUTF8);
	} else if (value != NULL) {
		snprintf(text, sizeof(text), "(not a string)");
	}
	printf("devname_test: %-34s %s\n", what, text);
}

static void
read_back(void (*device_name)(void))
{
	CFStringRef (*name_of)(void) = (CFStringRef (*)(void))device_name;
	CFStringRef computer = SCDynamicStoreCopyComputerName(NULL, NULL);

	show("Preferences' DeviceName():", name_of != NULL ? name_of() : NULL);
	show("configd's ComputerName:", computer);
	SCPreferencesRef preferences = SCPreferencesCreate(NULL, CFSTR("devname_test"), NULL);
	CFDictionaryRef system = preferences != NULL ? SCPreferencesPathGetValue(preferences, CFSTR("/System/System")) : NULL;

	show("the preferences' ComputerName:", system != NULL && CFGetTypeID(system) == CFDictionaryGetTypeID() ?
	    CFDictionaryGetValue(system, CFSTR("ComputerName")) : NULL);
	if (preferences != NULL) {
		CFRelease(preferences);
	}
	if (computer != NULL) {
		CFRelease(computer);
	}
}

int
main(int argc, char **argv)
{
	void *preferences = dlopen("/System/Library/PrivateFrameworks/Preferences.framework/Preferences", RTLD_NOW);
	void (*set_device_name)(CFStringRef) = preferences != NULL ? (void (*)(CFStringRef))dlsym(preferences, "SetDeviceName") : NULL;
	void (*device_name)(void) = preferences != NULL ? (void (*)(void))dlsym(preferences, "DeviceName") : NULL;

	if (set_device_name == NULL || device_name == NULL) {
		printf("devname_test: Preferences.framework's SetDeviceName/DeviceName not found (%s)\n", dlerror());
		return 1;
	}
	read_back(device_name);
	if (argc > 1) {
		CFStringRef name = CFStringCreateWithCString(NULL, argv[1], kCFStringEncodingUTF8);

		printf("devname_test: SetDeviceName(\"%s\")\n", argv[1]);
		set_device_name(name);
		CFRelease(name);
		sleep(2);
		read_back(device_name);
	}
	return 0;
}
