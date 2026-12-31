/*
 * A virtio sound device as the sink of /dev/darwin-audio (see sys/board/audio.h).
 *
 * Under QEMU's "virt" machine a "virtio-sound-device" plays what Darwin plays: through the host's
 * sound system, or into a file ("-audiodev wav"), whichever back end QEMU is given. Like the
 * input devices (bsd/dev/board/input/virtio_input.c) it sits on the machine's virtio-mmio bus, which must
 * be the current one, not "legacy". Only with boot-arg virtio_sound=1: the bus address is
 * QEMU's and means nothing on the phone.
 *
 * The device has four queues; two are used. Over the control queue its first output stream is
 * set to the one format of /dev/darwin-audio and started, once and for good: a started stream
 * that is given nothing plays nothing. The samples go out over the transmit queue, a hundredth
 * of a second to a buffer. The device gives a buffer back when it has played it, which is what
 * paces us: what does not fit into the buffers waits in a ring, and what does not fit into the
 * ring is lost.
 *
 * No interrupt is used; while there is sound on its way the queue is looked at 200 times a
 * second, otherwise not at all.
 *
 * The protocol: Virtual I/O Device (VIRTIO) Version 1.2, section 5.14 "Sound Device".
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/audio.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "virtio.h"
#include "kernel.h"

#define QUEUE_CONTROL           0
#define QUEUE_TX                2

/* the sound device's own messages */
#define SND_R_PCM_INFO          0x0100
#define SND_R_PCM_SET_PARAMS    0x0101
#define SND_R_PCM_PREPARE       0x0102
#define SND_R_PCM_START         0x0104
#define SND_S_OK                0x8000
#define SND_D_OUTPUT            0
#define SND_PCM_FMT_S16         5
#define SND_PCM_RATE_48000      7

struct snd_query_info {
	uint32_t code;
	uint32_t start_id, count, size;
};
#define SND_PCM_INFO_SIZE       32              /* hda_fn_nid, features, formats (64 bits), rates (64 bits), ... */
#define SND_PCM_INFO_DIRECTION  24              /* ... direction, channels_min, channels_max (a byte each) */
struct snd_pcm_hdr {
	uint32_t code;
	uint32_t stream_id;
};
struct snd_pcm_set_params {
	uint32_t code;
	uint32_t stream_id;
	uint32_t buffer_bytes, period_bytes;
	uint32_t features;
	uint8_t  channels, format, rate, padding;
};
struct snd_pcm_status {
	uint32_t status;
	uint32_t latency_bytes;
};

#define PERIOD_FRAMES           (DARWIN_AUDIO_RATE / 100)
#define PERIOD_BYTES            (PERIOD_FRAMES * DARWIN_AUDIO_FRAME)
#define TX_BUFFERS              (VIRTIO_RING_ENTRIES / 2)      /* two descriptors each: 0.32 s in the device at most */
#define RING_FRAMES             16384                   /* a power of two: 0.34 s more */
#define MAX_STREAMS             8

/* one transmit buffer: what the device reads, then what it writes */
struct tx_buffer {
	uint32_t stream_id;
	int16_t  frames[PERIOD_FRAMES * DARWIN_AUDIO_CHANNELS];
	struct snd_pcm_status status;
};

/* what the device reads and writes: the control queue's ring and its messages, then the transmit queue's ring and buffers */
#define OFFSET_CONTROL_RING     0x0000
#define OFFSET_TX_RING          0x2000
#define OFFSET_CONTROL          0x1000                  /* a request, and at +0x800 the answer */
#define OFFSET_TX               0x4000
#define SHARED_SIZE             round_page(OFFSET_TX + TX_BUFFERS * sizeof(struct tx_buffer))

static struct virtio_device device = { .name = "virtio-sound" };
static vm_offset_t shared;
static uint64_t shared_phys;
static struct virtio_ring control, tx;
static uint32_t stream;

static LCK_GRP_DECLARE(sound_lck_grp, "darwin-virtio-sound");
static LCK_MTX_DECLARE(sound_lock, &sound_lck_grp);
static int16_t ring[RING_FRAMES * DARWIN_AUDIO_CHANNELS];
static uint32_t ring_head, ring_tail;           /* in frames; play from head, add at tail */
static uint16_t tx_free[TX_BUFFERS];
static uint32_t tx_free_count;
static thread_call_t poll_call;
static bool poll_armed;

/*
 * One request over the control queue; the answer begins with a status word. Only while the
 * driver starts: the answer is waited for.
 */
static bool
control_request(const void *request, uint32_t request_size, void *answer, uint32_t answer_size)
{
	uint8_t *out = (uint8_t *)(shared + OFFSET_CONTROL), *in = out + 0x800;
	uint32_t written;
	uint16_t first;

	memcpy(out, request, request_size);
	bzero(in, answer_size);
	control.descriptors[0] = (struct virtio_descriptor){ .address = shared_phys + OFFSET_CONTROL, .length = request_size,
		                                             .flags = VIRTIO_NEXT, .next = 1 };
	control.descriptors[1] = (struct virtio_descriptor){ .address = shared_phys + OFFSET_CONTROL + 0x800, .length = answer_size,
		                                             .flags = VIRTIO_DEVICE_WRITES };
	darwin_virtio_offer(&control, 0);
	darwin_virtio_notify(&control);
	for (int tries = 0; !darwin_virtio_used(&control, &first, &written); tries++) {
		if (tries == 1000) {
			printf("virtio-sound: no answer to request %#x\n", *(const uint32_t *)request);
			return false;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	memcpy(answer, in, answer_size);
	if (*(const uint32_t *)answer != SND_S_OK) {
		printf("virtio-sound: request %#x refused: %#x\n", *(const uint32_t *)request, *(const uint32_t *)answer);
		return false;
	}
	return true;
}

/* With sound_lock held: take back the buffers the device has played, give it what waits in the ring. */
static void
sound_pump(void)
{
	uint32_t written;
	uint16_t id;

	while (darwin_virtio_used(&tx, &id, &written)) {
		/*
		 * (the device's id is the chain's first descriptor, 2n for buffer n: one past the buffers, odd, or one more
		 * than there are -- a duplicate -- would have the frames written past the shared memory, and is not believed)
		 */
		if (id % 2 != 0 || id / 2 >= TX_BUFFERS || tx_free_count >= TX_BUFFERS) {
			printf("virtio-sound: the device gives back buffer %u, which is not one of ours to take back\n", id);
			continue;
		}
		tx_free[tx_free_count++] = (uint16_t)(id / 2);
	}
	while (tx_free_count != 0 && ring_tail - ring_head >= PERIOD_FRAMES) {
		uint16_t n = tx_free[--tx_free_count];
		struct tx_buffer *buffer = (struct tx_buffer *)(shared + OFFSET_TX) + n;

		buffer->stream_id = stream;
		for (uint32_t i = 0; i < PERIOD_FRAMES; i++, ring_head++) {
			buffer->frames[2 * i] = ring[2 * (ring_head % RING_FRAMES)];
			buffer->frames[2 * i + 1] = ring[2 * (ring_head % RING_FRAMES) + 1];
		}
		darwin_virtio_offer(&tx, (uint16_t)(2 * n));
		darwin_virtio_notify(&tx);
	}
}

static void
sound_poll(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	lck_mtx_lock(&sound_lock);
	sound_pump();
	/* as long as the device has buffers of ours, or there is a whole one to give it */
	poll_armed = tx_free_count != TX_BUFFERS || ring_tail - ring_head >= PERIOD_FRAMES;
	if (poll_armed) {
		clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(poll_call, deadline);
	}
	lck_mtx_unlock(&sound_lock);
}

/* The sink: see sys/board/audio.h. */
static uint32_t
sound_play(const int16_t *frames, uint32_t count)
{
	uint32_t room, taken;
	uint64_t deadline;

	lck_mtx_lock(&sound_lock);
	room = RING_FRAMES - (ring_tail - ring_head);
	taken = count < room ? count : room;
	for (uint32_t i = 0; i < taken; i++, ring_tail++) {
		ring[2 * (ring_tail % RING_FRAMES)] = frames[2 * i];
		ring[2 * (ring_tail % RING_FRAMES) + 1] = frames[2 * i + 1];
	}
	sound_pump();
	if (!poll_armed) {
		poll_armed = true;
		clock_interval_to_deadline(5, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(poll_call, deadline);
	}
	lck_mtx_unlock(&sound_lock);
	return taken;
}

static bool
sound_attach(void)
{
	uint8_t streams[sizeof(uint32_t) + MAX_STREAMS * SND_PCM_INFO_SIZE];     /* a status word, then the streams */
	struct snd_query_info query = { .code = SND_R_PCM_INFO, .size = SND_PCM_INFO_SIZE };
	struct snd_pcm_set_params params = { .code = SND_R_PCM_SET_PARAMS, .buffer_bytes = TX_BUFFERS * PERIOD_BYTES,
		                             .period_bytes = PERIOD_BYTES, .channels = DARWIN_AUDIO_CHANNELS,
		                             .format = SND_PCM_FMT_S16, .rate = SND_PCM_RATE_48000 };
	struct snd_pcm_hdr command = { 0 };
	uint32_t status, count;

	if (kmem_alloc_contig(kernel_map, &shared, SHARED_SIZE, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	shared_phys = kvtophys(shared);

	if (!darwin_virtio_begin(&device, 0) || !darwin_virtio_ring(&device, &control, QUEUE_CONTROL, shared + OFFSET_CONTROL_RING) ||
	    !darwin_virtio_ring(&device, &tx, QUEUE_TX, shared + OFFSET_TX_RING)) {
		return false;
	}
	/* every transmit buffer is a chain of two descriptors that never changes */
	for (uint16_t n = 0; n < TX_BUFFERS; n++) {
		uint64_t buffer = shared_phys + OFFSET_TX + (uint64_t)n * sizeof(struct tx_buffer);

		tx.descriptors[2 * n] = (struct virtio_descriptor){ .address = buffer, .length = offsetof(struct tx_buffer, status),
			                                            .flags = VIRTIO_NEXT, .next = (uint16_t)(2 * n + 1) };
		tx.descriptors[2 * n + 1] = (struct virtio_descriptor){ .address = buffer + offsetof(struct tx_buffer, status),
			                                                .length = sizeof(struct snd_pcm_status),
			                                                .flags = VIRTIO_DEVICE_WRITES };
		tx_free[tx_free_count++] = n;
	}
	darwin_virtio_ready(&device);

	/* the first stream that plays */
	count = darwin_virtio_config(&device, 4);
	if (count > MAX_STREAMS) {
		count = MAX_STREAMS;
	}
	query.count = count;
	if (count == 0 || !control_request(&query, sizeof(query), streams, sizeof(uint32_t) + count * SND_PCM_INFO_SIZE)) {
		return false;
	}
	for (stream = 0; stream < count; stream++) {
		if (streams[sizeof(uint32_t) + stream * SND_PCM_INFO_SIZE + SND_PCM_INFO_DIRECTION] == SND_D_OUTPUT) {
			break;
		}
	}
	if (stream == count) {
		printf("virtio-sound: slot %d: no output stream among %u\n", device.slot, count);
		return false;
	}
	params.stream_id = command.stream_id = stream;
	if (!control_request(&params, sizeof(params), &status, sizeof(status))) {
		return false;
	}
	command.code = SND_R_PCM_PREPARE;
	if (!control_request(&command, sizeof(command), &status, sizeof(status))) {
		return false;
	}
	command.code = SND_R_PCM_START;
	return control_request(&command, sizeof(command), &status, sizeof(status));
}

void
darwin_virtio_sound_init(void)
{
	if (!darwin_virtio_wanted("virtio_sound", "virtio-sound")) {
		return;
	}
	if (!darwin_virtio_find(&device, VIRTIO_ID_SOUND)) {
		printf("virtio-sound: no sound device\n");
		return;
	}
	if (!sound_attach()) {
		darwin_virtio_reset(&device);           /* (one that did not answer, or plays nothing, keeps nothing of ours) */
		if (shared != 0) {
			kmem_free(kernel_map, shared, SHARED_SIZE);
			shared = 0;
		}
		tx_free_count = 0;
		return;
	}
	printf("virtio-sound: device in slot %d, stream %u\n", device.slot, stream);
	poll_call = thread_call_allocate(sound_poll, NULL);
	darwin_audio_set_sink("the virtio sound device", sound_play);
}

void
darwin_virtio_sound_quiesce(void)
{
	darwin_virtio_reset(&device);           /* nothing more read from, or written into, this kernel's buffers */
}
