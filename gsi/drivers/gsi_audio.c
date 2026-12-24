/*
 * Darwin GSI: the sound of the phone the kernel runs on, which Android plays and records (osfmk/gsi/gsi_audio.h).
 *
 * What Darwin plays reaches /dev/darwin-audio (bsd/dev/board/audio.c), whose sink this driver is: each write of it is
 * sent to darwin-audiod, the sound's host of the launcher's (gsi/daemons/audiod), in one message on the socket the device
 * tree's /gsi-audio gives (GSI_AUDIO_PLAY), and Darwin's volume after it whenever Darwin has changed it
 * (GSI_AUDIO_VOLUME), and darwin-audiod plays them through Android. The sink never waits: what the socket has no room
 * for is lost, and audio.c counts it.
 *
 * What Darwin listens to is /dev/darwin-mic, as on a phone of its own (bsd/dev/board/mic.c): 48 kHz mono, read without
 * waiting by the audio server's I/O thread while its input runs. Here the node is this driver's: its opening asks
 * darwin-audiod to listen (GSI_AUDIO_LISTEN), its last close to stop (GSI_AUDIO_DEAF), and what was heard comes back on
 * the same socket (GSI_AUDIO_HEARD); each read takes what has come into a ring, and from it what it asks for -- kept 40
 * ms behind what was heard, as mic.c keeps it, so that a reader that comes a little early does not run dry.
 *
 * Without /gsi-audio (the launcher started no darwin-audiod, or it can do nothing) there is no sink and no
 * /dev/darwin-mic: what Darwin plays is only counted, and its input is silence, as on a phone with no sound.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/board/audio.h>
#include <string.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>

#include "../../../osfmk/gsi/gsi_audio.h"

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
void darwin_gsi_audio_init(void);

/* Linux's */
#define LNX_sendto              206
#define LNX_recvfrom            207
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

#define VOLUME_MS               100             /* while there is sound, Darwin's volume looked at this often */
#define RING_FRAMES             16384           /* 341 ms of what was heard; a power of two */
#define RING_KEEP               1920            /* 40 ms: how far behind what was heard a reader is kept */
#define RING_MOST               4800            /* 100 ms: more than this waiting, and the oldest is skipped */

static int32_t gsi_audio_fd = -1;
static uint32_t gsi_audio_can;
static bool gsi_audio_gone;
static uint64_t gsi_audio_sent, gsi_audio_lost;

static void
gsi_audio_lost_host(long r)
{
	if (!gsi_audio_gone) {
		gsi_audio_gone = true;
		printf("gsi-audio: darwin-audiod is gone (%ld) after %llu frames sent (%llu lost): no more sound\n", r,
		    gsi_audio_sent, gsi_audio_lost);
	}
}

/* -1: lost for want of room; 0: sent; 1: darwin-audiod gone */
static int
gsi_audio_send(const void *m, size_t bytes)
{
	long r;

	if (gsi_audio_gone) {
		return 1;
	}
	do {
		r = gsi_linux_syscall(LNX_sendto, gsi_audio_fd, (long)m, (long)bytes, LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	if (r == (long)bytes) {
		return 0;
	}
	if (r == -LNX_EAGAIN) {
		return -1;
	}
	gsi_audio_lost_host(r);
	return 1;
}

/* --- what Darwin plays ------------------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(gsi_audio_lck_grp, "gsi-audio");
static LCK_MTX_DECLARE(gsi_audio_tell_lock, &gsi_audio_lck_grp);
static volatile bool gsi_audio_listening;       /* /dev/darwin-mic is open */
static volatile bool gsi_audio_told;            /* ... as darwin-audiod was last told */

/*
 * Whether darwin-audiod is to listen, said where it has changed. The socket is the one the sound goes through, and full is
 * how it is while much is played: what it had no room for is said again, by the microphone's reads and the volume's call --
 * or the microphone was silent for as long as it was open, or went on listening once it was closed.
 */
static void
gsi_audio_tell(void)
{
	lck_mtx_lock(&gsi_audio_tell_lock);
	if (gsi_audio_told != gsi_audio_listening) {
		const bool listen = gsi_audio_listening;
		struct gsi_audio_msg m = { .magic = GSI_AUDIO_MAGIC, .op = listen ? GSI_AUDIO_LISTEN : GSI_AUDIO_DEAF };

		if (gsi_audio_send(&m, sizeof(m)) == 0) {
			gsi_audio_told = listen;
		}
	}
	lck_mtx_unlock(&gsi_audio_tell_lock);
}

static thread_call_t gsi_audio_volume_call;
static volatile bool gsi_audio_volume_armed;
static uint32_t gsi_audio_volume_told;  /* the generation of Darwin's volume last sent (0: none) */

static void
gsi_audio_volume_later(void)
{
	uint64_t deadline;

	if (!gsi_audio_volume_armed && gsi_audio_volume_call != NULL) {
		gsi_audio_volume_armed = true;
		clock_interval_to_deadline(VOLUME_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(gsi_audio_volume_call, deadline);
	}
}

/* Darwin's volume, sent when it has changed (not from the sink: audio.c holds its lock there, which this takes) */
static void
gsi_audio_volume(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t below, generation;
	bool muted;

	gsi_audio_volume_armed = false;
	if (darwin_audio_volume(&below, &muted, &generation) && generation != gsi_audio_volume_told) {
		struct gsi_audio_msg m = { .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_VOLUME, .a = { below, muted ? 1 : 0, 0, 0 } };

		if (gsi_audio_send(&m, sizeof(m)) == 0) {
			gsi_audio_volume_told = generation;
		}
	}
	gsi_audio_tell();
	if (gsi_audio_told != gsi_audio_listening && !gsi_audio_gone) {
		gsi_audio_volume_later();
	}
}

/* audio.c's sink, with its lock held: never waits */
static uint32_t
gsi_audio_sink(const int16_t *frames, uint32_t count)
{
	static struct {
		struct gsi_audio_msg m;
		int16_t samples[GSI_AUDIO_PLAY_MOST * 2];
	} out;
	uint32_t taken = 0;

	while (taken < count) {
		const uint32_t n = count - taken < GSI_AUDIO_PLAY_MOST ? count - taken : GSI_AUDIO_PLAY_MOST;
		int r;

		out.m = (struct gsi_audio_msg){ .magic = GSI_AUDIO_MAGIC, .op = GSI_AUDIO_PLAY, .a = { n, 0, 0, 0 } };
		memcpy(out.samples, frames + taken * 2, (size_t)n * 4);
		r = gsi_audio_send(&out, sizeof(out.m) + (size_t)n * 4);
		if (r != 0) {
			gsi_audio_lost += r < 0 ? n : 0;
			break;
		}
		gsi_audio_sent += n;
		taken += n;
	}
	gsi_audio_volume_later();
	return taken;
}

/* --- what Darwin listens to -------------------------------------------------------------------------------------- */

static int16_t gsi_audio_ring[RING_FRAMES];
static uint64_t ring_written, ring_read;        /* frames put into the ring, and taken (one reader: the I/O thread) */
static bool ring_primed;                        /* the reader is RING_KEEP behind; false after it ran dry */
static uint64_t ring_skipped, ring_dry, heard_lost;
static LCK_MTX_DECLARE(gsi_audio_read_lock, &gsi_audio_lck_grp); /* the ring, for the reader: anyone may open /dev/darwin-mic */

/* what has come from darwin-audiod since the last read, into the ring */
static void
gsi_audio_take_heard(void)
{
	static struct {
		struct gsi_audio_msg m;
		int16_t samples[GSI_AUDIO_HEARD_MOST];
	} in;
	long r;

	while (!gsi_audio_gone) {
		r = gsi_linux_syscall(LNX_recvfrom, gsi_audio_fd, (long)&in, (long)sizeof(in), LNX_MSG_DONTWAIT, 0, 0);
		if (r == -LNX_EINTR) {
			continue;
		}
		if (r == -LNX_EAGAIN) {
			return;
		}
		if (r <= 0) {
			gsi_audio_lost_host(r);
			return;
		}
		if ((size_t)r < sizeof(in.m) || in.m.magic != GSI_AUDIO_MAGIC || in.m.op != GSI_AUDIO_HEARD || in.m.a[0] > GSI_AUDIO_HEARD_MOST ||
		    (size_t)r != sizeof(in.m) + (size_t)in.m.a[0] * 2) {
			heard_lost++;
			continue;
		}
		for (uint32_t i = 0; i < in.m.a[0]; i++) {
			gsi_audio_ring[(ring_written + i) % RING_FRAMES] = in.samples[i];
		}
		ring_written += in.m.a[0];
	}
}

/* (gsi_audio_read_lock held) */
static int
gsi_audio_hear(struct uio *uio)
{
	uint64_t avail, want;
	int error = 0;
	bool dry;

	if (gsi_audio_told != gsi_audio_listening) {
		gsi_audio_tell();
	}
	gsi_audio_take_heard();
	want = (uint64_t)uio_resid(uio) / 2;
	avail = ring_written - ring_read;
	if (avail > RING_MOST) {
		ring_skipped += avail - RING_KEEP;
		ring_read = ring_written - RING_KEEP;
		avail = RING_KEEP;
	}
	if (!ring_primed && avail < RING_KEEP) {
		return 0;
	}
	dry = avail < want;
	while (want > 0 && avail > 0) {
		uint64_t at = ring_read % RING_FRAMES, n = want < avail ? want : avail;

		n = n < RING_FRAMES - at ? n : RING_FRAMES - at;
		if ((error = uiomove((caddr_t)&gsi_audio_ring[at], (int)(n * 2), uio)) != 0) {
			return error;
		}
		ring_read += n;
		want -= n;
		avail -= n;
	}
	ring_dry += dry;
	ring_primed = !dry;
	return 0;
}

static int
gsi_audio_mic_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int error;

	if (uio_resid(uio) < 2) {
		return 0;
	}
	lck_mtx_lock(&gsi_audio_read_lock);
	error = gsi_audio_hear(uio);
	lck_mtx_unlock(&gsi_audio_read_lock);
	return error;
}

static int
gsi_audio_mic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (!gsi_audio_listening) {
		gsi_audio_listening = true;
		lck_mtx_lock(&gsi_audio_read_lock);
		ring_read = ring_written;
		ring_primed = false;
		lck_mtx_unlock(&gsi_audio_read_lock);
		gsi_audio_tell();
	}
	return 0;
}

/* (on the last close) */
static int
gsi_audio_mic_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (gsi_audio_listening) {
		gsi_audio_listening = false;
		gsi_audio_tell();
		if (gsi_audio_told) {
			gsi_audio_volume_later();
		}
		printf("gsi-audio: the microphone stops: %llu.%02llu s heard, %llu ms skipped, %llu reads short%s\n",
		    ring_written / GSI_AUDIO_RATE, ring_written % GSI_AUDIO_RATE * 100 / GSI_AUDIO_RATE, ring_skipped * 1000 / GSI_AUDIO_RATE, ring_dry,
		    heard_lost ? " (messages not understood)" : "");
	}
	return 0;
}

static const struct cdevsw gsi_audio_mic_cdevsw = {
	.d_open = gsi_audio_mic_open, .d_close = gsi_audio_mic_close, .d_read = gsi_audio_mic_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
darwin_gsi_audio_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;
	int major;

	if (SecureDTLookupEntry(NULL, "/gsi-audio", &node) != kSuccess) {
		printf("gsi-audio: the launcher gave no sound (no darwin-audiod): none played, the microphone silent\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		printf("gsi-audio: /gsi-audio has no fd: no sound\n");
		return;
	}
	gsi_audio_fd = *(const int32_t *)value;
	if (SecureDTGetProperty(node, "can", &value, &size) == kSuccess && size >= 4) {
		gsi_audio_can = *(const uint32_t *)value;
	}
	if (gsi_audio_can & GSI_AUDIO_CAN_PLAY) {
		gsi_audio_volume_call = thread_call_allocate_with_options(gsi_audio_volume, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
		darwin_audio_set_sink("Android's sound (darwin-audiod)", gsi_audio_sink);
	}
	if (gsi_audio_can & GSI_AUDIO_CAN_LISTEN) {
		major = cdevsw_add(-1, &gsi_audio_mic_cdevsw);
		if (major < 0 ||
		    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-mic") == NULL) {
			printf("gsi-audio: /dev/darwin-mic cannot be made: the microphone silent\n");
		} else {
			printf("gsi-audio: the microphone is Android's (darwin-audiod)\n");
		}
	}
}
