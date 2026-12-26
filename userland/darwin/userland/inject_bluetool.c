/*
 * libdarwin-bluetool.dylib: inside BlueTool (/usr/sbin/BlueTool -R, the job com.apple.BlueTool), the service bluetoothd
 * asks to bring its controller up, answered for this phone's controller.
 *
 * On an iPhone 11 BlueTool boots the Broadcom module: it asks MobileGestalt who made the Wi-Fi (kMGQWifiVendor, from the
 * AppleOLYHAL service of Apple's Wi-Fi driver), picks that module's boot script and firmware, and sends them down the
 * UART. This phone's Bluetooth is a WCN6750's, which the kernel brings up itself -- powered, given the phone's own
 * patch and NVM, and handed to Darwin (bsd/dev/board/bluetooth/bt_wcn6750.c) -- and there is no AppleOLYHAL: MobileGestalt waits for it
 * five seconds at a time, BlueTool says "No WiFi" and asks again, and bluetoothd, waiting for the answer to its "boot"
 * on its own queue, answers nobody meanwhile -- Settings hung in -[CBXpcConnection _sendBarrier] once it went to the
 * background.
 *
 * So in this process com.apple.BlueTool answers by what the kernel did (sysctl kern.darwin.bt_state):
 *   {"script": "boot" or "init", "btaddress"}  result 0 once the controller is Darwin's (state 2) -- waited for while
 *                                              its bring-up is under way (state 1), a minute at most -- else 1, which
 *                                              bluetoothd takes for a failed boot;
 *   {"script": "deepsleep"}                    result 0: the controller sleeps by itself between packets (Qualcomm's
 *                                              in-band sleep, which the kernel answers), and stays powered;
 *   {"script": anything else}                  result 0, said;
 *   {"command": ...}                           output "", said.
 * It has to be the job's own process: launchd starts only a platform binary there. BlueTool's own main never runs
 * (the constructor does not return); in any other process this does nothing.
 *
 * After the MediaTek port's (darwin-redwood, x6826b: userland/src/inject.c, bluetool_serves), which answered success
 * whatever the controller's state.
 */
#include <dispatch/dispatch.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* libxpc, which the SDK here has no header of (as inject_store.c, by its declarations) */
typedef void *xpc_object_t;
typedef xpc_object_t xpc_connection_t;
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary;
#define XPC_TYPE_CONNECTION                     (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY                     (&_xpc_type_dictionary)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER    (1u << 0)
extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, void (^handler)(xpc_object_t object));
extern void xpc_connection_resume(xpc_connection_t connection);
extern void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
extern const struct _xpc_type_s *xpc_get_type(xpc_object_t object);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
extern const char *xpc_dictionary_get_string(xpc_object_t dictionary, const char *key);
extern void xpc_dictionary_set_int64(xpc_object_t dictionary, const char *key, int64_t value);
extern void xpc_dictionary_set_string(xpc_object_t dictionary, const char *key, const char *string);
extern void xpc_release(xpc_object_t object);
extern char *xpc_copy_description(xpc_object_t object);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_dictionary_create(const char *const *keys, const xpc_object_t *values, size_t count);
extern void xpc_dictionary_set_value(xpc_object_t dictionary, const char *key, xpc_object_t value);

static void
say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
say(const char *format, ...)
{
	char line[300];
	va_list list;
	int n;

	va_start(list, format);
	n = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (n > 0) {
		write(2, line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
	}
}

/*
 * the kernel's controller: 0 none, 1 coming up, 2 Darwin's, 3 identified only, -1 failed (bsd/dev/board/bluetooth/bt_wcn6750.c); -2 no such
 * sysctl
 */
static int
bt_state(void)
{
	int state = 0;
	size_t size = sizeof(state);

	return sysctlbyname("kern.darwin.bt_state", &state, &size, NULL, 0) == 0 ? state : -2;
}

/* boot and init: done by the kernel -- 0 once the controller is Darwin's, 1 when it is not and will not be */
static int64_t
booted(const char *script)
{
	int state = bt_state();

	for (unsigned waited = 0; state == 1 && waited < 600; waited++) {
		usleep(100000);
		state = bt_state();
	}
	say("darwin: BlueTool: \"%s\": the kernel's controller is %s (kern.darwin.bt_state %d)\n", script,
	    state == 2 ? "Darwin's: done" : state == 1 ? "still coming up after a minute" : state == 3 ? "identified only (bt=1)" :
	    state == -1 ? "powered down after a failed bring-up" : "not there", state);
	return state == 2 ? 0 : 1;
}

/*
 * bluetoothd's messages: {"kMsgId": "RunBuiltinScript" or "RunCommand", "kMsgArgs": {"script" or "command", ...}}. The
 * answer's "result" (and "output") go at the reply's top and into a "kMsgArgs" of it as well.
 */
static void
answer(xpc_connection_t peer, xpc_object_t message)
{
	xpc_object_t args = xpc_dictionary_get_value(message, "kMsgArgs");
	xpc_object_t from = args != NULL && xpc_get_type(args) == XPC_TYPE_DICTIONARY ? args : message;
	const char *script = xpc_dictionary_get_string(from, "script");
	const char *command = xpc_dictionary_get_string(from, "command");
	xpc_object_t reply = xpc_dictionary_create_reply(message);
	xpc_object_t inner = xpc_dictionary_create(NULL, NULL, 0);

	if (reply == NULL || inner == NULL) {
		return;
	}
	if (script != NULL) {
		int64_t result = 0;

		if (strcmp(script, "boot") == 0 || strcmp(script, "init") == 0) {
			result = booted(script);
		} else {
			say("darwin: BlueTool: \"%s\": nothing to do for the kernel's controller\n", script);
		}
		xpc_dictionary_set_int64(reply, "result", result);
		xpc_dictionary_set_int64(inner, "result", result);
	} else if (command != NULL) {
		say("darwin: BlueTool: command \"%s\": nothing to do for the kernel's controller\n", command);
		xpc_dictionary_set_string(reply, "output", "");
		xpc_dictionary_set_string(inner, "output", "");
		xpc_dictionary_set_int64(inner, "result", 0);
	} else {
		/* (neither: said whole, and answered as a command would be, an empty output and result 0) */
		char *text = xpc_copy_description(message);

		say("darwin: BlueTool: asked %s\n", text != NULL ? text : "(?)");
		free(text);
		xpc_dictionary_set_string(reply, "output", "");
		xpc_dictionary_set_int64(reply, "result", 0);
		xpc_dictionary_set_int64(inner, "result", 0);
	}
	xpc_dictionary_set_value(reply, "kMsgArgs", inner);
	xpc_connection_send_message(peer, reply);
	xpc_release(inner);
	xpc_release(reply);
}

__attribute__((constructor))
static void
bluetool_init(void)
{
	xpc_connection_t listener;

	if (strcmp(getprogname(), "BlueTool") != 0) {
		return;
	}
	listener = xpc_connection_create_mach_service("com.apple.BlueTool", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
			if (xpc_get_type(message) == XPC_TYPE_DICTIONARY) {
				answer(peer, message);
			}
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
	say("darwin: BlueTool: com.apple.BlueTool answers for the kernel's controller (kern.darwin.bt_state %d)\n", bt_state());
	dispatch_main();
}
