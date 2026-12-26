/*
 * Darwin GSI: what the launcher says -- to its console (stderr: the GSI's /data/local/tmp/darwin/console.log), and
 * to the kernel's log too (/dev/kmsg): there it is in the GSI's /metadata/darwin/boot.log, which the phone's own system
 * reads afterwards, in pstore and in a bug report, on the debug image's panel -- what is read of a phone whose /data
 * the GSI's is not. Only the launcher's own lines: the kernel's console stays the console's.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/uio.h>
#include <unistd.h>

#include "say.h"

static int kmsg = -1;

void
say_to_kmsg(void)
{
	if (kmsg >= 0) {
		return;
	}
	/* (on a descriptor far above the ones darwin-launcher puts its memory, console and disks on, GSI_FD_*: not one of them) */
	const int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		kmsg = fcntl(fd, F_DUPFD_CLOEXEC, 200);
		close(fd);
	}
}

void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if ((size_t)n >= sizeof(line)) {
		n = (int)sizeof(line) - 1;
		line[n - 1] = '\n';
	}
	(void)fwrite(line, 1, (size_t)n, stderr);
	if (kmsg >= 0) {
		/* (one record a line, at the level of information: the kernel's log has it, a console need not) */
		struct iovec v[2] = { { .iov_base = "<6>", .iov_len = 3 }, { .iov_base = line, .iov_len = (size_t)n } };
		(void)!writev(kmsg, v, 2);
	}
}
