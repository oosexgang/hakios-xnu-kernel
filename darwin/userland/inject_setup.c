/*
 * libhakios-setup.dylib: inside Setup (the setup assistant, "Hello"), the panes that cannot finish here left out.
 *
 * - Wi-Fi (BuddyWiFiController): the phone has no Wi-Fi of its own yet, and the pane waits for a network that never
 *   comes. Left out, as for a device that needs no network to go on; activation is answered on the phone itself
 *   (libhakios-mad in mobileactivationd), and the panes that want the network after it see none and offer to skip.
 *   Boot-arg setup_wifi=1 keeps it (for when Wi-Fi works).
 * - Appearance (Setup.BuddyAppearanceController, text and icons Default, Medium or Large): Continue did nothing, the
 *   assistant stopped there (run 000637, 3.12). Left out: the size stays Default, Settings > Display changes it.
 *   Boot-arg setup_appearance=1 keeps it.
 * - Activation (BuddyActivationFlow, ActivationController): "It may take a few minutes to activate your iPhone",
 *   for good, with no network to Apple's server (run 001054, 3.12). The phone is activated here already
 *   (mobileactivationd answers "Activated", libhakios-mad), so the flow is not needed. Boot-arg setup_activation=1
 *   keeps it.
 *
 * - "iPhone Partially Set Up" (Setup.BuddyPostActivationAppStateController): after a run that ended inside the
 *   assistant, "erase and start over" or "continue". Erase spins for good here (no erasing from Setup on this phone),
 *   and the pane took no taps meanwhile (run 140745, 3.12). Left out: the assistant goes on with what was set up.
 *   Boot-arg setup_partial=1 keeps it.
 *
 * Each by its controllerNeedsToRun answering NO (BuddyActivationFlow's is a class method). What is done is said on
 * the console: an application's standard error goes nowhere the run's log sees.
 */
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
say(const char *text)
{
	static int fd = -2;

	if (fd == -2) {
		fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	write(fd >= 0 ? fd : 2, text, strlen(text));
}

static bool
boot_arg_given(const char *word)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1, n = strlen(word);

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return false;
	}
	for (const char *p = args; (p = strstr(p, word)) != NULL; p += n) {
		if ((p == args || p[-1] == ' ') && (p[n] == ' ' || p[n] == 0)) {
			return true;
		}
	}
	return false;
}

static bool
wifi_not_needed(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	say("hakios: Setup: the Wi-Fi pane is not needed (no Wi-Fi here yet)\n");
	return false;
}

static bool
appearance_not_needed(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	say("hakios: Setup: the Appearance pane is not needed (Default)\n");
	return false;
}

static bool
activation_not_needed(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	say("hakios: Setup: activation is not needed (activated here)\n");
	return false;
}

static bool
partial_not_needed(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	say("hakios: Setup: the partial setup pane is not needed (continued)\n");
	return false;
}

static void
leave_out(const char *class_name, bool class_method, const char *what, const char *keep, IMP answer)
{
	Class cls = objc_getClass(class_name);
	SEL sel = sel_registerName("controllerNeedsToRun");
	Method needs = cls ? (class_method ? class_getClassMethod(cls, sel) : class_getInstanceMethod(cls, sel)) : NULL;
	const char *types = needs ? method_getTypeEncoding(needs) : NULL;
	char line[256];

	if (boot_arg_given(keep)) {
		snprintf(line, sizeof(line), "hakios: Setup: the %s pane kept (%s)\n", what, keep);
	} else if (needs == NULL || types == NULL || types[0] != 'B') {
		snprintf(line, sizeof(line), "hakios: Setup: no -[%s controllerNeedsToRun] returning a BOOL: the %s pane left alone\n",
		    class_name, what);
	} else {
		method_setImplementation(needs, answer);
		snprintf(line, sizeof(line), "hakios: Setup: the %s pane left out (%s keeps it)\n", what, keep);
	}
	say(line);
}

__attribute__((constructor)) static void
setup_init(void)
{
	leave_out("BuddyWiFiController", false, "Wi-Fi", "setup_wifi=1", (IMP)wifi_not_needed);
	leave_out("_TtC5Setup25BuddyAppearanceController", false, "Appearance", "setup_appearance=1", (IMP)appearance_not_needed);
	leave_out("BuddyActivationFlow", true, "activation flow", "setup_activation=1", (IMP)activation_not_needed);
	leave_out("ActivationController", false, "activation", "setup_activation=1", (IMP)activation_not_needed);
	leave_out("_TtC5Setup37BuddyPostActivationAppStateController", false, "partial setup", "setup_partial=1",
	    (IMP)partial_not_needed);
}
