/*
 * Darwin arch/um: the sound of the phone the kernel runs on, which Android plays and records (osfmk/um/um_audio.h).
 *
 * What Darwin plays reaches /dev/darwin-audio (bsd/dev/board/audio.c), whose sink this driver is: each write of it is
 * sent to darwin-audiod, the sound's host of the launcher's (gsi/daemons/audiod), in one message on the socket the device
 * tree's /um-audio gives (UMA_PLAY), and Darwin's volume after it whenever Darwin has changed it (UMA_VOLUME), and
 * darwin-audiod plays them through Android. The sink never waits: what the socket has no room for is lost, and
 * audio.c counts it.
 *
 * What Darwin listens to is /dev/darwin-mic, as on a phone of its own (bsd/dev/board/mic.c): 48 kHz mono, read without
 * waiting by the audio server's I/O thread while its input runs. Here the node is this driver's: its opening asks
 * darwin-audiod to listen (UMA_LISTEN), its last close to stop (UMA_DEAF), and what was heard comes back on the same
 * socket (UMA_HEARD); each read takes what has come into a ring, and from it what it asks for -- kept 40 ms behind
 * what was heard, as mic.c keeps it, so that a reader that comes a little early does not run dry.
 *
 * Without /um-audio (the launcher started no darwin-audiod, or it can do nothing) there is no sink and no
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

#include "../../../osfmk/um/um_audio.h"

extern long um_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
void darwin_um_audio_init(void);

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

static int32_t uma_fd = -1;
static uint32_t uma_can;
static bool uma_gone;
static uint64_t uma_sent, uma_lost;

static void
uma_lost_host(long r)
{
	if (!uma_gone) {
		uma_gone = true;
		printf("um-audio: darwin-audiod is gone (%ld) after %llu frames sent (%llu lost): no more sound\n", r,
		    uma_sent, uma_lost);
	}
}

/* -1: lost for want of room; 0: sent; 1: darwin-audiod gone */
static int
uma_send(const void *m, size_t bytes)
{
	long r;

	if (uma_gone) {
		return 1;
	}
	do {
		r = um_linux_syscall(LNX_sendto, uma_fd, (long)m, (long)bytes, LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
	} while (r == -LNX_EINTR);
	if (r == (long)bytes) {
		return 0;
	}
	if (r == -LNX_EAGAIN) {
		return -1;
	}
	uma_lost_host(r);
	return 1;
}

/* --- what Darwin plays ------------------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(uma_lck_grp, "um-audio");
static LCK_MTX_DECLARE(uma_tell_lock, &uma_lck_grp);
static volatile bool uma_listening;             /* /dev/darwin-mic is open */
static volatile bool uma_told;                  /* ... as darwin-audiod was last told */

/*
 * Whether darwin-audiod is to listen, said where it has changed. The socket is the one the sound goes through, and full is
 * how it is while much is played: what it had no room for is said again, by the microphone's reads and the volume's call --
 * or the microphone was silent for as long as it was open, or went on listening once it was closed.
 */
static void
uma_tell(void)
{
	lck_mtx_lock(&uma_tell_lock);
	if (uma_told != uma_listening) {
		const bool listen = uma_listening;
		struct uma_msg m = { .magic = UMA_MAGIC, .op = listen ? UMA_LISTEN : UMA_DEAF };

		if (uma_send(&m, sizeof(m)) == 0) {
			uma_told = listen;
		}
	}
	lck_mtx_unlock(&uma_tell_lock);
}

static thread_call_t uma_volume_call;
static volatile bool uma_volume_armed;
static uint32_t uma_volume_told;        /* the generation of Darwin's volume last sent (0: none) */

static void
uma_volume_later(void)
{
	uint64_t deadline;

	if (!uma_volume_armed && uma_volume_call != NULL) {
		uma_volume_armed = true;
		clock_interval_to_deadline(VOLUME_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(uma_volume_call, deadline);
	}
}

/* Darwin's volume, sent when it has changed (not from the sink: audio.c holds its lock there, which this takes) */
static void
uma_volume(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint32_t below, generation;
	bool muted;

	uma_volume_armed = false;
	if (darwin_audio_volume(&below, &muted, &generation) && generation != uma_volume_told) {
		struct uma_msg m = { .magic = UMA_MAGIC, .op = UMA_VOLUME, .a = { below, muted ? 1 : 0, 0, 0 } };

		if (uma_send(&m, sizeof(m)) == 0) {
			uma_volume_told = generation;
		}
	}
	uma_tell();
	if (uma_told != uma_listening && !uma_gone) {
		uma_volume_later();
	}
}

/* audio.c's sink, with its lock held: never waits */
static uint32_t
uma_sink(const int16_t *frames, uint32_t count)
{
	static struct {
		struct uma_msg m;
		int16_t samples[UMA_PLAY_MOST * 2];
	} out;
	uint32_t taken = 0;

	while (taken < count) {
		const uint32_t n = count - taken < UMA_PLAY_MOST ? count - taken : UMA_PLAY_MOST;
		int r;

		out.m = (struct uma_msg){ .magic = UMA_MAGIC, .op = UMA_PLAY, .a = { n, 0, 0, 0 } };
		memcpy(out.samples, frames + taken * 2, (size_t)n * 4);
		r = uma_send(&out, sizeof(out.m) + (size_t)n * 4);
		if (r != 0) {
			uma_lost += r < 0 ? n : 0;
			break;
		}
		uma_sent += n;
		taken += n;
	}
	uma_volume_later();
	return taken;
}

/* --- what Darwin listens to -------------------------------------------------------------------------------------- */

static int16_t uma_ring[RING_FRAMES];
static uint64_t ring_written, ring_read;        /* frames put into the ring, and taken (one reader: the I/O thread) */
static bool ring_primed;                        /* the reader is RING_KEEP behind; false after it ran dry */
static uint64_t ring_skipped, ring_dry, heard_lost;
static LCK_MTX_DECLARE(uma_read_lock, &uma_lck_grp);    /* the ring, for the reader: anyone may open /dev/darwin-mic */

/* what has come from darwin-audiod since the last read, into the ring */
static void
uma_take_heard(void)
{
	static struct {
		struct uma_msg m;
		int16_t samples[UMA_HEARD_MOST];
	} in;
	long r;

	while (!uma_gone) {
		r = um_linux_syscall(LNX_recvfrom, uma_fd, (long)&in, (long)sizeof(in), LNX_MSG_DONTWAIT, 0, 0);
		if (r == -LNX_EINTR) {
			continue;
		}
		if (r == -LNX_EAGAIN) {
			return;
		}
		if (r <= 0) {
			uma_lost_host(r);
			return;
		}
		if ((size_t)r < sizeof(in.m) || in.m.magic != UMA_MAGIC || in.m.op != UMA_HEARD || in.m.a[0] > UMA_HEARD_MOST ||
		    (size_t)r != sizeof(in.m) + (size_t)in.m.a[0] * 2) {
			heard_lost++;
			continue;
		}
		for (uint32_t i = 0; i < in.m.a[0]; i++) {
			uma_ring[(ring_written + i) % RING_FRAMES] = in.samples[i];
		}
		ring_written += in.m.a[0];
	}
}

/* (uma_read_lock held) */
static int
uma_hear(struct uio *uio)
{
	uint64_t avail, want;
	int error = 0;
	bool dry;

	if (uma_told != uma_listening) {
		uma_tell();
	}
	uma_take_heard();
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
		if ((error = uiomove((caddr_t)&uma_ring[at], (int)(n * 2), uio)) != 0) {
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
uma_mic_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int error;

	if (uio_resid(uio) < 2) {
		return 0;
	}
	lck_mtx_lock(&uma_read_lock);
	error = uma_hear(uio);
	lck_mtx_unlock(&uma_read_lock);
	return error;
}

static int
uma_mic_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (!uma_listening) {
		uma_listening = true;
		lck_mtx_lock(&uma_read_lock);
		ring_read = ring_written;
		ring_primed = false;
		lck_mtx_unlock(&uma_read_lock);
		uma_tell();
	}
	return 0;
}

/* (on the last close) */
static int
uma_mic_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	if (uma_listening) {
		uma_listening = false;
		uma_tell();
		if (uma_told) {
			uma_volume_later();
		}
		printf("um-audio: the microphone stops: %llu.%02llu s heard, %llu ms skipped, %llu reads short%s\n",
		    ring_written / UMA_RATE, ring_written % UMA_RATE * 100 / UMA_RATE, ring_skipped * 1000 / UMA_RATE, ring_dry,
		    heard_lost ? " (messages not understood)" : "");
	}
	return 0;
}

static const struct cdevsw uma_mic_cdevsw = {
	.d_open = uma_mic_open, .d_close = uma_mic_close, .d_read = uma_mic_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

void
darwin_um_audio_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;
	int major;

	if (SecureDTLookupEntry(NULL, "/um-audio", &node) != kSuccess) {
		printf("um-audio: the launcher gave no sound (no darwin-audiod): none played, the microphone silent\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		printf("um-audio: /um-audio has no fd: no sound\n");
		return;
	}
	uma_fd = *(const int32_t *)value;
	if (SecureDTGetProperty(node, "can", &value, &size) == kSuccess && size >= 4) {
		uma_can = *(const uint32_t *)value;
	}
	if (uma_can & UMA_CAN_PLAY) {
		uma_volume_call = thread_call_allocate_with_options(uma_volume, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
		darwin_audio_set_sink("Android's sound (darwin-audiod)", uma_sink);
	}
	if (uma_can & UMA_CAN_LISTEN) {
		major = cdevsw_add(-1, &uma_mic_cdevsw);
		if (major < 0 ||
		    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-mic") == NULL) {
			printf("um-audio: /dev/darwin-mic cannot be made: the microphone silent\n");
		} else {
			printf("um-audio: the microphone is Android's (darwin-audiod)\n");
		}
	}
}
