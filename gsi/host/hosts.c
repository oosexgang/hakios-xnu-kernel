/*
 * Darwin GSI: the hosts, processes that have the phone's devices for the kernel through Android's libraries and HALs
 * (hosts.h). The kernel talks to each over a socket; darwin-launcher starts it, and asks those that can answer at once what they have.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "hosts.h"
#include "say.h"
#include "gsi_audio.h"
#include "gsi_camera.h"
#include "gsi_gpu.h"
#include "gsi_haptic.h"

#define LAUNCHER_PAGE           16384u          /* the kernel's page */
#ifndef HOST_ANSWER_MS
#define HOST_ANSWER_MS          10000           /* the longest a host's answer is waited for (a HAL that starts) */
#endif

static void __attribute__((noreturn))
die(const char *what)
{
	say("darwin-launcher: %s: %s\n", what, strerror(errno));
	exit(1);
}

/*
 * A host started: file run with argv and, where it is not NULL, envp. It has nothing of darwin-launcher's but stdin, stdout, stderr,
 * its end of their socket on fd 3, where every host looks for it, and mem (-1: none) on fd 4. *ours is darwin-launcher's end, out of
 * the way of the descriptors the kernel is given by number; room, where it is not 0, what either end may have on its way.
 * Its pid, or -1 and why is said: there is no WHAT then.
 */
_Static_assert(GSI_HAPTIC_HAPTICD_FD == 3 && GSI_AUDIO_AUDIOD_FD == 3 && GSI_CAMERA_CAMERAD_FD == 3 && GSI_CAMERA_MEM_FD == 4, "the hosts' ends");
static pid_t
host_start(const char *what, const char *file, char *const argv[], char *const envp[], int mem, int room, int *ours)
{
	extern char **environ;
	int sv[2];

	if (access(file, X_OK) != 0) {
		say("darwin-launcher: no %s: %s: %s\n", what, file, strerror(errno));
		return -1;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
		say("darwin-launcher: no %s: socketpair: %s\n", what, strerror(errno));
		return -1;
	}
	if (room != 0) {
		(void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
		(void)setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof(room));
	}
	*ours = fcntl(sv[0], F_DUPFD_CLOEXEC, 200);
	close(sv[0]);
	const pid_t pid = *ours < 0 ? -1 : fork();
	if (pid < 0) {
		say("darwin-launcher: no %s: fork: %s\n", what, strerror(errno));
		if (*ours >= 0) {
			close(*ours);
		}
		close(sv[1]);
		return -1;
	}
	if (pid == 0) {
		const int hi = fcntl(sv[1], F_DUPFD, 400), hi_mem = mem >= 0 ? fcntl(mem, F_DUPFD, 401) : -1;
		sigset_t none;

		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		for (int fd = 3; fd < 400; fd++) {
			close(fd);
		}
		if (hi < 0 || dup2(hi, 3) != 3 || (mem >= 0 && (hi_mem < 0 || dup2(hi_mem, 4) != 4))) {
			_exit(127);
		}
		close(hi);
		if (hi_mem >= 0) {
			close(hi_mem);
		}
		/* (its own process group: a kill of darwin-launcher's leaves it, and it puts its device right once it sees darwin-launcher's end gone) */
		setpgid(0, 0);
		execve(file, argv, envp != NULL ? envp : environ);
		_exit(127);
	}
	close(sv[1]);
	return pid;
}

/* a host whose answer is waited for before the kernel starts: darwin-launcher's end of the socket until then, and its process */
struct waited {
	int fd;
	pid_t pid;
};

/* its first message, of n bytes: its magic number and op, which are to be these, then the rest; false: it is ended */
static bool
host_answer(const struct waited *host, const char *what, const char *name, void *message, size_t n, uint32_t magic,
    uint32_t op)
{
	uint32_t says[2];
	struct pollfd pfd = { .fd = host->fd, .events = POLLIN };

	if (poll(&pfd, 1, HOST_ANSWER_MS) == 1 && recv(host->fd, message, n, 0) == (ssize_t)n) {
		memcpy(says, message, sizeof(says));
		if (says[0] == magic && says[1] == op) {
			return true;
		}
	}
	say("darwin-launcher: no %s: %s did not answer\n", what, name);
	kill(host->pid, SIGKILL);
	return false;
}

/* darwin-launcher's end the kernel's: on the descriptor its device tree says */
static void
host_given(int fd, int kernel_fd)
{
	if (dup3(fd, kernel_fd, O_CLOEXEC) != kernel_fd) {
		die("a host's socket (dup3)");
	}
}

/* --- the GPU's host (gsi/gpud; osfmk/gsi/gsi_gpu.h) ------------------------------------------------------ */

/*
 * darwin-gpud started with the machine's memory and its ends of the channels (and the display's memory, which it gives
 * the GPU, where there is any: GSI_FD_SCANOUT): what it answers, its region's memfd, becomes GSI_FD_GPU. No GPU (and
 * the machine as without one) where it is not there, or it makes no device.
 */
void
gpu_start(struct machine *machine, const char *gpud, uint32_t width, uint32_t height, int scanout, int sfshow)
{
	int setup[2], ch[GSI_GPU_CHANNELS][2];

	if (access(gpud, X_OK) != 0) {
		say("darwin-launcher: no GPU: %s: %s\n", gpud, strerror(errno));
		return;
	}
	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, setup) != 0) {
		say("darwin-launcher: no GPU: socketpair: %s\n", strerror(errno));
		return;
	}
	/* (the launcher's end out of the way of GSI_FD_GPU and the others the kernel is given by number) */
	const int hi_setup = fcntl(setup[0], F_DUPFD_CLOEXEC, 200);
	close(setup[0]);
	setup[0] = hi_setup;
	for (int i = 0; i < GSI_GPU_CHANNELS; i++) {
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ch[i]) != 0) {
			die("the GPU's channels");
		}
		/* (the kernel's ends where the device tree says) */
		if (dup3(ch[i][0], GPU_CHANNEL_FD + i, O_CLOEXEC) != GPU_CHANNEL_FD + i) {
			die("the GPU's channels (dup3)");
		}
		close(ch[i][0]);
	}
	char a_ram[24], a_phys[24], a_bytes[24], a_ch[16], a_w[16], a_h[16], a_scan[16];
	snprintf(a_ram, sizeof(a_ram), "%d", GSI_FD_RAM);
	snprintf(a_phys, sizeof(a_phys), "0x%llx", (unsigned long long)GSI_PHYS_BASE);
	snprintf(a_bytes, sizeof(a_bytes), "0x%llx", (unsigned long long)machine->ram_size);
	snprintf(a_ch, sizeof(a_ch), "%d", GSI_GPU_CHANNELS);
	snprintf(a_w, sizeof(a_w), "%u", width);
	snprintf(a_h, sizeof(a_h), "%u", height);
	snprintf(a_scan, sizeof(a_scan), "%d", GSI_FD_SCANOUT);
	const pid_t pid = fork();
	if (pid < 0) {
		say("darwin-launcher: no GPU: fork: %s\n", strerror(errno));
		return;
	}
	if (pid == 0) {
		/* (out of the way first, then where gpud has them: none lands on another's place) */
		int hi_setup = fcntl(setup[1], F_DUPFD, 400);
		int hi[GSI_GPU_CHANNELS];
		for (int i = 0; i < GSI_GPU_CHANNELS; i++) {
			hi[i] = fcntl(ch[i][1], F_DUPFD, 400);
		}
		/* (and the socket to darwin-sfshow, the layer on SurfaceFlinger, for OpenGL ES's buffers: gsi_gles.h) */
		const int hi_sf = sfshow >= 0 ? fcntl(sfshow, F_DUPFD, 400) : -1;
		if (hi_setup < 0 || dup2(hi_setup, GSI_GPU_GPUD_SETUP_FD) != GSI_GPU_GPUD_SETUP_FD) {
			_exit(127);
		}
		if (hi_sf >= 0 && dup2(hi_sf, GSI_GPU_GPUD_SFSHOW_FD) != GSI_GPU_GPUD_SFSHOW_FD) {
			_exit(127);
		}
		for (int i = 0; i < GSI_GPU_CHANNELS; i++) {
			if (hi[i] < 0 || dup2(hi[i], GSI_GPU_GPUD_CHANNEL_FD + i) != GSI_GPU_GPUD_CHANNEL_FD + i) {
				_exit(127);
			}
		}
		/* (its own process group: Android's kill of darwin-launcher's leaves it, which then sees the setup socket end) */
		setpgid(0, 0);
		execl(gpud, "darwin-gpud", a_ram, a_phys, a_bytes, a_ch, a_w, a_h, scanout ? a_scan : (char *)NULL, (char *)NULL);
		_exit(127);
	}
	close(setup[1]);
	for (int i = 0; i < GSI_GPU_CHANNELS; i++) {
		close(ch[i][1]);
	}
	/* its answer: the device made (a Vulkan driver's start takes a second or two), or not */
	struct pollfd pfd = { .fd = setup[0], .events = POLLIN };
	struct gsi_gpu_msg m;
	int rfd = -1;
	union {
		struct cmsghdr h;
		char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct iovec iov = { .iov_base = &m, .iov_len = sizeof(m) };
	struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cm.buf, .msg_controllen = sizeof(cm.buf) };
	if (poll(&pfd, 1, 30000) != 1 || recvmsg(setup[0], &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof(m) ||
	    m.magic != GSI_GPU_MAGIC) {
		say("darwin-launcher: no GPU: darwin-gpud did not answer\n");
		goto none;
	}
	struct cmsghdr *h = CMSG_FIRSTHDR(&mh);
	if (h != NULL && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
		memcpy(&rfd, CMSG_DATA(h), sizeof(int));
	}
	if (m.op != GSI_GPU_HELLO || rfd < 0 || m.a[0] == 0 || m.a[0] > GSI_GPU_REGION_MAX || m.a[0] % LAUNCHER_PAGE != 0 ||
	    m.a[2] > GSI_GPU_KIND_LAST) {
		say("darwin-launcher: no GPU: darwin-gpud made no device (its log says why)\n");
		goto none;
	}
	/* (every process's: the stub maps the region's pages from it) */
	if (rfd == GSI_FD_GPU) {
		(void)fcntl(rfd, F_SETFD, 0);
	} else {
		if (dup3(rfd, GSI_FD_GPU, 0) != GSI_FD_GPU) {
			die("the GPU's region (dup3)");
		}
		close(rfd);
	}
	machine->gpu_region_size = m.a[0];
	machine->gpu_kind = (uint32_t)m.a[2];
	/* (the setup socket stays open, the launcher's, until it ends: gpud then sees its end, and ends too) */
	say("darwin-launcher: GPU: darwin-gpud %d, %s, region %llu KB at 0x%llx, wire %llu, %d channels\n", pid,
	    machine->gpu_kind == GSI_GPU_KIND_KGSL ? "the phone's Adreno through kgsl" :
	    machine->gpu_kind == GSI_GPU_KIND_GLES ? "the phone's OpenGL ES" :
	    machine->gpu_kind == GSI_GPU_KIND_KBASE ? "the phone's Mali through kbase" :
	    machine->gpu_kind == GSI_GPU_KIND_VULKAN ? "the phone's Vulkan driver" : "reims-vgpu's device",
	    (unsigned long long)(machine->gpu_region_size >> 10), (unsigned long long)GSI_GPU_REGION_PHYS, (unsigned long long)m.a[1],
	    GSI_GPU_CHANNELS);
	return;
none:
	if (rfd >= 0) {
		close(rfd);
	}
	close(setup[0]);
	kill(pid, SIGKILL);
	for (int i = 0; i < GSI_GPU_CHANNELS; i++) {
		close(GPU_CHANNEL_FD + i);
	}
}

/* --- the vibration motor's host (gsi/daemons/hapticd; osfmk/gsi/gsi_haptic.h) ------------------------------------------ */

static struct waited haptic = { -1, 0 };

void
haptic_start(const char *hapticd)
{
	char *const argv[] = { "darwin-hapticd", NULL };

	haptic.pid = host_start("vibration", hapticd, argv, NULL, -1, 0, &haptic.fd);
}

void
haptic_answer(struct machine *machine)
{
	static const char *const by[] = GSI_HAPTIC_BY_NAMES;
	struct gsi_haptic_msg m;

	if (haptic.pid <= 0) {
		return;
	}
	if (!host_answer(&haptic, "vibration", "darwin-hapticd", &m, sizeof(m), GSI_HAPTIC_MAGIC, GSI_HAPTIC_HELLO)) {
		;
	} else if (m.a[0] == GSI_HAPTIC_BY_NONE || m.a[0] > GSI_HAPTIC_BY_TIMED) {
		say("darwin-launcher: no vibration: darwin-hapticd found no motor (its log says why)\n");
	} else {
		host_given(haptic.fd, HAPTIC_FD);
		machine->haptic_by = (int)m.a[0];
		say("darwin-launcher: vibration: darwin-hapticd %d, by %s%s%s\n", haptic.pid, by[machine->haptic_by],
		    (m.a[1] & GSI_HAPTIC_CAN_EFFECTS) ? ", taps its own effects" : "",
		    (m.a[1] & GSI_HAPTIC_CAN_STRENGTH) ? ", strength following Darwin's" : "");
	}
	close(haptic.fd);
	haptic.pid = 0;
}

/* --- the sound's host (gsi/daemons/audiod; osfmk/gsi/gsi_audio.h) ------------------------------------------------------ */

static struct waited audio = { -1, 0 };

void
audio_start(const char *audiod)
{
	char *const argv[] = { "darwin-audiod", NULL };

	audio.pid = host_start("sound", audiod, argv, NULL, -1, 256 * 1024, &audio.fd);  /* (a second of sound) */
}

void
audio_answer(struct machine *machine)
{
	struct gsi_audio_msg m;

	if (audio.pid <= 0) {
		return;
	}
	if (!host_answer(&audio, "sound", "darwin-audiod", &m, sizeof(m), GSI_AUDIO_MAGIC, GSI_AUDIO_HELLO)) {
		;
	} else if ((m.a[0] & (GSI_AUDIO_CAN_PLAY | GSI_AUDIO_CAN_LISTEN)) == 0) {
		say("darwin-launcher: no sound: darwin-audiod can do nothing (its log says why)\n");
	} else {
		host_given(audio.fd, AUDIO_FD);
		machine->audio_can = m.a[0] & (GSI_AUDIO_CAN_PLAY | GSI_AUDIO_CAN_LISTEN);
		say("darwin-launcher: sound: darwin-audiod %d%s%s, through Android's AAudio\n", audio.pid,
		    (machine->audio_can & GSI_AUDIO_CAN_PLAY) ? ", plays" : "", (machine->audio_can & GSI_AUDIO_CAN_LISTEN) ? ", listens" : "");
	}
	close(audio.fd);
	audio.pid = 0;
}

/* --- the cameras' host (gsi/daemons/camerad; osfmk/gsi/gsi_camera.h) ---------------------------------------------------- */

static struct waited camera = { -1, 0 };
static int camera_mem = -1;             /* (the pictures' memfd, which the kernel maps too) */

void
camera_start(const char *camerad)
{
	char *const argv[] = { "darwin-camerad", NULL };

	/* (out of the way of GSI_FD_GPU and the rest, which are placed by number before camera_answer() takes this: at a low
	 * number it was the GPU's region's place, taken over by it, and then closed as this) */
	const int made = (int)syscall(SYS_memfd_create, "darwin-camera", 1u /* MFD_CLOEXEC */);
	camera_mem = made >= 0 ? fcntl(made, F_DUPFD_CLOEXEC, 200) : -1;
	if (made >= 0) {
		close(made);
	}
	if (camera_mem < 0 || ftruncate(camera_mem, (off_t)GSI_CAMERA_MEM_BYTES) != 0) {
		say("darwin-launcher: no cameras: the pictures' memfd: %s\n", strerror(errno));
	} else {
		camera.pid = host_start("cameras", camerad, argv, NULL, camera_mem, 0, &camera.fd);
	}
	if (camera.pid <= 0 && camera_mem >= 0) {
		close(camera_mem);
		camera_mem = -1;
	}
}

void
camera_answer(struct machine *machine)
{
	struct gsi_camera_msg m;

	if (camera.pid <= 0) {
		return;
	}
	if (host_answer(&camera, "cameras", "darwin-camerad", &m, sizeof(m), GSI_CAMERA_MAGIC, GSI_CAMERA_HELLO)) {
		/* (which cameras there are it tells the kernel itself) */
		host_given(camera.fd, CAMERA_FD);
		host_given(camera_mem, CAMERA_MEM_FD);
		machine->camera_given = true;
		say("darwin-launcher: cameras: darwin-camerad %d, through Android's camera NDK\n", camera.pid);
	}
	close(camera.fd);
	close(camera_mem);
	camera_mem = -1;
	camera.pid = 0;
}

/* --- the Wi-Fi's host (gsi/daemons/wifid; osfmk/gsi/gsi_wifi.h) --------------------------------------------------------- */

void
wifi_start(struct machine *machine, const char *wifid)
{
	char *const argv[] = { "darwin-wifid", NULL };
	int fd;
	const pid_t pid = host_start("Wi-Fi", wifid, argv, NULL, -1, 0, &fd);

	if (pid > 0) {
		host_given(fd, WIFI_FD);
		close(fd);
		machine->wifi_given = true;
		say("darwin-launcher: Wi-Fi: darwin-wifid %d brings the radio up\n", pid);
	}
}

/* --- the cellular modem's host (rust/crates/darwin-modemd; osfmk/gsi/gsi_modem.h) --------------------------------------- */

void
modem_start(struct machine *machine, const char *modemd)
{
	char *const argv[] = { "darwin-modemd", NULL };
	int fd;
	const pid_t pid = host_start("modem", modemd, argv, NULL, -1, 0, &fd);

	if (pid > 0) {
		host_given(fd, MODEM_FD);
		close(fd);
		machine->modem_given = true;
		say("darwin-launcher: modem: darwin-modemd %d bridges cellular state\n", pid);
	}
}

/* --- the hosts in Java (gsi/daemons/gnssd, sensord, btd) --------------------------------------------------------------- */

#define APP_PROCESS     "/system/bin/app_process"

bool
java_start(const char *what, const char *dex, const char *class_name, int kernel_fd)
{
	extern char **environ;
	char *const argv[] = { "app_process", "/system/bin", (char *)class_name, NULL };
	size_t nenv = 0, k = 0;
	pid_t pid = -1;
	int fd;

	if (access(dex, R_OK) != 0) {
		say("darwin-launcher: no %s: %s: %s\n", what, dex, strerror(errno));
		return false;
	}
	while (environ[nenv] != NULL) {
		nenv++;
	}
	char **envp = calloc(nenv + 2, sizeof(*envp));
	char *cp = malloc(strlen(dex) + 16);
	if (envp != NULL && cp != NULL) {
		snprintf(cp, strlen(dex) + 16, "CLASSPATH=%s", dex);
		for (size_t i = 0; i < nenv; i++) {
			if (strncmp(environ[i], "CLASSPATH=", 10) != 0) {
				envp[k++] = environ[i];
			}
		}
		envp[k] = cp;
		pid = host_start(what, APP_PROCESS, argv, envp, -1, 0, &fd);
	}
	free(envp);
	free(cp);
	if (pid <= 0) {
		return false;
	}
	host_given(fd, kernel_fd);
	close(fd);
	say("darwin-launcher: %s: %s %d\n", what, class_name, pid);
	return true;
}
