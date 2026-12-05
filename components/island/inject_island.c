/*
 * libhakios-island.dylib: the Dynamic Island, in SpringBoard.
 *
 * SpringBoard shows the island (its "system aperture") where SpringBoardServices' SBSIsSystemApertureAvailable() says
 * so, and that asks one thing of MobileGestalt: MGGetBoolAnswer("DeviceSupportsDynamicIsland") (24B119: the block of
 * SBSIsSystemApertureAvailable; TelephonyUtilities, QuartzCore and others ask the same key). The iPhone whose identity
 * this phone has (the device tree's /product, arch/arm64/boot/mkidentity.py) has no island, so the answer is no.
 * Answered yes here, the island is drawn, round the punch hole this phone's camera has at the top of its screen. The
 * screen's size and class stay as they are: the identity of an iPhone with an island would draw some twice the pixels.
 *
 * The callers are in the dyld shared cache, bound to libMobileGestalt directly, where __interpose does not reach (a
 * first try with it was never called: run 105706). So MGGetBoolAnswer and MGCopyAnswer themselves are made to branch
 * here (ldr x16, #8; br x16; the address), and every other key is answered by MGCopyAnswerWithError(key, NULL, NULL),
 * which does what MGCopyAnswer does (24B119: both are the lookup of the key in the global cache, the error left out),
 * MGGetBoolAnswer's answer being whether that is kCFBooleanTrue, as its own code has it.
 *
 * Boot-arg island=0 leaves MobileGestalt as it is.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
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
		snprintf(line, sizeof(line), "hakios: island: %s(DeviceSupportsDynamicIsland) -> yes\n", how);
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
		snprintf(line, sizeof(line), "hakios: island: no %s: left alone\n", name);
		say(line);
		return false;
	}
	where = (uint64_t)(uintptr_t)ptrauth_strip(at, ptrauth_key_function_pointer);
	page = (vm_address_t)(where & ~(uint64_t)(vm_page_size - 1));
	len = (vm_size_t)(((where + sizeof(words) + vm_page_size - 1) & ~(uint64_t)(vm_page_size - 1)) - page);
	if (vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		snprintf(line, sizeof(line), "hakios: island: %s not writable: left alone\n", name);
		say(line);
		return false;
	}
	memcpy((void *)(uintptr_t)where, words, sizeof(words));
	vm_protect(mach_task_self(), page, len, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)(uintptr_t)where, sizeof(words));
	return true;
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
		say("hakios: island: no MGCopyAnswerWithError: MobileGestalt left alone\n");
		return;
	}
	/* (MGCopyAnswer first: our MGGetBoolAnswer goes past both, to MGCopyAnswerWithError) */
	if (branch("MGCopyAnswer", (const void *)our_MGCopyAnswer) && branch("MGGetBoolAnswer", (const void *)our_MGGetBoolAnswer)) {
		say("hakios: island: MobileGestalt says DeviceSupportsDynamicIsland\n");
	}
}
