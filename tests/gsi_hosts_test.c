/*
 * The processes darwin-launcher starts for the phone's devices (gsi/host/hosts.c), compiled as it is. The test is every host too: run
 * under a host's name it looks at what it was given, and then answers, answers nonsense, says nothing or ends, as asked.
 *
 *   gsi_hosts_test                 the test
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hosts.h"
#include "say.h"
#include "gsi_audio.h"
#include "gsi_camera.h"
#include "gsi_gpu.h"
#include "gsi_haptic.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static char said[512], self[1024];

void
say(const char *format, ...)
{
	va_list ap;

	va_start(ap, format);
	vsnprintf(said, sizeof(said), format, ap);
	va_end(ap);
}

/* ---- Linux's, where the build machine has them otherwise ---- */

#if !defined(__linux__)
#undef SOCK_SEQPACKET
#define SOCK_SEQPACKET          SOCK_DGRAM              /* (whole messages, which is what matters here) */
#define SOCK_CLOEXEC            0
#define MSG_CMSG_CLOEXEC        0
static int
dup3(int fd, int want, int flags)
{
	const int r = dup2(fd, want);

	(void)fcntl(want, F_SETFD, flags & O_CLOEXEC ? FD_CLOEXEC : 0);
	return r;
}
#endif
static long
memory_file(void)
{
	char path[] = "/tmp/gsi_hosts_test.XXXXXX";
	const int fd = mkstemp(path);

	unlink(path);
	return fd;
}
#undef SYS_memfd_create
#define syscall(number, name, flags)    memory_file()
#define access(path, how)               access(strcmp(path, "/system/bin/app_process") == 0 ? self : (path), how)
#define execve(path, argv, envp)        execve(strcmp(path, "/system/bin/app_process") == 0 ? self : (path), argv, envp)
#define HOST_ANSWER_MS                  400
#include "../gsi/host/hosts.c"
#undef access

/* ---- a host ---- */

#define GIVEN_WRONG     'w'
#define GIVEN_RIGHT     'r'

/* what the host says of itself, on its socket, after its hello: whether it was given what it is to have and no more */
static char
given(const char *name)
{
	const int last = strcmp(name, "darwin-camerad") == 0 ? 4 : 3;
	struct stat st;

	for (int fd = 3; fd < 512; fd++) {
		if ((fcntl(fd, F_GETFD) >= 0) != (fd <= last)) {
			return GIVEN_WRONG;
		}
	}
	if (last == 4 && (fstat(4, &st) != 0 || (uint64_t)st.st_size != GSI_CAMERA_MEM_BYTES)) {
		return GIVEN_WRONG;
	}
	return getpgrp() == getpid() ? GIVEN_RIGHT : GIVEN_WRONG;
}

static int
host(const char *name, char **argv)
{
	const char *const how = getenv("HOW") != NULL ? getenv("HOW") : "answers";
	const char it = given(name);

	if (strcmp(how, "ends") == 0) {
		return 1;
	}
	if (strcmp(how, "silent") == 0) {
		sleep(20);
		return 1;
	}
	if (strcmp(how, "nonsense") == 0) {
		send(3, "nonsense, and as long as a message is, or longer: it is not one", 32, 0);
	} else if (strcmp(name, "darwin-hapticd") == 0) {
		const struct gsi_haptic_msg m = { .magic = GSI_HAPTIC_MAGIC, .op = GSI_HAPTIC_HELLO, .a = { strcmp(how, "nothing") ? GSI_HAPTIC_BY_FF : 0 } };
		send(3, &m, sizeof(m), 0);
	} else if (strcmp(name, "darwin-audiod") == 0) {
		const struct gsi_audio_msg m = { .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_HELLO, .a = { strcmp(how, "nothing") ? 0xff : 0 } };
		send(3, &m, sizeof(m), 0);
	} else if (strcmp(name, "darwin-camerad") == 0) {
		const struct gsi_camera_msg m = { .magic = GSI_CAMERA_MAGIC, .op = GSI_CAMERA_HELLO };
		send(3, &m, sizeof(m), 0);
	} else if (strcmp(name, "app_process") == 0) {
		char is[160];
		extern char **environ;
		int classpaths = 0;

		for (char **e = environ; *e != NULL; e++) {
			classpaths += strncmp(*e, "CLASSPATH=", 10) == 0;
		}
		snprintf(is, sizeof(is), "%s %s %d %s", argv[1], argv[2], classpaths,
		    strrchr(getenv("CLASSPATH"), '/') != NULL ? strrchr(getenv("CLASSPATH"), '/') : "?");
		send(3, is, strlen(is) + 1, 0);
	}
	send(3, &it, 1, 0);
	return 0;
}

/* darwin-gpud: the region's memfd with its hello, and a word on its last channel */
static int
gpud(char **argv)
{
	const char *const how = getenv("HOW") != NULL ? getenv("HOW") : "answers";
	struct gsi_gpu_msg m = { .magic = GSI_GPU_MAGIC, .op = GSI_GPU_HELLO, .a = { strcmp(how, "nothing") ? 1 << 20 : 0, 1, GSI_GPU_KIND_KGSL } };
	struct iovec iov = { &m, sizeof(m) };
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } cm = { .h = { 0 } };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cm.buf, .msg_controllen = sizeof(cm.buf) };
	const int region = (int)memory_file();

	if (strcmp(how, "ends") == 0 || strtoull(argv[3], NULL, 0) != 64 << 20) {
		return 1;
	}
	(void)!write(region, "region", 6);
	cm.h.cmsg_level = SOL_SOCKET;
	cm.h.cmsg_type = SCM_RIGHTS;
	cm.h.cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(&cm.h), &region, sizeof(int));
	send(GSI_GPU_GPUD_CHANNEL_FD + GSI_GPU_CHANNELS - 1, "last", 4, 0);
	sendmsg(GSI_GPU_GPUD_SETUP_FD, &mh, 0);
	return 0;
}

/* ---- darwin-launcher ---- */

static ssize_t
hears(int fd, char *what, size_t n)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	memset(what, 0, n);
	return poll(&pfd, 1, 3000) == 1 ? recv(fd, what, n - 1, 0) : -1;
}

static int
open_now(void)
{
	int n = 0;

	for (int fd = 0; fd < 512; fd++) {
		n += fcntl(fd, F_GETFD) >= 0;
	}
	return n;
}

int
main(int argc, char **argv)
{
	static const char *const bad[] = { "ends", "silent", "nonsense", "nothing" };
	char text[256];
	const char *const name = strrchr(argv[0], '/') != NULL ? strrchr(argv[0], '/') + 1 : argv[0];

	if (strcmp(name, "darwin-gpud") == 0) {
		return argc > 6 ? gpud(argv) : 1;
	}
	if (strncmp(name, "darwin-", 7) == 0 || strcmp(name, "app_process") == 0) {
		return host(name, argv);
	}
	if (realpath(argv[0], self) == NULL) {
		perror(argv[0]);
		return 2;
	}
	/* (nothing of the runner's in the way of the numbers: they are what is looked at) */
	for (int fd = 3; fd < 512; fd++) {
		close(fd);
	}
	/* (one that a program started would have, as the machine's memory is: none of the hosts') */
	(void)fcntl(0, F_DUPFD, 300);
	signal(SIGPIPE, SIG_IGN);
	setenv("CLASSPATH", "/another.dex", 1);
	const int before = open_now();

	/* none of them there */
	struct machine m = { .ram_size = 64 << 20 };
	haptic_start("/none/darwin-hapticd");
	audio_start("/none/darwin-audiod");
	camera_start("/none/darwin-camerad");
	wifi_start(&m, "/none/darwin-wifid");
	CHECK(strstr(said, "no Wi-Fi: /none/darwin-wifid") != NULL, "%s", said);
	modem_start(&m, "/none/darwin-modemd");
	CHECK(strstr(said, "no modem: /none/darwin-modemd") != NULL, "%s", said);
	CHECK(!java_start("sensors", "/none/darwin-sensord.dex", "darwin.Sensord", SENSORS_FD), "a host that is not there");
	gpu_start(&m, "/none/darwin-gpud", 1080, 2400, 0, -1);
	haptic_answer(&m);
	audio_answer(&m);
	camera_answer(&m);
	CHECK(!m.haptic_by && !m.audio_can && !m.camera_given && !m.wifi_given && !m.modem_given && !m.gpu_region_size, "devices of none");
	CHECK(open_now() == before, "%d descriptors more", open_now() - before);

	/* all of them, started together and asked after, as darwin-launcher does */
	haptic_start(self);
	audio_start(self);
	camera_start(self);
	wifi_start(&m, self);
	modem_start(&m, self);
	m.sensors_given = java_start("sensors", self, "darwin.Sensord", SENSORS_FD);
	haptic_answer(&m);
	audio_answer(&m);
	camera_answer(&m);
	CHECK(m.haptic_by == GSI_HAPTIC_BY_FF && hears(HAPTIC_FD, text, sizeof(text)) == 1 && text[0] == GIVEN_RIGHT, "%s", said);
	CHECK(m.audio_can == (GSI_AUDIO_CAN_PLAY | GSI_AUDIO_CAN_LISTEN) && hears(AUDIO_FD, text, sizeof(text)) == 1 && text[0] == GIVEN_RIGHT,
	    "the sound's: %#x", m.audio_can);
	CHECK(m.camera_given && hears(CAMERA_FD, text, sizeof(text)) == 1 && text[0] == GIVEN_RIGHT, "the cameras'");
	CHECK(lseek(CAMERA_MEM_FD, 0, SEEK_END) == (off_t)GSI_CAMERA_MEM_BYTES, "the pictures' memory");
	CHECK(m.wifi_given && hears(WIFI_FD, text, sizeof(text)) == 1 && text[0] == GIVEN_RIGHT, "the Wi-Fi's");
	CHECK(m.modem_given && hears(MODEM_FD, text, sizeof(text)) == 1 && text[0] == GIVEN_RIGHT, "the modem's");
	CHECK(m.sensors_given && hears(SENSORS_FD, text, sizeof(text)) > 1 &&
	    strcmp(text, "/system/bin darwin.Sensord 1 /gsi_hosts_test") == 0, "app_process: %s", text);
	CHECK(open_now() == before + 7, "%d descriptors more, of 7", open_now() - before);
	for (int fd = 100; fd < 200; fd++) {
		CHECK(fcntl(fd, F_GETFD) != 0, "%d is every program's darwin-launcher starts", fd);
		close(fd);
	}

	/* and each way one can fail: no device, no descriptor and no process is left of it */
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		struct machine none = { .ram_size = 64 << 20 };

		setenv("HOW", bad[i], 1);
		haptic_start(self);
		audio_start(self);
		haptic_answer(&none);
		audio_answer(&none);
		CHECK(!none.haptic_by && !none.audio_can, "%s: a device", bad[i]);
		if (strcmp(bad[i], "nothing") != 0) {
			camera_start(self);
			camera_answer(&none);
			CHECK(!none.camera_given && strstr(said, "did not answer") != NULL, "%s: %s", bad[i], said);
		}
		CHECK(open_now() == before, "%s: %d descriptors more", bad[i], open_now() - before);
	}
	while (waitpid(-1, NULL, 0) > 0) {
	}

	setenv("HOW", "answers", 1);
	gpu_start(&m, self, 1080, 2400, 0, -1);
	CHECK(m.gpu_region_size == 1 << 20 && m.gpu_kind == GSI_GPU_KIND_KGSL, "the GPU: %s", said);
	CHECK(pread(GSI_FD_GPU, text, 6, 0) == 6 && memcmp(text, "region", 6) == 0, "its region on its descriptor");
	CHECK(hears(GPU_CHANNEL_FD + GSI_GPU_CHANNELS - 1, text, sizeof(text)) == 4, "its last channel");
	fprintf(stderr, "gsi_hosts_test: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
