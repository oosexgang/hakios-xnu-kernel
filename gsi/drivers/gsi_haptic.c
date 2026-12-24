/*
 * Darwin GSI: the vibration motor of the phone the kernel runs on, which Android drives (osfmk/gsi/gsi_haptic.h).
 *
 * Darwin's haptics -- the system's feedbacks and vibrations, UIKit's, CoreHaptics' patterns -- are waveforms of one
 * channel that its audio plug-in writes to /dev/darwin-haptic (userland/components/audio/audio_plugin.c, actuator_write()),
 * as on a phone of its own (bsd/dev/board/haptic.c). Here the node is this driver's: what each write holds is said to
 * darwin-hapticd, the motor's host of the launcher's (gsi/daemons/hapticd), in one message on the socket the device
 * tree's /gsi-haptic gives -- how loud and how long (GSI_HAPTIC_SOUND), or silence after sound (GSI_HAPTIC_QUIET) --
 * and it makes the taps and vibrations, and plays them, on Android's side. The write never waits: a message
 * darwin-hapticd has no room for is lost (and counted), and once it is gone nothing more is said.
 *
 * Without /gsi-haptic (the launcher started no darwin-hapticd, or it found no motor) there is no /dev/darwin-haptic
 * and no AHSFirmwareReadyNotifier: Darwin's haptic server does not start, as on a phone with no motor.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "../../../osfmk/gsi/gsi_haptic.h"

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern void DarwinHapticsReady(void);           /* iokit/Kernel/BoardHaptics.cpp */
void darwin_gsi_haptic_init(void);

/* Linux's */
#define LNX_sendto              206
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

static int32_t gsi_haptic_fd = -1;
/* (the audio server's I/O thread's: the plug-in writes from it alone) */
static bool gsi_haptic_sound, gsi_haptic_gone;
static uint64_t gsi_haptic_sent, gsi_haptic_lost;

static void
gsi_haptic_say(uint32_t op, uint32_t peak, uint32_t frames, uint32_t first)
{
	struct gsi_haptic_msg m = { .magic = GSI_HAPTIC_MAGIC, .op = op, .a = { peak, frames, first, 0 } };
	long r;

	if (gsi_haptic_gone) {
		return;
	}
	do {
		r = gsi_linux_syscall(LNX_sendto, gsi_haptic_fd, (long)&m, (long)sizeof(m), LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	if (r == (long)sizeof(m)) {
		gsi_haptic_sent++;
	} else if (r == -LNX_EAGAIN) {
		gsi_haptic_lost++;
	} else {
		gsi_haptic_gone = true;
		printf("gsi-haptic: darwin-hapticd is gone (%ld) after %llu messages (%llu lost): nothing more is felt\n", r,
		    gsi_haptic_sent, gsi_haptic_lost);
	}
}

/* From the audio server's I/O thread: never waits. */
static int
gsi_haptic_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t samples[256];
	uint32_t peak = 0, frames = 0, first = 0;
	bool loud = false;
	int error = 0;

	while (uio_resid(uio) >= 2) {
		user_ssize_t bytes = uio_resid(uio);

		if (bytes > (user_ssize_t)sizeof(samples)) {
			bytes = sizeof(samples);
		}
		bytes &= ~(user_ssize_t)1;
		if ((error = uiomove((caddr_t)samples, (int)bytes, uio)) != 0) {
			break;
		}
		for (unsigned i = 0; i < bytes / 2; i++) {
			uint32_t v = samples[i] < 0 ? (uint32_t)-(int32_t)samples[i] : (uint32_t)samples[i];

			peak = v > peak ? v : peak;
			if (v > GSI_HAPTIC_SILENT_BELOW && !loud) {
				loud = true;
				first = frames + i;
			}
		}
		frames += (uint32_t)(bytes / 2);
	}
	if (loud) {
		gsi_haptic_say(GSI_HAPTIC_SOUND, peak, frames, first);
		gsi_haptic_sound = true;
	} else if (gsi_haptic_sound) {
		gsi_haptic_say(GSI_HAPTIC_QUIET, 0, frames, 0);
		gsi_haptic_sound = false;
	}
	return error;
}

static int
gsi_haptic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw gsi_haptic_cdevsw = {
	.d_open = gsi_haptic_open, .d_close = gsi_haptic_open, .d_read = eno_rdwrt, .d_write = gsi_haptic_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
darwin_gsi_haptic_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;
	const char *by = "?";
	int major;

	if (SecureDTLookupEntry(NULL, "/gsi-haptic", &node) != kSuccess) {
		printf("gsi-haptic: the launcher gave no motor (no darwin-hapticd, or it found none): no vibration\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		printf("gsi-haptic: /gsi-haptic has no fd: no vibration\n");
		return;
	}
	gsi_haptic_fd = *(const int32_t *)value;
	if (SecureDTGetProperty(node, "by", &value, &size) == kSuccess && size > 1) {
		by = (const char *)value;
	}
	major = cdevsw_add(-1, &gsi_haptic_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-haptic") == NULL) {
		printf("gsi-haptic: /dev/darwin-haptic cannot be made: no vibration\n");
		return;
	}
	printf("gsi-haptic: the phone's motor, by %s (darwin-hapticd, descriptor %d): what Darwin plays on its actuator "
	    "is felt\n", by, gsi_haptic_fd);
	DarwinHapticsReady();           /* the service Darwin's haptic server waits for */
}
