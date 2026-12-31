/*
 * A program at the modem's sysctls (bsd/sys/board/uapi/phone.h), for the tests of what answers them (wms_test.c, voice_test.c), and
 * whether it is one of the system's. Include it after the driver.
 */
#ifndef PHONE_SYSCTL_MODEL_H
#define PHONE_SYSCTL_MODEL_H

static bool stranger;                           /* the program is an application somebody installed */
bool
darwin_phone_allowed(void)
{
	return !stranger;
}

/* The handler's error; *GOT, where it is wanted: how much was read. */
static int
program(sysctl_handler_t handler, const void *written, size_t length, void *read, size_t room, size_t *got)
{
	struct sysctl_req request = { .newptr = (void *)(uintptr_t)written, .newlen = length, .oldptr = read, .oldlen = room };
	const int error = handler(NULL, NULL, 0, &request);

	if (got != NULL) {
		*got = request.oldidx;
	}
	return error;
}

#endif /* PHONE_SYSCTL_MODEL_H */
