/*
 * pm_test: the system's sleep from a shell, for the kernel's sleep (osfmk/arm64/psci_smp.c psci_smp_sleep_boot_cpu()).
 *
 *   pm_test assertions      what keeps the system awake now: powerd's assertions by process, and their sum
 *   pm_test sleep           asks for system sleep at once (IOPMSleepSystem(), what powerd itself does), as root
 *   pm_test wake SECONDS    asks powerd for a wake so many seconds from now (IOPMSchedulePowerEvent(), kIOPMAutoWake):
 *                           powerd gives the root domain a date, which the kernel turns into the sleeping processor's
 *                           alarm (drivers/iokit/GenericARMPE.cpp wakeSetting())
 *   pm_test cancel SECONDS  takes that wake back again (the same date: give the same SECONDS within the same second)
 *   pm_test debugwake SECONDS  a wake so many seconds after the next sleep, set on the root domain itself
 *                           (WakeRelativeToSleep, which IOPMrootDomain lets a root process set): the kernel's alarm
 *                           without powerd's policy -- powerd puts the wakes asked of it where it likes (the next of its
 *                           own events, a minute and more away)
 *
 * iOS has no pmset and its SDK no IOKit headers: the few functions are declared here, from IOKit's IOPMLib.h.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef mach_port_t io_connect_t;
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef int IOReturn;

extern io_service_t IOServiceGetMatchingService(mach_port_t main, CFDictionaryRef matching);
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern IOReturn IORegistryEntrySetCFProperties(io_object_t entry, CFTypeRef properties);
extern IOReturn IOObjectRelease(io_object_t object);

extern io_connect_t IOPMFindPowerManagement(mach_port_t master);
extern IOReturn IOPMSleepSystem(io_connect_t fb);
extern IOReturn IOServiceClose(io_connect_t connect);
extern IOReturn IOPMSchedulePowerEvent(CFDateRef time_to_wake, CFStringRef my_id, CFStringRef type);
extern IOReturn IOPMCancelScheduledPowerEvent(CFDateRef time_to_wake, CFStringRef my_id, CFStringRef type);
extern IOReturn IOPMCopyAssertionsByProcess(CFDictionaryRef *assertions_by_pid);
extern IOReturn IOPMCopyAssertionsStatus(CFDictionaryRef *assertions_status);

#define kIOPMAutoWake   "wake"

static void
show(CFTypeRef value)
{
	CFStringRef text = CFCopyDescription(value);
	char buffer[16384];

	if (text != NULL && CFStringGetCString(text, buffer, sizeof(buffer), kCFStringEncodingUTF8)) {
		printf("%s\n", buffer);
	}
	if (text != NULL) {
		CFRelease(text);
	}
}

static CFDateRef
from_now(long seconds)
{
	return CFDateCreate(NULL, CFAbsoluteTimeGetCurrent() + (CFAbsoluteTime)seconds);
}

int
main(int argc, char **argv)
{
	IOReturn result;

	if (argc >= 2 && strcmp(argv[1], "assertions") == 0) {
		CFDictionaryRef by_process = NULL, status = NULL;

		result = IOPMCopyAssertionsStatus(&status);
		printf("pm_test: assertions in force (0x%x):\n", result);
		if (status != NULL) {
			show(status);
			CFRelease(status);
		}
		result = IOPMCopyAssertionsByProcess(&by_process);
		printf("pm_test: assertions by process (0x%x):\n", result);
		if (by_process != NULL) {
			show(by_process);
			CFRelease(by_process);
		}
		return 0;
	}
	if (argc >= 2 && strcmp(argv[1], "sleep") == 0) {
		io_connect_t root = IOPMFindPowerManagement(MACH_PORT_NULL);

		if (root == MACH_PORT_NULL) {
			printf("pm_test: no power management (IOPMFindPowerManagement)\n");
			return 1;
		}
		result = IOPMSleepSystem(root);
		printf("pm_test: IOPMSleepSystem: 0x%x%s\n", result,
		    result == 0 ? "" : result == (IOReturn)0xe00002e2 ? " (not permitted: the kernel refuses sleep)" : "");
		IOServiceClose(root);
		return result == 0 ? 0 : 1;
	}
	if (argc >= 3 && strcmp(argv[1], "debugwake") == 0) {
		int seconds = (int)strtol(argv[2], NULL, 0);
		io_service_t root = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("IOPMrootDomain"));
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &seconds);
		const void *key = CFSTR("WakeRelativeToSleep"), *value = number;
		CFDictionaryRef properties = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		result = root != MACH_PORT_NULL ? IORegistryEntrySetCFProperties(root, properties) : -1;
		printf("pm_test: debugwake %d s after the next sleep: 0x%x\n", seconds, result);
		CFRelease(properties);
		CFRelease(number);
		if (root != MACH_PORT_NULL) {
			IOObjectRelease(root);
		}
		return result == 0 ? 0 : 1;
	}
	if (argc >= 3 && (strcmp(argv[1], "wake") == 0 || strcmp(argv[1], "cancel") == 0)) {
		long seconds = strtol(argv[2], NULL, 0);
		CFDateRef when = from_now(seconds);

		if (strcmp(argv[1], "wake") == 0) {
			result = IOPMSchedulePowerEvent(when, CFSTR("pm_test"), CFSTR(kIOPMAutoWake));
		} else {
			result = IOPMCancelScheduledPowerEvent(when, CFSTR("pm_test"), CFSTR(kIOPMAutoWake));
		}
		printf("pm_test: %s in %ld s: 0x%x\n", argv[1], seconds, result);
		CFRelease(when);
		return result == 0 ? 0 : 1;
	}
	fprintf(stderr, "usage: pm_test assertions | sleep | wake SECONDS | cancel SECONDS | debugwake SECONDS\n");
	return 2;
}
