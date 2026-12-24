/*
 * /dev/darwin-audio: the sound that Darwin plays (see sys/board/audio.h).
 *
 * What is written goes two ways:
 *
 *   to a sink   a driver that plays it: the virtio sound device under QEMU
 *               (bsd/dev/board/sound/virtio_sound.c). On the phone there is none yet (bsd/dev/board/sound/speaker.c
 *               is where it begins).
 *
 *   into a recording, with boot-arg rec_sound=N: the first N seconds of sound are also kept
 *               in one piece of memory that is left in place when the kernel returns to the
 *               loader, which hands it to the host ("bench sound"; under QEMU, the monitor's
 *               pmemsave), where tools/sound.py makes a WAV file of it. Only what is played
 *               takes room, the silence in between does not: every write is stored with the
 *               time it was made.
 *
 *                 struct rec_header, then per write: struct rec_block, frames * 4 bytes
 *
 *               With rec_sound_fed=1 as well, the recording has instead what the speakers' guard
 *               let through (bsd/dev/board/sound/guard.c, on the phone): what reaches the amplifiers. With
 *               rec_sound_mic=1, what the main microphone hears (bsd/dev/board/sound/mic.c, mic=3), in both
 *               channels; not with rec_sound_fed=1 too, which then has the recording (two streams
 *               in one file would be neither).
 *
 * When the writer has stopped, a line in the log says how long it wrote, at what rate, how much
 * of it was not silence and how loud: the only way to "hear" a machine one cannot listen to.
 * (The audio server writes for as long as its device runs, a second or two beyond the sound.)
 *
 * /dev/darwin-out: files for the bench, in the same slot, with boot-arg out_mb=N and no rec_sound. A run's
 * program writes into N MB of one piece (userland/init/to_bench.c packs a directory so) and the loader hands what was
 * written to the host as it hands a recording of the sound ("bench out"): the shader stages the window
 * server compiled, off a phone with no network, for the next image.
 *
 *                 "RWOUT001", the bytes written after it
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>
#include <sys/board/audio.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "kernel.h"

#define CHUNK_FRAMES    1024            /* what one pass of write() moves */
#define QUIET_MS        500             /* no write for this long: the writer has stopped */
#define SILENCE         8               /* samples no larger than this are silence */
#define REC_MAX_SECONDS 1200            /* 220 MB */

struct rec_header {
	char     magic[8];              /* "RWSND001" */
	uint32_t rate, channels;        /* DARWIN_AUDIO_RATE, DARWIN_AUDIO_CHANNELS; the samples are 16-bit */
	uint32_t blocks;
	uint32_t reserved;
};
struct rec_block {
	uint64_t nanoseconds;           /* when it was written, since the kernel started */
	uint32_t frames;
	uint32_t reserved;
};

/* { physical address, bytes, kernel address } of the recording, for the loader: osfmk/arm64/loader_return.c */

static LCK_GRP_DECLARE(audio_lck_grp, "darwin-audio");
static LCK_MTX_DECLARE(audio_lock, &audio_lck_grp);

static darwin_audio_sink_t audio_sink;

static uint8_t *rec_base;
static bool rec_fed;                    /* boot-arg rec_sound_fed=1: what the guard let through is recorded, not what was written */
static bool rec_mic;                    /* boot-arg rec_sound_mic=1: what the microphone hears (bsd/dev/board/sound/mic.c) */
static uint64_t rec_size, rec_used;
static uint64_t rec_frames, rec_frames_max;

/* the stretch of writing in progress */
static uint64_t stretch_first, stretch_last;    /* mach_absolute_time() of its first and its latest write */
static uint64_t stretch_frames, stretch_latest; /* frames written, and how many of them by the latest write */
static uint64_t stretch_sound, stretch_lost;    /* frames in writes that were not silence; frames the sink did not take */
static uint32_t stretch_peak;                   /* the largest sample, as an absolute value */
static thread_call_t report_call;
static bool report_armed;

static void
audio_report(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t frames, latest, sound, lost, deadline, since = 0, lasted = 0;
	uint32_t loudest;

	lck_mtx_lock(&audio_lock);
	absolutetime_to_nanoseconds(mach_absolute_time() - stretch_last, &since);
	if (since < QUIET_MS * NSEC_PER_MSEC) {
		/* still writing: look again later */
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
		lck_mtx_unlock(&audio_lock);
		return;
	}
	absolutetime_to_nanoseconds(stretch_last - stretch_first, &lasted);
	frames = stretch_frames;
	latest = stretch_latest;
	sound = stretch_sound;
	lost = stretch_lost;
	loudest = stretch_peak;
	stretch_frames = stretch_sound = stretch_lost = 0;
	stretch_peak = 0;
	report_armed = false;
	lck_mtx_unlock(&audio_lock);

	printf("darwin-audio: %llu.%02llu s written", frames / DARWIN_AUDIO_RATE,
	    frames % DARWIN_AUDIO_RATE * 100 / DARWIN_AUDIO_RATE);
	if (lasted >= NSEC_PER_SEC) {
		/* what was written before the latest write took the time between the first and the latest */
		printf(" at %llu frames a second", (frames - latest) * NSEC_PER_SEC / lasted);
	}
	printf(", %llu.%02llu s of it sound, peak %u%% of full scale", sound / DARWIN_AUDIO_RATE,
	    sound % DARWIN_AUDIO_RATE * 100 / DARWIN_AUDIO_RATE, loudest * 100 / 32768);
	if (lost) {
		printf(", %llu ms lost (the sink was full)", lost * 1000 / DARWIN_AUDIO_RATE);
	}
	printf("\n");
}

/* With audio_lock held. */
static void
audio_record(const int16_t *frames, uint32_t count)
{
	struct rec_header *header = (struct rec_header *)rec_base;
	struct rec_block block = { .frames = count };
	uint64_t bytes = (uint64_t)count * DARWIN_AUDIO_FRAME;

	if (rec_base == NULL || rec_frames >= rec_frames_max || rec_used + sizeof(block) + bytes > rec_size) {
		return;
	}
	/* (copied in: after a write of an odd number of frames a block starts on a 4-byte boundary only) */
	absolutetime_to_nanoseconds(mach_absolute_time(), &block.nanoseconds);
	memcpy(rec_base + rec_used, &block, sizeof(block));
	memcpy(rec_base + rec_used + sizeof(block), frames, bytes);
	rec_used += sizeof(block) + bytes;
	rec_frames += count;
	header->blocks++;
	loader_sound[1] = rec_used;
	if (rec_frames >= rec_frames_max) {
		printf("darwin-audio: recording finished: %llu s in %u writes\n", rec_frames / DARWIN_AUDIO_RATE, header->blocks);
	}
}

bool
darwin_audio_recording_fed(void)
{
	return rec_fed && rec_base != NULL && rec_frames < rec_frames_max;
}

bool
darwin_audio_recording_mic(void)
{
	return rec_mic && rec_base != NULL && rec_frames < rec_frames_max;
}

/* From the speakers' feeder: what the guard let through, into the recording (rec_sound_fed=1). */
void
darwin_audio_record_fed(const int16_t *frames, uint32_t count)
{
	lck_mtx_lock(&audio_lock);
	audio_record(frames, count);
	lck_mtx_unlock(&audio_lock);
}

static void
audio_play(const int16_t *frames, uint32_t count)
{
	uint32_t loudest = 0, taken = 0;
	uint64_t deadline;

	for (uint32_t i = 0; i < count * DARWIN_AUDIO_CHANNELS; i++) {
		uint32_t level = frames[i] < 0 ? -(int32_t)frames[i] : frames[i];

		if (level > loudest) {
			loudest = level;
		}
	}
	lck_mtx_lock(&audio_lock);
	if (!rec_fed && !rec_mic) {
		audio_record(frames, count);
	}
	if (audio_sink != NULL) {
		taken = audio_sink(frames, count);
		stretch_lost += count - taken;
	}
	stretch_last = mach_absolute_time();
	if (stretch_frames == 0) {
		stretch_first = stretch_last;
	}
	stretch_frames += count;
	stretch_latest = count;
	if (loudest > SILENCE) {
		stretch_sound += count;
	}
	if (loudest > stretch_peak) {
		stretch_peak = loudest;
	}
	if (!report_armed && report_call != NULL) {
		report_armed = true;
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
	}
	lck_mtx_unlock(&audio_lock);
}

void
darwin_audio_set_sink(const char *name, darwin_audio_sink_t sink)
{
	lck_mtx_lock(&audio_lock);
	audio_sink = sink;
	lck_mtx_unlock(&audio_lock);
	printf("darwin-audio: sound goes to %s\n", name);
}

static int
audio_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t frames[CHUNK_FRAMES * DARWIN_AUDIO_CHANNELS];
	int error = 0;

	while (uio_resid(uio) >= DARWIN_AUDIO_FRAME) {
		user_ssize_t bytes = uio_resid(uio);

		if (bytes > (user_ssize_t)sizeof(frames)) {
			bytes = sizeof(frames);
		}
		bytes -= bytes % DARWIN_AUDIO_FRAME;
		error = uiomove((caddr_t)frames, (int)bytes, uio);
		if (error) {
			break;
		}
		audio_play(frames, (uint32_t)(bytes / DARWIN_AUDIO_FRAME));
	}
	return error;
}

/* the speakers' volume, as Darwin sets it (sys/board/audio.h): kept for the sink's driver to look at */
static uint32_t volume_below, volume_generation;
static bool volume_muted;

static int
audio_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	const struct darwin_audio_volume *volume = (const struct darwin_audio_volume *)data;
	bool same;

	if (command != DARWIN_AUDIO_SET_VOLUME) {
		return ENOTTY;
	}
	if (volume->below > DARWIN_AUDIO_BELOW_MOST) {
		/* (any process may open the node: a value that wraps the driver's sum would undo the ceiling under it) */
		return EINVAL;
	}
	lck_mtx_lock(&audio_lock);
	/* (said when it changes: any process may open the node, and one setting the same level in a loop filled the log) */
	same = volume_generation != 0 && volume_below == volume->below && volume_muted == (volume->muted != 0);
	volume_below = volume->below;
	volume_muted = volume->muted != 0;
	volume_generation++;
	lck_mtx_unlock(&audio_lock);
	if (!same) {
		printf("darwin-audio: the volume: %s%u.%03u dB under the loudest\n", volume->muted ? "muted; " : "", volume->below / 8,
		    volume->below % 8 * 125);
	}
	return 0;
}

bool
darwin_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	lck_mtx_lock(&audio_lock);
	*below = volume_below;
	*muted = volume_muted;
	*generation = volume_generation;
	lck_mtx_unlock(&audio_lock);
	return *generation != 0;
}

static const struct cdevsw audio_cdevsw = {
	.d_open = audio_open, .d_close = audio_close, .d_read = eno_rdwrt, .d_write = audio_write,
	.d_ioctl = audio_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* /dev/darwin-out (out_mb=N): what has been written into it, after its magic */
static LCK_MTX_DECLARE(out_lock, &audio_lck_grp);
static uint8_t *out_base;
static uint64_t out_size, out_used;

static int
out_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int error = 0;

	lck_mtx_lock(&out_lock);
	while (uio_resid(uio) > 0) {
		user_ssize_t bytes = uio_resid(uio);

		if (out_used >= out_size) {
			error = ENOSPC;
			break;
		}
		if ((uint64_t)bytes > out_size - out_used) {
			bytes = (user_ssize_t)(out_size - out_used);
		}
		if (bytes > (1 << 20)) {
			bytes = 1 << 20;
		}
		error = uiomove((caddr_t)(out_base + out_used), (int)bytes, uio);
		if (error) {
			break;
		}
		out_used += (uint64_t)bytes;
		loader_sound[1] = out_used;
	}
	lck_mtx_unlock(&out_lock);
	return error;
}

static const struct cdevsw out_cdevsw = {
	.d_open = audio_open, .d_close = audio_close, .d_read = eno_rdwrt, .d_write = out_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
out_init(void)
{
	uint32_t megabytes = 0;
	vm_offset_t memory = 0;
	int major;

	if (!PE_parse_boot_argn("out_mb", &megabytes, sizeof(megabytes)) || megabytes == 0) {
		return;
	}
	if (rec_base != NULL) {
		printf("darwin-out: not with rec_sound: the recording has the loader's slot\n");
		return;
	}
	if (megabytes > 256) {
		megabytes = 256;
	}
	out_size = (uint64_t)megabytes << 20;
	/* one piece of physical memory: the loader sends it over USB as it lies */
	if (kmem_alloc_contig(kernel_map, &memory, out_size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("darwin-out: no memory for %u MB\n", megabytes);
		return;
	}
	major = cdevsw_add(-1, &out_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "darwin-out") == NULL) {
		printf("darwin-out: cannot create the device\n");
		kmem_free(kernel_map, memory, out_size);
		return;
	}
	out_base = (uint8_t *)memory;
	memcpy(out_base, "RWOUT001", 8);
	out_used = 8;
	loader_sound[0] = kvtophys(memory);
	loader_sound[1] = out_used;
	loader_sound[2] = (uint64_t)memory;
	printf("darwin-out: /dev/darwin-out takes %u MB for the bench (\"bench out\") at %#llx\n", megabytes, loader_sound[0]);
}

static void
audio_recording_init(void)
{
	struct rec_header *header;
	uint32_t seconds = 0, fed = 0;
	vm_offset_t memory = 0;
	uint64_t size;

	if (!PE_parse_boot_argn("rec_sound", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	if (seconds > REC_MAX_SECONDS) {
		seconds = REC_MAX_SECONDS;
	}
	/* the samples, and a block header for every write of ten milliseconds or more */
	size = sizeof(*header) + (uint64_t)seconds * (DARWIN_AUDIO_RATE * DARWIN_AUDIO_FRAME + 100 * sizeof(struct rec_block));
	size = round_page(size);
	/* one piece of physical memory: the loader will send it over USB as it lies */
	if (kmem_alloc_contig(kernel_map, &memory, size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("darwin-audio: no memory for a recording of %u s (%llu MB)\n", seconds, size >> 20);
		return;
	}
	header = (struct rec_header *)memory;
	memcpy(header->magic, "RWSND001", 8);
	header->rate = DARWIN_AUDIO_RATE;
	header->channels = DARWIN_AUDIO_CHANNELS;
	rec_size = size;
	rec_used = sizeof(*header);
	rec_frames_max = (uint64_t)seconds * DARWIN_AUDIO_RATE;
	rec_base = (uint8_t *)memory;
	loader_sound[0] = kvtophys(memory);
	loader_sound[1] = rec_used;
	loader_sound[2] = (uint64_t)memory;
	PE_parse_boot_argn("rec_sound_fed", &fed, sizeof(fed));
	rec_fed = fed != 0;
	fed = 0;
	PE_parse_boot_argn("rec_sound_mic", &fed, sizeof(fed));
	/* (the guard and the microphone each give their sound as it comes: both in one recording would interleave them) */
	rec_mic = fed != 0 && !rec_fed;
	printf("darwin-audio: recording the first %u s of sound%s%s, into %llu MB at %#llx\n", seconds,
	    rec_fed ? " as the speakers' guard lets it through" : rec_mic ? " the microphone hears (in both channels)" : "",
	    rec_fed && fed != 0 ? " (not the microphone's: rec_sound_fed=1 comes first)" : "", size >> 20, loader_sound[0]);
}

void
darwin_audio_init(void)
{
	int major = cdevsw_add(-1, &audio_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-audio") == NULL) {
		printf("darwin-audio: cannot create the device\n");
		return;
	}
	report_call = thread_call_allocate(audio_report, NULL);
	audio_recording_init();
	out_init();
}
