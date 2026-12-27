/*
 * Darwin GSI: the sensors of the phone the kernel runs on, which Android drives (osfmk/gsi/gsi_sensors.h).
 *
 * What darwin-sensord reads, taken by a thread call (the socket read without waiting: no thread of its own held in
 * Linux) every FAST_MS while a sensor that streams at a rate is on -- the accelerometer, the gyroscope, the
 * magnetometer: every sample keeps its own time in the ring Darwin reads -- and every SLOW_MS otherwise, and handed to
 * the sensor hub's driver as its samples would be (bsd/dev/board/ssc.c's darwin_motion_input(): kern.darwin.motion,
 * the ring, the light to the automatic brightness). Darwin's wish (kern.darwin.sensors_wanted) is passed on when it
 * changes.
 *
 * The flashlight is darwin-sensord's too (the camera server's torch): where it says it has one, /dev/darwin-torch is
 * made as bsd/dev/board/torch.c makes it on a phone of its own -- a write of a level, 0 to 1000, 0 off; a read the
 * level -- for libdarwin-capture's FigFlashlight in cameracaptured, and each level is passed on (GSI_SENSOR_TORCH).
 *
 * Without /gsi-sensors (no darwin-sensord) nothing: there are no sensors, as on a phone without them.
 */
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <string.h>
#include <miscfs/devfs/devfs.h>
#include <sys/board/motion.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "../../../osfmk/gsi/gsi_sensors.h"

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern bool darwin_backlight_lit(void);
void darwin_gsi_sensors_init(void);

/* Linux's */
#define LNX_sendto              206
#define LNX_recvfrom            207
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

#define FAST_MS                 10
#define SLOW_MS                 250
#define RATE_SENSORS            (1u << DARWIN_MOTION_ACCEL | 1u << DARWIN_MOTION_GYRO | 1u << DARWIN_MOTION_MAG)

static const char *const names[DARWIN_MOTION_SENSORS] = {
	"accelerometer", "gyroscope", "magnetometer", "light", "proximity", "steps", "pick-up",
};

static int32_t gsi_sensor_fd = -1;
static bool gsi_sensor_gone;
static thread_call_t gsi_sensor_call;
static uint32_t gsi_sensor_wanted_sent = ~0u, gsi_sensor_streams;
static volatile uint32_t gsi_sensor_torch_level, gsi_sensor_torch_told; /* as Darwin set it, and as darwin-sensord has it */
static bool gsi_sensor_torch_made;

/* whether it was sent: a socket darwin-sensord has not emptied has no room, and it is said again at the next look */
static bool
gsi_sensor_send(uint32_t op, uint32_t a0)
{
	struct gsi_sensor_msg m = { .magic = GSI_SENSOR_MAGIC, .op = op, .a = { a0, 0 } };
	long r;

	do {
		r = gsi_linux_syscall(LNX_sendto, gsi_sensor_fd, (long)&m, (long)sizeof(m), LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	return r == (long)sizeof(m);
}

static void
gsi_sensor_torch_tell(void)
{
	const uint32_t level = gsi_sensor_torch_level;

	if (level != gsi_sensor_torch_told && gsi_sensor_send(GSI_SENSOR_TORCH, level)) {
		gsi_sensor_torch_told = level;
	}
}

/* /dev/darwin-torch */
static int
gsi_sensor_torch_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return gsi_sensor_gone ? ENXIO : 0;
}

static int
gsi_sensor_torch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t level;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(level)) {
		return EINVAL;
	}
	if ((error = uiomove((caddr_t)&level, sizeof(level), uio)) != 0) {
		return error;
	}
	level = level > 1000 ? 1000 : level;
	if (level != gsi_sensor_torch_level) {
		gsi_sensor_torch_level = level;
		gsi_sensor_torch_tell();
		printf("gsi-sensors: the flashlight %s (%u)\n", level != 0 ? "on" : "off", level);
	}
	return 0;
}

static int
gsi_sensor_torch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t level = gsi_sensor_torch_level;

	return uiomove((caddr_t)&level, (int)MIN(sizeof(level), (size_t)uio_resid(uio)), uio);
}

static const struct cdevsw gsi_sensor_torch_cdevsw = {
	.d_open = gsi_sensor_torch_open, .d_close = gsi_sensor_torch_open, .d_read = gsi_sensor_torch_read, .d_write = gsi_sensor_torch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
gsi_sensor_torch_make(void)
{
	int major;

	if (gsi_sensor_torch_made) {
		return;
	}
	gsi_sensor_torch_made = true;
	major = cdevsw_add(-1, &gsi_sensor_torch_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-torch") == NULL) {
		printf("gsi-sensors: /dev/darwin-torch cannot be made: no flashlight\n");
		return;
	}
	printf("gsi-sensors: the flashlight is Android's camera server's torch (/dev/darwin-torch)\n");
}

static void
gsi_sensor_look(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	struct gsi_sensor_msg m;
	uint64_t deadline;
	long r;

	while (!gsi_sensor_gone) {
		r = gsi_linux_syscall(LNX_recvfrom, gsi_sensor_fd, (long)&m, (long)sizeof(m), LNX_MSG_DONTWAIT, 0, 0);
		if (r == -LNX_EINTR) {
			continue;
		}
		if (r == -LNX_EAGAIN) {
			break;
		}
		if (r <= 0) {
			gsi_sensor_gone = true;
			printf("gsi-sensors: darwin-sensord is gone (%ld): no more samples\n", r);
			return;
		}
		if (r != (long)sizeof(m) || m.magic != GSI_SENSOR_MAGIC) {
			continue;
		}
		switch (m.op) {
		case GSI_SENSOR_HELLO: {
			static const char *const hals[] = { "no Sensors HAL", "AIDL", "HIDL 2.x", "HIDL 1.0" };

			printf("gsi-sensors: darwin-sensord: Android's Sensors HAL, %s: sensors 0x%x\n", hals[m.a[0] < 4 ? m.a[0] : 0],
			    m.a[1]);
			if ((m.a[1] & GSI_SENSOR_HAS_TORCH) != 0) {
				gsi_sensor_torch_make();
			} else if (m.a[0] == 0) {
				gsi_sensor_gone = true; /* (neither sensors nor a flashlight) */
				return;
			}
			break;
		}
		case GSI_SENSOR_FOUND:
			if (m.a[0] < DARWIN_MOTION_SENSORS) {
				printf("gsi-sensors: the %s\n", names[m.a[0]]);
				darwin_motion_found(m.a[0], m.a[1]);
			}
			break;
		case GSI_SENSOR_SAMPLE:
			darwin_motion_input(m.a[0], m.v, m.accuracy);
			break;
		case GSI_SENSOR_STREAMS:
			for (unsigned s = 0; s < DARWIN_MOTION_SENSORS; s++) {
				if (((m.a[0] ^ gsi_sensor_streams) >> s) & 1) {
					darwin_motion_streaming(s, (m.a[0] >> s) & 1);
				}
			}
			gsi_sensor_streams = m.a[0];
			break;
		default:
			break;
		}
	}
	/* (Darwin's wish, passed on when it changes; the light while the display is lit, for its brightness) */
	const uint32_t want = darwin_motion_wanted() | (darwin_backlight_lit() ? 1u << DARWIN_MOTION_LIGHT : 0);
	if (want != gsi_sensor_wanted_sent && gsi_sensor_send(GSI_SENSOR_WANT, want)) {
		gsi_sensor_wanted_sent = want;
	}
	gsi_sensor_torch_tell();
	clock_interval_to_deadline((gsi_sensor_streams & RATE_SENSORS) != 0 ? FAST_MS : SLOW_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(gsi_sensor_call, deadline);
}

void
darwin_gsi_sensors_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;
	uint64_t deadline;

	if (SecureDTLookupEntry(NULL, "/gsi-sensors", &node) != kSuccess) {
		printf("gsi-sensors: the launcher gave no sensors (no darwin-sensord)\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		return;
	}
	gsi_sensor_fd = *(const int32_t *)value;
	gsi_sensor_call = thread_call_allocate_with_priority(gsi_sensor_look, NULL, THREAD_CALL_PRIORITY_KERNEL);
	clock_interval_to_deadline(SLOW_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(gsi_sensor_call, deadline);
}
