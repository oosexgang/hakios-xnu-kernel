/*
 * Darwin GSI: darwin-gpud, the GPU's host. reims-vgpu's graphics device (libreims_vgpu_c) over the phone's
 * Vulkan driver, and the device's driver beside it -- what a Mac guest's kext is to the device: its rings, the
 * processes' contexts, the region's blocks, the answers -- for the kernel's user clients, whose calls come here
 * whole (osfmk/gsi/gsi_gpu.h says what each side says).
 *
 *   darwin-gpud RAM-FD RAM-PHYS RAM-BYTES CHANNELS PANEL-WIDTH PANEL-HEIGHT
 *
 * The driver's rules are reims-vgpu's own (guest/kext/src's header-only rules: the context slots and numbers, the
 * block table, the resource ids' chunks, what Submit admits, the IOGPU base's two replies), so this program is under
 * reims-vgpu's licence: GPL-2.0-or-later OR LGPL-3.0-or-later. It runs as a process of Android's, apart from the
 * kernel, which has none of it.
 *
 * Threads: one per channel, carrying out the calls of the kernel's thread at its other end one at a time; the
 * interrupt's, which takes the control completion ring (answers by seqno) and looks at the queues' completion rings
 * (the processes' WaitCompletions); the releases', which posts the freed blocks' BLOCK_RELEASEs and takes their
 * answers. The device's own threads call raise_interrupt, which only wakes the interrupt's.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <poll.h>

#include <atomic>
#include <condition_variable>
#include <map>
#include <string>
#include <mutex>
#include <vector>

#include "reims_vgpu.h"
#include "gsi_gles.h"
#include "gsi_gpu.h"

#include "RgfxBlockTable.hpp"
#include "RgfxContextNumbers.hpp"
#include "RgfxContextSlots.hpp"
#include "RgfxFeatures.hpp"
#include "RgfxIOGPUReplies.hpp"
#include "RgfxIdChunks.hpp"
#include "RgfxLifecycleAnswers.hpp"
#include "RgfxQueueLimits.hpp"
#include "RgfxRegionSpans.hpp"
#include "RgfxSubmitGate.hpp"
#include "RgfxUserClientABI.hpp"

/* IOKit's returns (IOKit/IOReturn.h) */
enum : int32_t {
	kIOReturnSuccess = 0,
	kIOReturnError = (int32_t)0xe00002bc,
	kIOReturnNoMemory = (int32_t)0xe00002bd,
	kIOReturnNoResources = (int32_t)0xe00002be,
	kIOReturnBadArgument = (int32_t)0xe00002c2,
	kIOReturnBusy = (int32_t)0xe00002d5,
	kIOReturnTimeout = (int32_t)0xe00002d6,
	kIOReturnNotReady = (int32_t)0xe00002d8,
	kIOReturnUnsupported = (int32_t)0xe00002c7,
	kIOReturnNotOpen = (int32_t)0xe00002cd,
	kIOReturnNoSpace = (int32_t)0xe00002db,
	kIOReturnAborted = (int32_t)0xe00002eb,
	kIOReturnNotFound = (int32_t)0xe00002f0,
};

/* kgsl.cpp: the phone's Adreno through kgsl, for Arcturus Engine (gsi_gpu.h, GSI_GPU_KIND_KGSL) */
int kgsl_start(int ram_fd, void *ram, uint64_t ram_phys, uint64_t ram_bytes, int channels, int scan_fd);
/* kbase.cpp: the phone's Mali through kbase, the Arcturus way (GSI_GPU_KIND_KBASE) */
int kbase_start(void *ram, uint64_t ram_phys, uint64_t ram_bytes, int channels, int scan_fd, uint64_t *region_size);
void kbase_end();
void kgsl_end();
/* gles.cpp: the phone's OpenGL ES, for CoreAnimation's renderer of it (gsi_gles.h, GSI_GPU_KIND_GLES) */
int gles_start(int channels);
uint64_t gles_region_bytes();

namespace {

/* --- the log ------------------------------------------------------------------------------------------------- */

void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n > 0) {
		fprintf(stderr, "darwin-gpud: %s", line);
	}
}

uint64_t
now_ns()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* --- the device ---------------------------------------------------------------------------------------------- */

RvgGraphicsDevice *dev;
volatile uint8_t *region;
uint64_t region_size;
uint64_t feature_word;          /* the bundle's (rgfxFeatureWord) */
uint64_t max_buffer_length;

uint32_t
reg_read(uint32_t off)
{
	return rvg_graphics_device_mmio_read(dev, off);
}

void
reg_write(uint32_t off, uint32_t v)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	rvg_graphics_device_mmio_write_taking(dev, off, v);
}

uint64_t
load64(volatile const uint8_t *p)
{
	return __atomic_load_n(reinterpret_cast<volatile const uint64_t *>(p), __ATOMIC_ACQUIRE);
}

void
store64(volatile uint8_t *p, uint64_t v)
{
	__atomic_store_n(reinterpret_cast<volatile uint64_t *>(p), v, __ATOMIC_RELEASE);
}

uint32_t
load32(volatile const uint8_t *p)
{
	return __atomic_load_n(reinterpret_cast<volatile const uint32_t *>(p), __ATOMIC_ACQUIRE);
}

void
store32(volatile uint8_t *p, uint32_t v)
{
	__atomic_store_n(reinterpret_cast<volatile uint32_t *>(p), v, __ATOMIC_RELEASE);
}

constexpr uint32_t kHeader = sizeof(RgfxMsgHeader);
constexpr uint32_t kRingBytes = RGFX_CONTROL_RING_DATA_SIZE;
constexpr uint32_t kMessageMax = RGFX_CONTROL_RING_DATA_SIZE / 2;
constexpr uint32_t kReplyMax = 128;
constexpr uint32_t kOffProducer = offsetof(RgfxRingHeader, producer);
constexpr uint32_t kOffConsumer = offsetof(RgfxRingHeader, consumer);
constexpr uint32_t kOffConsumerIdle = offsetof(RgfxRingHeader, consumer_idle);
constexpr uint32_t kOffArmed = offsetof(RgfxRingHeader, armed);

/* --- ring 0: the control rings -------------------------------------------------------------------------------- */

std::mutex submit_mu;           /* the submission ring's producer */
uint64_t produced, next_seqno = 1;
std::mutex state_mu;            /* the waiters, the interrupt's passes */
std::condition_variable state_cv;
uint64_t passes;                /* the interrupt's passes over the completion ring (room on the submission ring) */
bool ready;

struct Waiter {
	uint64_t seqno;         /* (0 until posted) */
	uint32_t type;
	bool done;
	uint32_t length;
	uint8_t reply[kReplyMax];
};
std::vector<Waiter *> waiters;  /* (state_mu) */

/* one message at the producer's place if it fits (submit_mu held); false where the ring has no room */
bool
write_locked(uint32_t type, const void *message, uint32_t size, uint64_t *seqno, Waiter *w)
{
	volatile uint8_t *h = region + RGFX_CONTROL_SUBMIT_OFFSET;
	volatile uint8_t *data = h + RGFX_RING_HEADER_SIZE;
	const uint64_t used = produced - load64(h + kOffConsumer);
	uint32_t offset = (uint32_t)produced & (kRingBytes - 1);
	const uint32_t tail = kRingBytes - offset;
	const uint32_t pad = tail < size ? tail : 0;
	if (used > kRingBytes || kRingBytes - used < (uint64_t)pad + size) {
		return false;
	}
	if (pad) {
		/* (a message never wraps: a pad to the ring's end; 8 bytes left hold its type and size alone) */
		const uint32_t ph[4] = { RGFX_MSG_PAD, pad, 0, 0 };
		memcpy((void *)(data + offset), ph, pad >= kHeader ? 16 : 8);
		produced += pad;
		offset = 0;
	}
	const uint64_t s = next_seqno++;
	if (w != nullptr) {
		__atomic_store_n(&w->seqno, s, __ATOMIC_RELEASE);
	}
	const RgfxMsgHeader mh = { type, size, s };
	memcpy((void *)(data + offset), &mh, kHeader);
	memcpy((void *)(data + offset + kHeader), static_cast<const uint8_t *>(message) + kHeader, size - kHeader);
	produced += size;
	if (seqno != nullptr) {
		*seqno = s;
	}
	return true;
}

/* one message on ring 0, waiting for room while the device takes the ring (passes) */
int32_t
post(uint32_t type, const void *message, uint32_t size, uint64_t *seqno, Waiter *w = nullptr)
{
	if (size < kHeader || size % 8 || size > kMessageMax) {
		return kIOReturnBadArgument;
	}
	const uint64_t deadline = now_ns() + 10ull * 1000000000ull;
	for (;;) {
		uint64_t mark;
		{
			std::lock_guard<std::mutex> g(state_mu);
			if (!ready) {
				return kIOReturnNotReady;
			}
			mark = passes;
		}
		bool written, bell = false;
		{
			std::lock_guard<std::mutex> g(submit_mu);
			written = write_locked(type, message, size, seqno, w);
			if (written) {
				volatile uint8_t *h = region + RGFX_CONTROL_SUBMIT_OFFSET;
				store64(h + kOffProducer, produced);
				__atomic_thread_fence(__ATOMIC_SEQ_CST);
				bell = load32(h + kOffConsumerIdle) == RGFX_CONSUMER_ASLEEP;
			}
		}
		if (bell) {
			reg_write(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
		}
		if (written) {
			return kIOReturnSuccess;
		}
		/* (full: the device takes it and interrupts, a pass; at worst, a look every 5 ms) */
		std::unique_lock<std::mutex> g(state_mu);
		state_cv.wait_for(g, std::chrono::milliseconds(5), [&] { return passes != mark || !ready; });
		if (now_ns() > deadline) {
			say("command %u: the control ring stayed full\n", type);
			return kIOReturnTimeout;
		}
	}
}

/* --- the calls in flight: their channel, and what they ask of the kernel ------------------------------------- */

struct Call {
	int fd;                 /* the channel */
	int pid;
	bool cancelled;
};

int32_t
upcall(Call &c, uint32_t kind, const uint64_t *in, uint32_t nin, uint64_t *out, uint32_t nout)
{
	gsi_gpu_msg m = {};
	m.magic = GSI_GPU_MAGIC;
	m.op = GSI_GPU_UPCALL;
	m.selector = kind;
	m.nscalars = (uint16_t)nin;
	memcpy(m.a, in, nin * sizeof(uint64_t));
	if (send(c.fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m)) {
		return kIOReturnNotReady;
	}
	gsi_gpu_msg r = {};
	if (recv(c.fd, &r, sizeof(r), 0) != (ssize_t)sizeof(r) || r.magic != GSI_GPU_MAGIC || r.op != GSI_GPU_UPRET) {
		say("upcall %u: no answer from the kernel\n", kind);
		return kIOReturnNotReady;
	}
	if (out != nullptr) {
		memcpy(out, r.a, nout * sizeof(uint64_t));
	}
	return r.ret;
}

/* whether a wait goes on: the kernel's thread says (GSI_GPU_AGAIN), as its process may be ending */
bool
go_on(Call &c)
{
	if (c.cancelled) {
		return false;
	}
	gsi_gpu_msg m = {};
	m.magic = GSI_GPU_MAGIC;
	m.op = GSI_GPU_AGAIN;
	if (send(c.fd, &m, sizeof(m), MSG_NOSIGNAL) != (ssize_t)sizeof(m)) {
		c.cancelled = true;
		return false;
	}
	gsi_gpu_msg r = {};
	for (int waited = 0;; waited += 3) {
		struct pollfd p = { c.fd, POLLIN, 0 };
		if (poll(&p, 1, 3000) != 0) {
			break;
		}
		say("channel %d: the kernel has not answered an AGAIN of pid %d for %d s\n", c.fd, c.pid, waited + 3);
	}
	if (recv(c.fd, &r, sizeof(r), 0) != (ssize_t)sizeof(r) || r.magic != GSI_GPU_MAGIC || r.op != GSI_GPU_GO_ON) {
		if (r.op == GSI_GPU_CANCEL) {
			static std::atomic<int> told;
			if (told.fetch_add(1) < 20) {
				say("channel %d: pid %d's wait cancelled\n", c.fd, c.pid);
			}
		}
		c.cancelled = true;
		return false;
	}
	return true;
}

constexpr auto kAgain = std::chrono::milliseconds(500);

/* a lifecycle message and, with replyType, the device's answer of that type (copied into reply), waiting for it as
 * long as it takes, but for the caller's end (c: null for the driver's own, which wait unasked) */
int32_t
post_answered(uint32_t type, void *message, uint32_t size, uint32_t replyType, void *reply, uint32_t capacity,
    uint32_t *length, uint64_t *seqno, Call *c)
{
	if (length != nullptr) {
		*length = 0;
	}
	if (replyType == 0) {
		return post(type, message, size, seqno);
	}
	if (!rgfxLifecycleAnswer(replyType)) {
		return kIOReturnUnsupported;
	}
	Waiter w = {};
	w.type = replyType;
	{
		std::lock_guard<std::mutex> g(state_mu);
		waiters.push_back(&w);
	}
	int32_t r = post(type, message, size, seqno, &w);
	{
		std::unique_lock<std::mutex> g(state_mu);
		while (r == kIOReturnSuccess && !w.done) {
			if (!ready) {
				r = kIOReturnNotReady;
				break;
			}
			if (state_cv.wait_for(g, kAgain, [&] { return w.done || !ready; })) {
				continue;
			}
			if (c != nullptr) {
				g.unlock();
				const bool on = go_on(*c);
				g.lock();
				if (!on && !w.done) {
					r = kIOReturnAborted;
				}
			}
		}
		for (size_t i = 0; i < waiters.size(); i++) {
			if (waiters[i] == &w) {
				waiters.erase(waiters.begin() + (long)i);
				break;
			}
		}
	}
	if (r == kIOReturnSuccess) {
		const uint32_t n = w.length < capacity ? w.length : capacity;
		memcpy(reply, w.reply, n);
		if (length != nullptr) {
			*length = n;
		}
	}
	return r;
}

/* --- the processes: contexts, blocks, queues ------------------------------------------------------------------ */

struct Client {
	uint64_t id;
	uint32_t type;
	int pid;
	char name[64];
	/* an 'RGFX' client's context */
	bool has_context;
	bool opening;                   /* one of its calls is making it (mu) */
	uint32_t context, first_unit, units;
	uint64_t window;                /* its window's address in the task (the region's size) */
	std::vector<uint64_t> queues;   /* their obj_ids */
	uint64_t completions;           /* WaitCompletions' count */
	std::atomic<uint32_t> submits{0};       /* Submit calls since the last report (stats_main) */
	bool completions_closed;
	int calls;                      /* in flight (mu): a close waits for them */
	/* (DARWIN_GPUD_TAKES=1, mu) its completions' thread away from WaitCompletions between its calls, and those
	 * calls woken for a record */
	uint64_t wait_left;
	uint64_t away_n, away_sum_us, away_max_us, away_over_100ms;
	uint64_t took_first, took_last; /* its rings' consumers moved since wait_left: first and last seen (takes_main) */
	uint64_t start_sum_us, start_max_us, tail_sum_us, tail_max_us, took_n;
};

std::mutex mu;                  /* the clients, the contexts, the blocks, the ids, the watched rings */
std::condition_variable mu_cv;
std::map<uint64_t, Client *> clients;
RgfxContextSlots slots = kRgfxContextSlotsEmpty;
RgfxContextNumbers numbers = kRgfxContextNumbersEmpty;
uint32_t context_units = 1;
RgfxBlockTable blocks;
const void *id_owners[RGFX_RESOURCE_ID_SMALL_CHUNKS];

struct Watched {
	Client *client;
	uint64_t obj_id;
	uint64_t complete_offset;
	uint64_t last_producer;
	uint64_t submit_offset;
};
std::vector<Watched> watched;   /* (mu) */
std::atomic<int> *takes_said;   /* (DARWIN_GPUD_TAKES=1: takes_main's; the long waits' lines counted) */
/* (DARWIN_GPUD_TAKES=1) the Submit calls by the message's type: how many, and their time here */
std::mutex submit_stats_mu;
std::map<uint32_t, std::pair<uint64_t, uint64_t>> submit_stats;

std::mutex release_mu;
std::condition_variable release_cv;
bool release_wanted;

/* the releases' thread: each freed block's BLOCK_RELEASE, one at a time, and its answer */
void *
release_main(void *)
{
	for (;;) {
		{
			std::unique_lock<std::mutex> g(release_mu);
			release_cv.wait(g, [] { return release_wanted; });
			release_wanted = false;
		}
		for (;;) {
			RgfxBlock b;
			{
				std::lock_guard<std::mutex> g(mu);
				if (!rgfxBlockNextRelease(blocks, &b)) {
					break;
				}
			}
			RgfxBlockRelease rel = {};
			rel.context = b.context;
			rel.offset = b.offset;
			rel.size = b.size;
			RgfxComplete answer = {};
			uint32_t length = 0;
			const int32_t r = post_answered(RGFX_CMD_BLOCK_RELEASE, &rel, sizeof(rel), RGFX_EVT_COMPLETE, &answer,
			    sizeof(answer), &length, nullptr, nullptr);
			const bool ok = r == kIOReturnSuccess && length >= sizeof(answer) && answer.status == RGFX_STATUS_OK;
			std::lock_guard<std::mutex> g(mu);
			rgfxBlockReleased(blocks, b.offset, b.serial, ok);
			if (!ok) {
				say("context %u's block 0x%llx (0x%llx bytes) is kept: its release %s\n", b.context,
				    (unsigned long long)b.offset, (unsigned long long)b.size,
				    r == kIOReturnSuccess ? "was refused" : "was not answered");
			}
		}
	}
	return nullptr;
}

void
want_releases()
{
	std::lock_guard<std::mutex> g(release_mu);
	release_wanted = true;
	release_cv.notify_one();
}

/* --- the interrupt ---------------------------------------------------------------------------------------------- */

std::mutex irq_mu;
std::condition_variable irq_cv;
bool irq_pending;
uint64_t consumed, armed_at = ~0ull;

void
raise_interrupt(void *, uint32_t)
{
	std::lock_guard<std::mutex> g(irq_mu);
	irq_pending = true;
	irq_cv.notify_one();
}

void
handle_event(uint32_t type, uint64_t seqno, volatile const uint8_t *payload, uint32_t size)
{
	if (seqno == 0) {
		return;
	}
	std::lock_guard<std::mutex> g(state_mu);
	for (Waiter *w : waiters) {
		if (w->type != type || w->done || __atomic_load_n(&w->seqno, __ATOMIC_ACQUIRE) != seqno) {
			continue;
		}
		const RgfxMsgHeader h = { type, size + kHeader, seqno };
		const uint32_t n = size + kHeader < kReplyMax ? size + kHeader : kReplyMax;
		memcpy(w->reply, &h, kHeader);
		memcpy(w->reply + kHeader, (const void *)payload, n - kHeader);
		w->length = n;
		w->done = true;
		state_cv.notify_all();
		return;
	}
}

void
drain_events(uint64_t end)
{
	volatile uint8_t *h = region + RGFX_CONTROL_COMPLETE_OFFSET;
	volatile uint8_t *bytes = h + RGFX_RING_HEADER_SIZE;
	const uint64_t from = consumed;
	while (consumed != end) {
		if (end - consumed > kRingBytes) {
			say("the completion ring's producer is out of range; skipping to it\n");
			consumed = end;
			break;
		}
		const uint32_t offset = (uint32_t)(consumed % kRingBytes);
		const uint32_t tail = kRingBytes - offset;
		if (tail < kHeader) {
			consumed += tail;
			continue;
		}
		volatile const uint8_t *m = bytes + offset;
		const uint32_t type = *(volatile const uint32_t *)m, size = *(volatile const uint32_t *)(m + 4);
		const uint64_t seqno = *(volatile const uint64_t *)(m + 8);
		if (type == RGFX_MSG_PAD) {
			consumed += tail;
			continue;
		}
		if (size < kHeader || size % 8 || size > tail || size > end - consumed) {
			say("malformed event (type %u, size %u); skipping the ring's contents\n", type, size);
			consumed = end;
			break;
		}
		handle_event(type, seqno, m + kHeader, size - kHeader);
		consumed += size;
	}
	if (consumed != from) {
		store64(h + kOffConsumer, consumed);
	}
}

void *
irq_main(void *)
{
	for (;;) {
		{
			std::unique_lock<std::mutex> g(irq_mu);
			irq_cv.wait_for(g, std::chrono::milliseconds(100), [] { return irq_pending; });
			irq_pending = false;
		}
		/* the control completion ring, then armed and looked at again (RgfxCompletionArm.hpp) */
		volatile uint8_t *h = region + RGFX_CONTROL_COMPLETE_OFFSET;
		uint64_t producer = load64(h + kOffProducer);
		for (;;) {
			if (producer != consumed) {
				drain_events(producer);
			}
			if (armed_at == consumed && producer == consumed) {
				break;
			}
			store32(h + kOffArmed, 1);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			producer = load64(h + kOffProducer);
			armed_at = producer == consumed ? consumed : ~0ull;
			if (producer == consumed) {
				break;
			}
		}
		{
			std::lock_guard<std::mutex> g(state_mu);
			passes++;
			state_cv.notify_all();
		}
		/* the queues' completion rings: a client whose ring holds records it has not taken */
		std::lock_guard<std::mutex> g(mu);
		bool woke = false;
		for (Watched &w : watched) {
			volatile uint8_t *rh = region + w.complete_offset;
			const uint64_t p = load64(rh + kOffProducer);
			if (p != w.last_producer && p != load64(rh + kOffConsumer)) {
				w.client->completions++;
				woke = true;
			}
			w.last_producer = p;
		}
		if (woke) {
			mu_cv.notify_all();
		}
	}
	return nullptr;
}

/* --- the IOGPU base's device client (type 1) ----------------------------------------------------------------- */

int32_t
iogpu_call(const gsi_gpu_msg &m, gsi_gpu_msg &out, uint8_t *outStruct)
{
	const uint32_t n = rgfxIOGPUDeviceReplySize(m.selector, m.nscalars, m.out_scalars, m.bytes, m.out_bytes);
	if (n == 0) {
		/* (the base's other calls: none it cannot do without, sel 4 among them) */
		return kIOReturnUnsupported;
	}
	rgfxIOGPUDeviceReply(m.selector, outStruct, 0, region_size);
	out.bytes = n;
	return kIOReturnSuccess;
}

/* --- an 'RGFX' client's calls ------------------------------------------------------------------------------- */

int32_t
map_span(Call &c, Client *cl, uint64_t offset, uint64_t length)
{
	const uint64_t in[4] = { cl->window + offset, offset, length, GSI_GPU_MAP_WRITE };
	return upcall(c, GSI_GPU_UP_MAP, in, 4, nullptr, 0);
}

void
unmap_span(Call &c, Client *cl, uint64_t offset, uint64_t length)
{
	const uint64_t in[2] = { cl->window + offset, length };
	(void)upcall(c, GSI_GPU_UP_UNMAP, in, 2, nullptr, 0);
}

int32_t
open_context(Call &c, Client *cl, const gsi_gpu_msg &m, gsi_gpu_msg &out)
{
	const bool spanAsked = m.out_scalars == 6 || m.out_scalars == 7;
	if (m.out_scalars != 5 && !spanAsked) {
		return kIOReturnBadArgument;
	}
	{
		/* (one call at a time makes it: a second would take a slot and a number of its own over the first's) */
		std::unique_lock<std::mutex> g(mu);
		mu_cv.wait(g, [cl] { return !cl->opening; });
		if (!cl->has_context) {
			const uint32_t want = spanAsked ? context_units : kRgfxContextOldSpanUnits;
			uint32_t at = 0, number = 0;
			if (!rgfxContextSlotsTake(slots, want, false, &at)) {
				say("every context slot is held\n");
				return kIOReturnNoResources;
			}
			if (!rgfxContextNumberTake(numbers, kRgfxContextNumberLimit, &number)) {
				rgfxContextSlotsGive(slots, at, want);
				say("every context number is held\n");
				return kIOReturnNoResources;
			}
			cl->context = number;
			cl->first_unit = at;
			cl->units = want;
			cl->opening = true;
		}
	}
	if (cl->window == 0) {
		const uint64_t in[2] = { region_size, kRgfxBlockPage };
		uint64_t va = 0;
		const int32_t r = upcall(c, GSI_GPU_UP_RESERVE, in, 2, &va, 1);
		if (r != kIOReturnSuccess || va == 0) {
			std::lock_guard<std::mutex> g(mu);
			rgfxContextSlotsGive(slots, cl->first_unit, cl->units);
			rgfxContextNumberDrop(numbers, cl->context);
			cl->opening = false;
			mu_cv.notify_all();
			return r != kIOReturnSuccess ? r : kIOReturnNoMemory;
		}
		cl->window = va;
	}
	{
		std::lock_guard<std::mutex> g(mu);
		if (!cl->has_context) {
			cl->has_context = true;
			cl->opening = false;
			mu_cv.notify_all();
			say("context %u opened for %s (%d) at unit %u (%u units), window 0x%llx\n", cl->context, cl->name,
			    cl->pid, cl->first_unit, cl->units, (unsigned long long)cl->window);
		}
	}
	out.nscalars = (uint16_t)m.out_scalars;
	out.a[0] = cl->context;
	out.a[1] = (uint64_t)cl->context << RGFX_CONTEXT_OBJ_ID_SHIFT;
	out.a[2] = rgfxContextBase(cl->first_unit);
	out.a[3] = cl->window;
	out.a[4] = region_size;
	if (spanAsked) {
		out.a[5] = (uint64_t)cl->units * RGFX_CONTEXT_VA_UNIT;
	}
	if (m.out_scalars == 7) {
		out.a[6] = 0;   /* (no doorbell page: the doorbell call) */
	}
	return kIOReturnSuccess;
}

int32_t
alloc_block(Call &c, Client *cl, uint64_t size, uint64_t align, uint64_t *offset)
{
	RgfxBlockPin pin = {};
	RgfxBlockResult br;
	uint32_t ctx;
	{
		std::lock_guard<std::mutex> g(mu);
		if (!cl->has_context) {
			return kIOReturnBadArgument;
		}
		ctx = cl->context;
		br = rgfxBlockAlloc(blocks, cl, ctx, size, align, offset, &pin, false);
	}
	switch (br) {
	case kRgfxBlockOk:
		break;
	case kRgfxBlockNoSpace:
		return kIOReturnNoSpace;
	case kRgfxBlockTableFull:
		return kIOReturnNoResources;
	default:
		return kIOReturnBadArgument;
	}
	const uint64_t bytes = rgfxBlockAlignUp(size, kRgfxBlockPage);
	/* zeroed (its last holder's bytes), in the window, and the device told, before the process knows of it */
	memset((void *)(region + pin.offset), 0, bytes);
	int32_t r = map_span(c, cl, pin.offset, bytes);
	if (r == kIOReturnSuccess) {
		RgfxBlockGrant grant = {};
		grant.context = ctx;
		grant.offset = pin.offset;
		grant.size = bytes;
		r = post(RGFX_CMD_BLOCK_GRANT, &grant, sizeof(grant), nullptr);
		if (r != kIOReturnSuccess) {
			/* (out of the window again before it can be another process's) */
			unmap_span(c, cl, pin.offset, bytes);
		}
	}
	std::lock_guard<std::mutex> g(mu);
	if (r == kIOReturnSuccess) {
		rgfxBlockUnpin(blocks, pin);
	} else {
		rgfxBlockDrop(blocks, pin);
	}
	return r;
}

int32_t
free_block(Call &c, Client *cl, uint64_t offset)
{
	uint64_t size = 0;
	RgfxBlockResult r;
	{
		std::lock_guard<std::mutex> g(mu);
		r = rgfxBlockFreeable(blocks, cl, offset, &size);
	}
	if (r == kRgfxBlockOk) {
		/* (out of the window first: no other process gets the span while this one reaches it) */
		unmap_span(c, cl, offset, rgfxBlockAlignUp(size, kRgfxBlockPage));
		std::lock_guard<std::mutex> g(mu);
		r = rgfxBlockFree(blocks, cl, offset, now_ns());
	}
	if (r == kRgfxBlockBusy) {
		return kIOReturnBusy;
	}
	if (r != kRgfxBlockOk) {
		return kIOReturnBadArgument;
	}
	want_releases();
	return kIOReturnSuccess;
}

/* the IOSurfaces' shared blocks (surface_block, below) */
struct SurfaceHold {
	Client *client;
	uint32_t asks;
};
struct SurfaceEntry {
	uint64_t pa, length, offset, size, serial;
	std::vector<SurfaceHold> holds;
};
std::vector<SurfaceEntry> surfaces;     /* (mu) */
uint64_t surface_serial;                /* (mu) */
const char kSharedOwner = 0;            /* the shared blocks' owner in the block table */

bool
pin_range(Client *cl, uint64_t offset, uint64_t length, RgfxBlockPin *pin)
{
	std::lock_guard<std::mutex> g(mu);
	if (rgfxBlockPin(blocks, cl, offset, length, pin)) {
		return true;
	}
	/* or a shared block of a surface the client holds (surface_block) */
	for (const SurfaceEntry &e : surfaces) {
		if (offset >= e.offset && offset - e.offset <= e.size && length <= e.size - (offset - e.offset)) {
			for (const SurfaceHold &h : e.holds) {
				if (h.client == cl) {
					return rgfxBlockPinAny(blocks, offset, length, pin);
				}
			}
			return false;
		}
	}
	return false;
}

void
unpin(const RgfxBlockPin &pin)
{
	std::lock_guard<std::mutex> g(mu);
	rgfxBlockUnpin(blocks, pin);
}

void
close_queue(uint64_t obj_id)
{
	RgfxObjectDestroy destroy = {};
	destroy.obj_id = obj_id;
	post(RGFX_CMD_OBJECT_DESTROY, &destroy, sizeof(destroy), nullptr);
}

/* the client's queue obj_id: off its list, unwatched and destroyed; false where it is none of its queues */
bool
destroy_queue_if_tracked(Client *cl, uint64_t obj_id)
{
	bool found = false;
	{
		std::lock_guard<std::mutex> g(mu);
		for (size_t i = 0; i < cl->queues.size(); i++) {
			if (cl->queues[i] == obj_id) {
				cl->queues.erase(cl->queues.begin() + (long)i);
				found = true;
				break;
			}
		}
		for (size_t i = 0; found && i < watched.size(); i++) {
			if (watched[i].client == cl && watched[i].obj_id == obj_id) {
				watched.erase(watched.begin() + (long)i);
				break;
			}
		}
	}
	if (found) {
		close_queue(obj_id);
	}
	return found;
}

int32_t
queue_create(Client *cl, const gsi_gpu_msg &m, gsi_gpu_msg &out, Call &c)
{
	const bool flagged = m.nscalars == 7;
	if ((m.nscalars != 6 && !flagged) || m.out_scalars != (flagged ? 2u : 1u) ||
	    (flagged && m.a[6] > UINT32_MAX)) {
		return kIOReturnBadArgument;
	}
	uint32_t ctx;
	{
		std::lock_guard<std::mutex> g(mu);
		if (!cl->has_context) {
			return kIOReturnBadArgument;
		}
		ctx = cl->context;
		if (!rgfxQueueAdmitted((uint32_t)cl->queues.size())) {
			return kIOReturnNoResources;
		}
	}
	const uint32_t granted = flagged ? rgfxQueueFlagsGranted((uint32_t)m.a[6], feature_word) : 0;
	struct {
		RgfxQueueCreate create;
		RgfxQueueCreateFlags tail;
	} msg = {};
	RgfxQueueCreate &q = msg.create;
	q.obj_id = m.a[0];
	q.submit_offset = m.a[1];
	q.complete_offset = m.a[2];
	q.submit_data_size = (uint32_t)m.a[3];
	q.complete_data_size = (uint32_t)m.a[4];
	q.priority = (uint32_t)m.a[5];
	q.vector = RGFX_CONTROL_VECTOR;
	msg.tail.flags = granted;
	if ((q.obj_id >> RGFX_CONTEXT_OBJ_ID_SHIFT) != ctx) {
		return kIOReturnBadArgument;
	}
	RgfxBlockPin pins[2];
	if (!pin_range(cl, q.submit_offset, RGFX_RING_HEADER_SIZE + (uint64_t)q.submit_data_size, &pins[0])) {
		return kIOReturnBadArgument;
	}
	if (!pin_range(cl, q.complete_offset, RGFX_RING_HEADER_SIZE + (uint64_t)q.complete_data_size, &pins[1])) {
		unpin(pins[0]);
		return kIOReturnBadArgument;
	}
	{
		/* watched before the device has it: no completion comes before the watch */
		std::lock_guard<std::mutex> g(mu);
		watched.push_back({ cl, q.obj_id, q.complete_offset, load64(region + q.complete_offset + kOffProducer),
		    q.submit_offset });
	}
	RgfxComplete answer = {};
	uint32_t length = 0;
	const int32_t r = post_answered(RGFX_CMD_QUEUE_CREATE, &msg, granted ? (uint32_t)sizeof(msg) :
	    (uint32_t)sizeof(q), RGFX_EVT_COMPLETE, &answer, sizeof(answer), &length, nullptr, &c);
	const uint32_t status = r == kIOReturnSuccess && length >= sizeof(answer) ? answer.status :
	    RGFX_STATUS_INVALID_ARGUMENT;
	{
		std::lock_guard<std::mutex> g(mu);
		if (status == RGFX_STATUS_OK) {
			cl->queues.push_back(q.obj_id);
		} else {
			/* (its own, the last: the device refuses a number that a queue of the client's has, and that one's
			 * completions are waited for still) */
			for (size_t i = watched.size(); i-- > 0;) {
				if (watched[i].client == cl && watched[i].obj_id == q.obj_id) {
					watched.erase(watched.begin() + (long)i);
					break;
				}
			}
		}
	}
	unpin(pins[0]);
	unpin(pins[1]);
	out.nscalars = flagged ? 2 : 1;
	out.a[0] = status;
	out.a[1] = granted;
	return kIOReturnSuccess;
}

bool
last_library_chunk(const uint8_t *message, uint64_t size)
{
	RgfxLibraryFromRegion chunk;
	if (size < sizeof(chunk)) {
		return false;
	}
	memcpy(&chunk, message, sizeof(chunk));
	const uint64_t end = chunk.chunk_offset + chunk.byte_length;
	return end < chunk.chunk_offset || end >= chunk.total_length;
}

int32_t
submit(Call &c, Client *cl, const gsi_gpu_msg &m, const uint8_t *in, gsi_gpu_msg &out, uint8_t *outStruct)
{
	const uint64_t flags = m.nscalars >= 1 ? m.a[0] : 0;
	if (m.nscalars > 1 || m.out_scalars != 1 || flags != 0) {
		/* (deferred and shared creates: the kext features this driver does not offer) */
		return kIOReturnBadArgument;
	}
	uint32_t ctx;
	{
		std::lock_guard<std::mutex> g(mu);
		if (!cl->has_context) {
			return kIOReturnBadArgument;
		}
		ctx = cl->context;
	}
	const uint64_t size = m.bytes;
	if (size < kHeader + sizeof(uint64_t) || size % 8 || size > kMessageMax) {
		return kIOReturnBadArgument;
	}
	std::vector<uint8_t> message(in, in + size);
	uint32_t type = 0;
	uint64_t obj_id = 0;
	memcpy(&type, message.data(), sizeof(type));
	memcpy(&obj_id, message.data() + kHeader, sizeof(obj_id));
	if (!rgfxSubmitAdmitted(type) || (obj_id >> RGFX_CONTEXT_OBJ_ID_SHIFT) != ctx) {
		return kIOReturnBadArgument;
	}
	if (rgfxSubmitRoutesQueueDestroy(type) && destroy_queue_if_tracked(cl, obj_id)) {
		out.nscalars = 1;
		out.a[0] = 0;
		return kIOReturnSuccess;
	}
	RgfxRegionSpan spans[kRgfxMaxRegionSpans];
	RgfxBlockPin pins[kRgfxMaxRegionSpans];
	int pinned = 0;
	const int nspans = rgfxRegionSpans(type, message.data(), size, spans);
	if (nspans < 0) {
		return kIOReturnBadArgument;
	}
	int32_t r = kIOReturnSuccess;
	for (int i = 0; i < nspans && r == kIOReturnSuccess; i++) {
		if (pin_range(cl, spans[i].offset, spans[i].length, &pins[pinned])) {
			pinned++;
		} else {
			r = kIOReturnBadArgument;
		}
	}
	uint32_t replyType = 0;
	const bool pipeline = rgfxSubmitIsPipelineCreate(type);
	if (pipeline) {
		replyType = RGFX_EVT_PIPELINE_REFLECTION;
	} else if (type == RGFX_CMD_HEAP_TEXTURE_SIZE_AND_ALIGN) {
		replyType = RGFX_EVT_SIZE_AND_ALIGN;
	} else if (type == RGFX_CMD_SAMPLER_CREATE) {
		replyType = RGFX_EVT_SAMPLER_STATE;
	} else if (type == RGFX_CMD_ICB_CREATE) {
		replyType = RGFX_EVT_ICB_STATE;
	} else if (type == RGFX_CMD_RATE_MAP_CREATE || type == RGFX_CMD_RATE_MAP_RESET) {
		replyType = RGFX_EVT_RATE_MAP_STATE;
	} else if (type == RGFX_CMD_RATE_MAP_QUERY) {
		replyType = RGFX_EVT_RATE_MAP_ANSWER;
	} else if (type == RGFX_CMD_FUNCTION_HANDLE_CREATE || type == RGFX_CMD_FUNCTION_TABLE_CREATE) {
		replyType = RGFX_EVT_FUNCTION_POINTER_STATE;
	} else if (type == RGFX_CMD_LIBRARY_CREATE || type == RGFX_CMD_LIBRARY_LOOKUP ||
	    type == RGFX_CMD_ARGUMENT_LAYOUT || type == RGFX_CMD_DYNAMIC_LIBRARY_CREATE ||
	    type == RGFX_CMD_PAGES_BUFFER_ADDRESS ||
	    (type == RGFX_CMD_LIBRARY_FROM_REGION && last_library_chunk(message.data(), size))) {
		replyType = RGFX_EVT_COMPLETE;
	}
	uint8_t reply[kReplyMax];
	uint32_t replyLength = 0;
	uint64_t seqno = 0;
	const bool checked = r == kIOReturnSuccess;
	if (checked) {
		r = post_answered(type, message.data(), (uint32_t)size, replyType, reply, sizeof(reply), &replyLength,
		    &seqno, &c);
	}
	const bool unanswered = r == kIOReturnAborted;
	const bool posted = checked && (r == kIOReturnSuccess || unanswered);
	bool closedSince;
	{
		std::lock_guard<std::mutex> g(mu);
		closedSince = !cl->has_context || cl->context != ctx;
	}
	if (rgfxSubmitDestroysBehind(type, posted, unanswered, closedSince)) {
		RgfxObjectDestroy destroy = {};
		destroy.obj_id = obj_id;
		post(RGFX_CMD_OBJECT_DESTROY, &destroy, sizeof(destroy), nullptr);
	}
	for (int i = 0; i < pinned; i++) {
		unpin(pins[i]);
	}
	if (r != kIOReturnSuccess) {
		return r;
	}
	out.nscalars = 1;
	out.a[0] = seqno;
	const uint32_t n = replyLength < m.out_bytes ? replyLength : m.out_bytes;
	memcpy(outStruct, reply, n);
	out.bytes = n;
	return kIOReturnSuccess;
}

/*
 * SubmitBatch (kRgfxAccelMethodSubmitBatch, kRgfxKextFeatureSubmitBatch): the messages no one waits for that name no
 * block -- destroys, and the creates of textures, views and buffers at an offset (RgfxSubmitGate.hpp's
 * rgfxSubmitBatchSize) -- back to back in one call, each checked as submit() checks one, all before any is posted,
 * then posted in their order, a queue's destroy routed as submit() routes it; the count out, how many went. The
 * bundle sends them so where the kext takes them: each was a call of its own, a round trip to the kernel and back
 * of 4 to 5 ms on the Galaxy M21 for 60 us of the driver's, and backboardd made a dozen a frame (the textures of
 * CoreAnimation's surfaces and their destroys). The form with a queue's publish after them (three scalars in) is
 * kRgfxKextFeatureQueuePublish's, which this driver does not offer.
 */
int32_t
submit_batch(Client *cl, const gsi_gpu_msg &m, const uint8_t *in, gsi_gpu_msg &out)
{
	uint32_t ctx;
	{
		std::lock_guard<std::mutex> g(mu);
		if (!cl->has_context) {
			return kIOReturnBadArgument;
		}
		ctx = cl->context;
	}
	const uint64_t size = m.bytes;
	if (m.nscalars != 0 || m.out_scalars != 1 || size == 0 || size > kRgfxSubmitBatchBytes) {
		return kIOReturnBadArgument;
	}
	std::vector<uint8_t> messages(in, in + size);
	std::vector<std::pair<uint64_t, uint32_t>> each; /* (offset, size) */
	for (uint64_t at = 0; at < size;) {
		RgfxMsgHeader header;
		uint64_t obj_id = 0;
		if (size - at < kHeader + sizeof(obj_id)) {
			return kIOReturnBadArgument;
		}
		memcpy(&header, messages.data() + at, sizeof(header));
		if (header.size == 0 || header.size != rgfxSubmitBatchSize(header.type) || header.size > size - at ||
		    header.size % 8 || !rgfxSubmitAdmitted(header.type)) {
			return kIOReturnBadArgument;
		}
		memcpy(&obj_id, messages.data() + at + kHeader, sizeof(obj_id));
		if ((obj_id >> RGFX_CONTEXT_OBJ_ID_SHIFT) != ctx) {
			return kIOReturnBadArgument;
		}
		each.emplace_back(at, header.size);
		at += header.size;
	}
	uint64_t done = 0;
	int32_t r = kIOReturnSuccess;
	for (const auto &e : each) {
		uint8_t *msg = messages.data() + e.first;
		uint32_t type;
		uint64_t obj_id;
		memcpy(&type, msg, sizeof(type));
		memcpy(&obj_id, msg + kHeader, sizeof(obj_id));
		if (rgfxSubmitRoutesQueueDestroy(type) && destroy_queue_if_tracked(cl, obj_id)) {
			done++;
			continue;
		}
		r = post(type, msg, e.second, nullptr);
		if (r != kIOReturnSuccess) {
			break;
		}
		done++;
	}
	/* (the creates posted for a context that closed since the check: its close may have gone before them) */
	bool closedSince;
	{
		std::lock_guard<std::mutex> g(mu);
		closedSince = !cl->has_context || cl->context != ctx;
	}
	for (uint64_t i = 0; i < done && closedSince; i++) {
		uint32_t type;
		uint64_t obj_id;
		memcpy(&type, messages.data() + each[i].first, sizeof(type));
		memcpy(&obj_id, messages.data() + each[i].first + kHeader, sizeof(obj_id));
		if (rgfxSubmitDestroysBehind(type, true, false, true)) {
			RgfxObjectDestroy destroy = {};
			destroy.obj_id = obj_id;
			post(RGFX_CMD_OBJECT_DESTROY, &destroy, sizeof(destroy), nullptr);
		}
	}
	out.nscalars = 1;
	out.a[0] = done;
	return done != 0 || r == kIOReturnSuccess ? kIOReturnSuccess : r;
}

int32_t
resource_ids(Client *cl, const gsi_gpu_msg &m, gsi_gpu_msg &out)
{
	if (m.out_scalars != 1 && m.out_scalars != 2) {
		return kIOReturnBadArgument;
	}
	uint32_t ctx;
	RgfxIdGrant g;
	{
		std::lock_guard<std::mutex> l(mu);
		if (!cl->has_context) {
			return kIOReturnBadArgument;
		}
		ctx = cl->context;
		g = rgfxIdChunkGrant(id_owners, feature_word, cl);
	}
	if (g.first < 0) {
		say("context %u: every resource-id chunk is held\n", ctx);
		return kIOReturnNoResources;
	}
	RgfxResourceIdChunk grant = {};
	grant.context = ctx;
	grant.chunk = g.chunk;
	const int32_t r = post(g.type, &grant, sizeof(grant), nullptr);
	if (r != kIOReturnSuccess) {
		std::lock_guard<std::mutex> l(mu);
		rgfxIdChunkGive(id_owners, (uint32_t)g.first, g.units);
		return r;
	}
	out.nscalars = (uint16_t)m.out_scalars;
	out.a[0] = g.firstId;
	out.a[1] = (uint64_t)g.units * RGFX_RESOURCE_ID_SMALL_CHUNK;
	return kIOReturnSuccess;
}

int32_t
wait_completions(Call &c, Client *cl, const gsi_gpu_msg &m, gsi_gpu_msg &out)
{
	if ((m.nscalars != 1 && m.nscalars != 2) || m.out_scalars != 1) {
		return kIOReturnBadArgument;
	}
	int32_t r = kIOReturnSuccess;
	const uint64_t began = now_ns();
	uint32_t passes = 0;
	std::unique_lock<std::mutex> g(mu);
	if (takes_said != nullptr && cl->wait_left != 0) {
		const uint64_t us = (began - cl->wait_left) / 1000;
		cl->away_n++;
		cl->away_sum_us += us;
		cl->away_max_us = us > cl->away_max_us ? us : cl->away_max_us;
		cl->away_over_100ms += us >= 100000;
		if (cl->took_first >= cl->wait_left) {
			const uint64_t start = (cl->took_first - cl->wait_left) / 1000;
			const uint64_t tail = began > cl->took_last ? (began - cl->took_last) / 1000 : 0;
			cl->took_n++;
			cl->start_sum_us += start;
			cl->start_max_us = start > cl->start_max_us ? start : cl->start_max_us;
			cl->tail_sum_us += tail;
			cl->tail_max_us = tail > cl->tail_max_us ? tail : cl->tail_max_us;
		}
		cl->took_first = 0;
	}
	while (cl->completions == m.a[0] && !cl->completions_closed) {
		passes++;
		if (mu_cv.wait_for(g, kAgain, [&] { return cl->completions != m.a[0] || cl->completions_closed; })) {
			break;
		}
		/* (as the kext's: a ring of the client's that holds records it has not taken wakes it, whether or not its
		 * producer moved since the last pass) */
		bool held = false;
		for (const Watched &q : watched) {
			if (q.client == cl) {
				volatile uint8_t *k = region + q.complete_offset;
				held |= load64(k + kOffProducer) != load64(k + kOffConsumer);
			}
		}
		if (held) {
			static std::atomic<int> told;
			if (told.fetch_add(1) < 20) {
				say("%s (%d): a ring holds records it has not taken: woken\n", cl->name, cl->pid);
			}
			cl->completions++;
			break;
		}
		g.unlock();
		const bool on = go_on(c);
		g.lock();
		if (!on) {
			r = kIOReturnAborted;
			break;
		}
	}
	if (cl->completions_closed) {
		r = kIOReturnNotOpen;
	}
	if (takes_said != nullptr && now_ns() - began > 2000000000ull && takes_said->fetch_add(1) < 30) {
		char rings[512];
		int n = 0;
		for (const Watched &q : watched) {
			if (q.client == cl && n < (int)sizeof(rings) - 64) {
				volatile uint8_t *k = region + q.complete_offset;
				n += snprintf(rings + n, sizeof(rings) - n, " 0x%llx %llu/%llu", (unsigned long long)q.complete_offset,
				    (unsigned long long)load64(k + kOffProducer), (unsigned long long)load64(k + kOffConsumer));
			}
		}
		say("%s (%d): a wait of %llu ms, %u passes, asked with %llu, now %llu; its rings:%s\n", cl->name, cl->pid,
		    (unsigned long long)((now_ns() - began) / 1000000), passes, (unsigned long long)m.a[0],
		    (unsigned long long)cl->completions, n != 0 ? rings : " none watched");
	}
	cl->wait_left = now_ns();
	out.nscalars = 1;
	out.a[0] = cl->completions;
	return r;
}

/* --- the IOSurfaces' planes: one shared block each, which every process that holds the surface draws -------- */

/*
 * The copy mode of the kext's surface blocks (RgfxAcceleratorContexts.cpp acquireSurfaceBlock, without the device's
 * SURFACE_PAGES, which this driver does not take): a plane is named by the physical address of its first byte and its
 * length (GSI_GPU_UP_PHYS), and its block -- allocated for it, its bytes the bundle's to copy in (made) -- is in the
 * window of every client that asks for it, each such context told of it (BLOCK_SHARE) before it learns of it, untold
 * (BLOCK_UNSHARE) once its last ask is let go; the last holder's let-go frees the block (BLOCK_RELEASE).
 */
int32_t release_surface_hold(Call &c, Client *cl, uint64_t offset, bool mapped);


void
post_hold(uint32_t type, uint32_t ctx, uint64_t offset, uint64_t size)
{
	RgfxBlockGrant g = {};
	g.context = ctx;
	g.offset = offset;
	g.size = size;
	post(type, &g, sizeof(g), nullptr);
}

int32_t
surface_block(Call &c, Client *cl, const gsi_gpu_msg &m, gsi_gpu_msg &out)
{
	if (m.nscalars != 3) {
		return kIOReturnUnsupported;    /* (in place: SURFACE_PAGES, not taken) */
	}
	if (m.out_scalars != 4 && m.out_scalars != 5) {
		return kIOReturnBadArgument;
	}
	const uint64_t va = m.a[0], length = m.a[1], size = m.a[2];
	/* (the kext's rule for a copy block, RgfxSurfaceBlockShape.hpp: a size of 4 KiB pages, the block's span of whole
	 * block pages) */
	if (length == 0 || length > (256ull << 20) || size < length || size % 4096 != 0 || size > (512ull << 20)) {
		return kIOReturnBadArgument;
	}
	const uint64_t span = rgfxBlockAlignUp(size, kRgfxBlockPage);
	const uint64_t in[2] = { va, length };
	uint64_t pa = 0;
	/* (the first few said, each with its answer; a boot asks for hundreds) */
	static std::atomic<uint32_t> blocks_said{0};
	const uint32_t said = blocks_said.fetch_add(1);
	const bool say_it = said < 16;
	if (say_it) {
		say("surface block: %s (%d) asks for 0x%llx, %llu bytes, block %llu\n", cl->name, cl->pid,
		    (unsigned long long)va, (unsigned long long)length, (unsigned long long)size);
	} else if (said == 16) {
		say("surface block: the ones after the 16th not said\n");
	}
	const int32_t pr = upcall(c, GSI_GPU_UP_PHYS, in, 2, &pa, 1);
	if (say_it || pr != kIOReturnSuccess) {
		say("surface block: physical 0x%llx (0x%x)\n", (unsigned long long)pa, (uint32_t)pr);
	}
	if (pr != kIOReturnSuccess || pa == 0) {
		return kIOReturnBadArgument;
	}
	uint32_t ctx;
	uint64_t offset = 0, serial = 0;
	bool made = false, newHold = false;
	RgfxBlockPin pin = {};
	{
		std::lock_guard<std::mutex> g(mu);
		if (!cl->has_context) {
			return kIOReturnBadArgument;
		}
		ctx = cl->context;
		SurfaceEntry *e = nullptr;
		for (SurfaceEntry &s : surfaces) {
			if (s.pa == pa && s.length == length) {
				e = &s;
				break;
			}
		}
		if (e != nullptr && e->size != size) {
			return kIOReturnBadArgument;
		}
		if (e == nullptr) {
			const RgfxBlockResult br = rgfxBlockAlloc(blocks, &kSharedOwner, ctx, size, kRgfxBlockPage, &offset, &pin,
			    false);
			if (br != kRgfxBlockOk) {
				return br == kRgfxBlockNoSpace ? kIOReturnNoSpace : kIOReturnNoResources;
			}
			surfaces.push_back({ pa, length, offset, size, ++surface_serial, { { cl, 1 } } });
			e = &surfaces.back();
			made = newHold = true;
		} else {
			SurfaceHold *h = nullptr;
			for (SurfaceHold &x : e->holds) {
				if (x.client == cl) {
					h = &x;
				}
			}
			if (h != nullptr) {
				h->asks++;
			} else {
				e->holds.push_back({ cl, 1 });
				newHold = true;
			}
		}
		offset = e->offset;
		serial = e->serial;
	}
	int32_t r = kIOReturnSuccess;
	if (newHold) {
		/* in its window, and the device told, before the process knows of it */
		r = map_span(c, cl, offset, span);
		if (say_it || r != kIOReturnSuccess) {
			say("surface block: 0x%llx mapped (0x%x)%s\n", (unsigned long long)offset, (uint32_t)r, made ? ", made" : "");
		}
		if (r == kIOReturnSuccess) {
			post_hold(RGFX_CMD_BLOCK_SHARE, ctx, offset, size);
		}
	}
	if (made) {
		std::lock_guard<std::mutex> g(mu);
		rgfxBlockUnpin(blocks, pin);
	}
	if (r != kIOReturnSuccess) {
		/* (not held: as if let go at once) */
		release_surface_hold(c, cl, offset, false);
		return r;
	}
	out.nscalars = (uint16_t)m.out_scalars;
	out.a[0] = offset;
	out.a[1] = size;
	out.a[2] = serial;
	out.a[3] = made ? 1 : 0;
	out.a[4] = 0;   /* (not cached) */
	return kIOReturnSuccess;
}

/* one ask of the client's of the shared block at offset let go; where it was the client's last, out of its window
 * (where mapped) and the device told; where the block's last, the block freed */
int32_t
release_surface_hold(Call &c, Client *cl, uint64_t offset, bool mapped)
{
	uint32_t ctx;
	uint64_t size;
	bool last;
	{
		std::lock_guard<std::mutex> g(mu);
		size_t at = surfaces.size();
		for (size_t i = 0; i < surfaces.size(); i++) {
			if (surfaces[i].offset == offset) {
				at = i;
			}
		}
		if (at == surfaces.size()) {
			return kIOReturnNotFound;
		}
		SurfaceEntry &e = surfaces[at];
		size_t h = e.holds.size();
		for (size_t i = 0; i < e.holds.size(); i++) {
			if (e.holds[i].client == cl) {
				h = i;
			}
		}
		if (h == e.holds.size()) {
			return kIOReturnNotFound;
		}
		if (--e.holds[h].asks != 0) {
			return kIOReturnSuccess;
		}
		e.holds.erase(e.holds.begin() + (long)h);
		ctx = cl->context;
		size = e.size;
		last = e.holds.empty();
		if (last) {
			rgfxBlockSetContext(blocks, offset, ctx);
			surfaces.erase(surfaces.begin() + (long)at);
		}
	}
	if (mapped) {
		unmap_span(c, cl, offset, rgfxBlockAlignUp(size, kRgfxBlockPage));
	}
	if (!last) {
		post_hold(RGFX_CMD_BLOCK_UNSHARE, ctx, offset, size);
		return kIOReturnSuccess;
	}
	{
		std::lock_guard<std::mutex> g(mu);
		rgfxBlockFree(blocks, &kSharedOwner, offset, now_ns());
	}
	want_releases();
	return kIOReturnSuccess;
}

/* the client's context let go: its queues, its window, its CONTEXT_CLOSE, then what it held */
void
release_context(Call *c, Client *cl)
{
	std::vector<uint64_t> queues;
	bool had;
	{
		std::unique_lock<std::mutex> g(mu);
		/* (its holds end with its CONTEXT_CLOSE; a block it held last is its own from now, freed with its blocks once
		 * the close is answered, as the device drops it with the context) */
		for (size_t i = 0; i < surfaces.size();) {
			SurfaceEntry &e = surfaces[i];
			for (size_t h = 0; h < e.holds.size();) {
				if (e.holds[h].client == cl) {
					e.holds.erase(e.holds.begin() + (long)h);
				} else {
					h++;
				}
			}
			if (e.holds.empty()) {
				const int64_t at = rgfxBlockIndex(blocks, e.offset);
				if (at >= 0) {
					blocks.blocks[at].owner = cl;
					blocks.blocks[at].context = cl->context;
				}
				surfaces.erase(surfaces.begin() + (long)i);
			} else {
				i++;
			}
		}
		cl->completions_closed = true;
		mu_cv.notify_all();
		had = cl->has_context;
		cl->has_context = false;
		queues.swap(cl->queues);
		for (size_t i = 0; i < watched.size();) {
			if (watched[i].client == cl) {
				watched.erase(watched.begin() + (long)i);
			} else {
				i++;
			}
		}
	}
	if (cl->window != 0 && c != nullptr) {
		const uint64_t in[2] = { cl->window, region_size };
		(void)upcall(*c, GSI_GPU_UP_RELEASE, in, 2, nullptr, 0);
	}
	cl->window = 0;
	if (!had) {
		return;
	}
	for (uint64_t q : queues) {
		close_queue(q);
	}
	RgfxContextClose close = {};
	close.context = cl->context;
	RgfxComplete answer = {};
	uint32_t length = 0;
	const int32_t r = post_answered(RGFX_CMD_CONTEXT_CLOSE, &close, sizeof(close), RGFX_EVT_COMPLETE, &answer,
	    sizeof(answer), &length, nullptr, nullptr);
	const bool closed = r == kIOReturnSuccess && length >= sizeof(answer) && answer.status == RGFX_STATUS_OK;
	std::lock_guard<std::mutex> g(mu);
	if (closed) {
		const uint32_t freed = rgfxBlockFreeOwner(blocks, cl);
		rgfxIdChunksHand(id_owners, RGFX_RESOURCE_ID_SMALL_CHUNKS, cl, nullptr);
		rgfxContextSlotsGive(slots, cl->first_unit, cl->units);
		rgfxContextNumberDrop(numbers, cl->context);
		say("context %u of %s (%d) closed: %u blocks freed\n", cl->context, cl->name, cl->pid, freed);
		rgfxBlockRetryRefused(blocks);
	} else {
		rgfxBlockKeepOwner(blocks, cl);
		rgfxIdChunksHand(id_owners, RGFX_RESOURCE_ID_SMALL_CHUNKS, cl, rgfxBlockNoOwner());
		say("context %u of %s (%d): its close was not answered (0x%x, status %u): what it held is kept for good\n",
		    cl->context, cl->name, cl->pid, r, length >= sizeof(answer) ? answer.status : 0);
	}
}

int32_t
rgfx_call(Call &c, Client *cl, const gsi_gpu_msg &m, const uint8_t *in, gsi_gpu_msg &out, uint8_t *outStruct)
{
	switch (m.selector) {
	case kRgfxAccelMethodDoorbell:
		if (m.nscalars != 1 || m.a[0] > UINT32_MAX || m.a[0] == RGFX_CONTROL_RING_ID) {
			return kIOReturnBadArgument;
		}
		reg_write(RGFX_REG_DOORBELL, (uint32_t)m.a[0]);
		return kIOReturnSuccess;
	case kRgfxAccelMethodFeatures:
		if (m.nscalars != 0 || m.out_scalars != 3) {
			return kIOReturnBadArgument;
		}
		out.nscalars = 3;
		out.a[0] = feature_word;
		out.a[1] = kRgfxKextFeatureSubmitBatch; /* (the kext's own features: of them, submit_batch()) */
		out.a[2] = kRgfxSelectorMap;
		return kIOReturnSuccess;
	case kRgfxAccelMethodDeviceInfo: {
		const uint64_t want = m.out_bytes;
		if (m.nscalars != 0 || m.out_scalars != 0 || m.bytes != 0 ||
		    (want != sizeof(RgfxDeviceInfo) && want != sizeof(RgfxDeviceInfo) + sizeof(RgfxVideoCaps))) {
			return kIOReturnBadArgument;
		}
		memcpy(outStruct, (const void *)(region + RGFX_DEVICE_INFO_OFFSET), want);
		out.bytes = (uint32_t)want;
		return kIOReturnSuccess;
	}
	case kRgfxAccelMethodOpenContext:
		return open_context(c, cl, m, out);
	case kRgfxAccelMethodAlloc: {
		if ((m.nscalars != 2 && m.nscalars != 3) || m.out_scalars != 1) {
			return kIOReturnBadArgument;
		}
		uint64_t offset = 0;
		const int32_t r = alloc_block(c, cl, m.a[0], m.a[1], &offset);
		out.nscalars = 1;
		out.a[0] = offset;
		return r;
	}
	case kRgfxAccelMethodFree:
		if (m.nscalars != 1) {
			return kIOReturnBadArgument;
		}
		return free_block(c, cl, m.a[0]);
	case kRgfxAccelMethodQueueCreate:
		return queue_create(cl, m, out, c);
	case kRgfxAccelMethodQueueDestroy:
		if (m.nscalars != 1) {
			return kIOReturnBadArgument;
		}
		destroy_queue_if_tracked(cl, m.a[0]);
		return kIOReturnSuccess;
	case kRgfxAccelMethodSubmit: {
		if (takes_said == nullptr || m.bytes < sizeof(uint32_t)) {
			return submit(c, cl, m, in, out, outStruct);
		}
		const uint64_t began = now_ns();
		const int32_t r = submit(c, cl, m, in, out, outStruct);
		uint32_t type;
		memcpy(&type, in, sizeof(type));
		std::lock_guard<std::mutex> g(submit_stats_mu);
		auto &e = submit_stats[type];
		e.first++;
		e.second += now_ns() - began;
		return r;
	}
	case kRgfxAccelMethodSubmitBatch:
		return submit_batch(cl, m, in, out);
	case kRgfxAccelMethodResourceIds:
		return resource_ids(cl, m, out);
	case kRgfxAccelMethodWaitCompletions:
		return wait_completions(c, cl, m, out);
	case kRgfxAccelMethodCpuPats:
		return kIOReturnUnsupported;
	case kRgfxAccelMethodSurfaceBlock:
		return surface_block(c, cl, m, out);
	case kRgfxAccelMethodSurfaceBlockRelease:
		if (m.nscalars != 1) {
			return kIOReturnBadArgument;
		}
		return release_surface_hold(c, cl, m.a[0], true);
	case kRgfxAccelMethodSurfaceRetire:
	case kRgfxAccelMethodSurfaceWrites:
		/* (the CPU's locks of the surfaces a command buffer writes wait for nothing yet) */
		return kIOReturnSuccess;
	default:
		/* (pages blocks, surfaces, the pool, Private blocks, shared textures: not yet) */
		return kIOReturnUnsupported;
	}
}

/* --- what is asked: every 10 s, the calls since, by client type and selector, and how many failed ------------- */

constexpr int kKinds = 3, kSelectors = 64;
std::atomic<uint32_t> asked[kKinds][kSelectors], failed[kKinds][kSelectors];

int
kind_of(uint32_t type)
{
	return type == 1 ? 0 : type == kRgfxAccelUserClientType ? 1 : 2;
}

void
count_call(uint32_t type, uint32_t selector, int32_t ret)
{
	const int k = kind_of(type);
	/* (the accelerator's are 0 to 24 and 0x100 on: those from 32) */
	const uint32_t s = selector < 32 ? selector : selector >= 0x100 && selector < 0x100 + 31 ? 32 + selector - 0x100 :
	    kSelectors - 1;
	static std::atomic<int> told;
	/* (a surface block asked for in place is refused by design -- SURFACE_PAGES is not taken, and the bundle copies the
	 * surface instead -- a boot asks hundreds: said, they took the sixty lines that a real failure would need) */
	const bool by_design = ret == kIOReturnUnsupported && type == kRgfxAccelUserClientType &&
	    selector == kRgfxAccelMethodSurfaceBlock;
	if (ret != kIOReturnSuccess && !by_design && told.fetch_add(1) < 60) {
		say("a call failed: type 0x%x selector 0x%x: 0x%x\n", type, selector, (uint32_t)ret);
	}
	asked[k][s].fetch_add(1, std::memory_order_relaxed);
	if (ret != kIOReturnSuccess) {
		failed[k][s].fetch_add(1, std::memory_order_relaxed);
	}
}

/* the call each channel is in, and since when (0: none), for the report of calls that take long */
constexpr int kMaxChannels = 64;
std::atomic<uint64_t> busy_since[kMaxChannels];
std::atomic<uint32_t> busy_what[kMaxChannels];   /* type's kind << 16 | the selector's low bits */
std::atomic<int32_t> busy_pid[kMaxChannels];
std::atomic<int> channel_count;

/*
 * DARWIN_GPUD_TAKES=1: how long each process took to take its completions -- from the moment the device put a record
 * on a queue's completion ring (its producer moved) to the one the process's completion thread took it (its consumer
 * reached it), looked at every 2 ms -- said every 10 s, each process's count, its mean and its longest. A
 * diagnostic: a frame that is late with the GPU done is late here, or after the take, in the process.
 */
void *
takes_main(void *)
{
	struct Ring {
		std::vector<std::pair<uint64_t, uint64_t>> posted;  /* (producer, when it was seen) */
		uint64_t last_producer;
		bool seen;
	};
	struct Took {
		uint64_t count, sum_us, max_us, over_100ms;
	};
	std::map<uint64_t, Ring> rings;         /* by the ring's offset */
	std::map<uint64_t, uint64_t> consumers; /* the last seen, by the ring's offset */
	std::map<std::string, Took> took;       /* by "name[pid]" */
	uint64_t since = now_ns();
	for (;;) {
		struct timespec ms = { 0, 2000000 };
		nanosleep(&ms, nullptr);
		const uint64_t t = now_ns();
		std::vector<std::pair<uint64_t, std::string>> now;
		{
			std::lock_guard<std::mutex> g(mu);
			for (const Watched &q : watched) {
				char who[96];
				snprintf(who, sizeof(who), "%s[%d]", q.client->name, q.client->pid);
				now.emplace_back(q.complete_offset, who);
			}
		}
		for (auto it = rings.begin(); it != rings.end();) {
			bool live = false;
			for (const auto &w : now) {
				live |= w.first == it->first;
			}
			it = live ? std::next(it) : rings.erase(it);
		}
		std::vector<uint64_t> moved;
		for (const auto &w : now) {
			volatile uint8_t *k = region + w.first;
			const uint64_t p = load64(k + kOffProducer), c = load64(k + kOffConsumer);
			auto ci = consumers.find(w.first);
			if (ci != consumers.end() && ci->second != c) {
				moved.push_back(w.first);
			}
			consumers[w.first] = c;
			Ring &r = rings[w.first];
			if (!r.seen) {
				r.seen = true;
				r.last_producer = p;
			}
			if (p != r.last_producer) {
				r.posted.emplace_back(p, t);
				r.last_producer = p;
			}
			while (!r.posted.empty() && c >= r.posted.front().first) {
				const uint64_t us = (t - r.posted.front().second) / 1000;
				if (us >= 2000000 && takes_said->fetch_add(1) < 30) {
					say("%s: ring 0x%llx: record %llu taken %llu ms after it was put there (consumer %llu, producer %llu)\n",
					    w.second.c_str(), (unsigned long long)w.first, (unsigned long long)r.posted.front().first,
					    (unsigned long long)(us / 1000), (unsigned long long)c, (unsigned long long)p);
				}
				Took &k2 = took[w.second];
				k2.count++;
				k2.sum_us += us;
				k2.max_us = us > k2.max_us ? us : k2.max_us;
				k2.over_100ms += us >= 100000;
				r.posted.erase(r.posted.begin());
			}
		}
		if (!moved.empty()) {
			std::lock_guard<std::mutex> g(mu);
			for (const Watched &q : watched) {
				for (uint64_t off : moved) {
					if (q.complete_offset == off) {
						if (q.client->took_first == 0) {
							q.client->took_first = t;
						}
						q.client->took_last = t;
					}
				}
			}
		}
		if (t - since >= 10000000000ull) {
			char line[2048];
			int n = 0;
			for (const auto &e : took) {
				if (n < (int)sizeof(line) - 128) {
					n += snprintf(line + n, sizeof(line) - n, " %s %llu, %llu us each, the longest %llu us, %llu over 100 ms;",
					    e.first.c_str(), (unsigned long long)e.second.count,
					    (unsigned long long)(e.second.sum_us / e.second.count), (unsigned long long)e.second.max_us,
					    (unsigned long long)e.second.over_100ms);
				}
			}
			if (n != 0) {
				say("completions taken in 10 s:%s\n", line);
			}
			n = 0;
			{
				std::lock_guard<std::mutex> g(mu);
				for (const auto &e : clients) {
					Client *cl = e.second;
					if (cl->away_n != 0 && n < (int)sizeof(line) - 128) {
						n += snprintf(line + n, sizeof(line) - n, " %s[%d] %llu, %llu us each, the longest %llu us, %llu over 100 ms;",
						    cl->name, cl->pid, (unsigned long long)cl->away_n,
						    (unsigned long long)(cl->away_sum_us / cl->away_n), (unsigned long long)cl->away_max_us,
						    (unsigned long long)cl->away_over_100ms);
						if (cl->took_n != 0 && n < (int)sizeof(line) - 128) {
							n += snprintf(line + n, sizeof(line) - n, " (of those that took: %llu, %llu us each to the first take, "
							    "the longest %llu us, %llu us from the last to the next wait, the longest %llu us);",
							    (unsigned long long)cl->took_n, (unsigned long long)(cl->start_sum_us / cl->took_n),
							    (unsigned long long)cl->start_max_us, (unsigned long long)(cl->tail_sum_us / cl->took_n),
							    (unsigned long long)cl->tail_max_us);
						}
					}
					cl->away_n = cl->away_sum_us = cl->away_max_us = cl->away_over_100ms = 0;
					cl->took_n = cl->start_sum_us = cl->start_max_us = cl->tail_sum_us = cl->tail_max_us = 0;
				}
			}
			if (n != 0) {
				say("completions' threads away between their waits in 10 s:%s\n", line);
			}
			n = 0;
			{
				std::lock_guard<std::mutex> g(submit_stats_mu);
				for (const auto &e : submit_stats) {
					if (n < (int)sizeof(line) - 64) {
						n += snprintf(line + n, sizeof(line) - n, " 0x%x x%llu %llu us", e.first,
						    (unsigned long long)e.second.first,
						    (unsigned long long)(e.second.second / e.second.first / 1000));
					}
				}
				submit_stats.clear();
			}
			if (n != 0) {
				say("Submit's messages in 10 s (type, count, time each here):%s\n", line);
			}
			took.clear();
			since = t;
		}
	}
	return nullptr;
}

void *
stats_main(void *)
{
	static const char *const names[kKinds] = { "IOGPU", "RGFX", "other" };
	for (;;) {
		sleep(10);
		char line[1024];
		int n = 0;
		for (int k = 0; k < kKinds; k++) {
			for (int s = 0; s < kSelectors; s++) {
				const uint32_t a = asked[k][s].exchange(0), f = failed[k][s].exchange(0);
				if (a != 0 && n < (int)sizeof(line) - 64) {
					n += snprintf(line + n, sizeof(line) - n, " %s/0x%x x%u", names[k], s < 32 ? s : s - 32 + 0x100, a);
					if (f) {
						n += snprintf(line + n, sizeof(line) - n, " (%u failed)", f);
					}
				}
			}
		}
		if (n != 0) {
			say("calls in 10 s:%s\n", line);
		}
		{
			/* ... and whose submissions they were */
			std::lock_guard<std::mutex> g(mu);
			n = 0;
			for (auto &it : clients) {
				const uint32_t a = it.second->submits.exchange(0);
				if (a != 0 && n < (int)sizeof(line) - 96) {
					n += snprintf(line + n, sizeof(line) - n, " %s[%d] x%u", it.second->name, it.second->pid, a);
				}
			}
			if (n != 0) {
				say("submissions in 10 s by:%s\n", line);
			}
		}
		const uint64_t t = now_ns();
		for (int i = 0; i < channel_count.load(); i++) {
			const uint64_t since = busy_since[i].load();
			/* (since may be newer than t: the call began after t was read) */
			if (since != 0 && t > since && t - since > 3000000000ull) {
				const uint32_t w = busy_what[i].load();
				say("channel %d: a call of pid %d in %s/0x%x for %llu ms\n", i, busy_pid[i].load(), names[w >> 16],
				    w & 0xffff, (unsigned long long)((t - since) / 1000000));
				std::lock_guard<std::mutex> g(mu);
				for (const Watched &q : watched) {
					if (q.client->pid != busy_pid[i].load()) {
						continue;
					}
					volatile uint8_t *s = region + q.submit_offset, *k = region + q.complete_offset;
					say("  queue 0x%llx: submit ring %llu/%llu (idle %u), completion ring %llu/%llu (armed %u), "
					    "completions %llu\n", (unsigned long long)q.obj_id, (unsigned long long)load64(s + kOffProducer),
					    (unsigned long long)load64(s + kOffConsumer), load32(s + kOffConsumerIdle),
					    (unsigned long long)load64(k + kOffProducer), (unsigned long long)load64(k + kOffConsumer),
					    load32(k + kOffArmed), (unsigned long long)q.client->completions);
				}
			}
		}
	}
	return nullptr;
}

/* --- the channels ----------------------------------------------------------------------------------------------- */

Client *
find_client(uint64_t id)
{
	auto it = clients.find(id);
	return it == clients.end() ? nullptr : it->second;
}

void *
channel_main(void *arg)
{
	const int fd = (int)(intptr_t)arg;
	const int slot = channel_count.fetch_add(1);
	std::vector<uint8_t> buf(sizeof(gsi_gpu_msg) + GSI_GPU_STRUCT_MAX), outbuf(sizeof(gsi_gpu_msg) + GSI_GPU_STRUCT_MAX);
	for (;;) {
		const ssize_t n = recv(fd, buf.data(), buf.size(), 0);
		if (n == 0 || (n < 0 && errno != EINTR)) {
			return nullptr;         /* (the launcher went) */
		}
		if (n < (ssize_t)sizeof(gsi_gpu_msg)) {
			continue;
		}
		gsi_gpu_msg m;
		memcpy(&m, buf.data(), sizeof(m));
		if (m.magic != GSI_GPU_MAGIC || m.bytes > (size_t)n - sizeof(gsi_gpu_msg) || m.nscalars > GSI_GPU_SCALARS ||
		    m.out_scalars > GSI_GPU_SCALARS || m.out_bytes > GSI_GPU_STRUCT_MAX) {
			say("a malformed message on channel %d (op %u)\n", fd, m.op);
			continue;
		}
		const uint8_t *in = buf.data() + sizeof(gsi_gpu_msg);
		gsi_gpu_msg out = {};
		out.magic = GSI_GPU_MAGIC;
		out.op = GSI_GPU_RETURN;
		out.client = m.client;
		uint8_t *outStruct = outbuf.data() + sizeof(gsi_gpu_msg);
		Call c = { fd, m.pid, false };
		switch (m.op) {
		case GSI_GPU_OPEN: {
			Client *cl = new Client();
			cl->id = m.client;
			cl->type = m.selector;
			cl->pid = m.pid;
			snprintf(cl->name, sizeof(cl->name), "%.*s", (int)(m.bytes < 63 ? m.bytes : 63), (const char *)in);
			{
				std::lock_guard<std::mutex> g(mu);
				clients[cl->id] = cl;
			}
			say("client %llu: type 0x%x opened by %s (%d, stub %lld)\n", (unsigned long long)cl->id, cl->type, cl->name,
			    cl->pid, (long long)m.a[0]);
			out.ret = kIOReturnSuccess;
			break;
		}
		case GSI_GPU_CLOSE: {
			Client *cl;
			{
				std::unique_lock<std::mutex> g(mu);
				cl = find_client(m.client);
				if (cl != nullptr) {
					clients.erase(m.client);
					cl->completions_closed = true;
					mu_cv.notify_all();
					mu_cv.wait(g, [cl] { return cl->calls == 0; });
				}
			}
			if (cl != nullptr) {
				/* (in the task's context where the process closes it; where it died, its window goes with it) */
				release_context(&c, cl);
				delete cl;
			}
			out.ret = kIOReturnSuccess;
			break;
		}
		case GSI_GPU_CALL: {
			Client *cl;
			{
				std::lock_guard<std::mutex> g(mu);
				cl = find_client(m.client);
				if (cl != nullptr) {
					cl->calls++;
				}
			}
			if (cl == nullptr) {
				out.ret = kIOReturnNotOpen;
				break;
			}
			if (slot < kMaxChannels) {
				busy_what[slot] = (uint32_t)kind_of(cl->type) << 16 | (m.selector & 0xffff);
				busy_pid[slot] = m.pid;
				busy_since[slot] = now_ns();
			}
			switch (cl->type) {
			case 1:
				out.ret = iogpu_call(m, out, outStruct);
				break;
			case kRgfxAccelUserClientType:
				out.ret = rgfx_call(c, cl, m, in, out, outStruct);
				break;
			default:
				out.ret = kIOReturnUnsupported;
				break;
			}
			if (slot < kMaxChannels) {
				busy_since[slot] = 0;
			}
			count_call(cl->type, m.selector, out.ret);
			if (cl->type == kRgfxAccelUserClientType && m.selector == kRgfxAccelMethodSubmit) {
				cl->submits.fetch_add(1, std::memory_order_relaxed);
			}
			{
				std::lock_guard<std::mutex> g(mu);
				cl->calls--;
				mu_cv.notify_all();
			}
			break;
		}
		default:
			say("op %u on channel %d?\n", m.op, fd);
			out.ret = kIOReturnUnsupported;
			break;
		}
		if (out.bytes > m.out_bytes) {
			out.bytes = m.out_bytes;
		}
		memcpy(outbuf.data(), &out, sizeof(out));
		if (send(fd, outbuf.data(), sizeof(out) + out.bytes, MSG_NOSIGNAL) < 0) {
			return nullptr;
		}
	}
}

/* --- the start ---------------------------------------------------------------------------------------------- */

/* the region's memfd: the descriptor whose file is the one behind the library's mapping of it */
int
region_fd(const volatile void *at)
{
	char line[512];
	unsigned long lo, hi, ino = 0;
	FILE *maps = fopen("/proc/self/maps", "re");
	if (maps == nullptr) {
		return -1;
	}
	while (fgets(line, sizeof(line), maps) != nullptr) {
		unsigned long off;
		char perms[8], devname[16];
		if (sscanf(line, "%lx-%lx %7s %lx %15s %lu", &lo, &hi, perms, &off, devname, &ino) == 6 &&
		    (unsigned long)at >= lo && (unsigned long)at < hi) {
			break;
		}
		ino = 0;
	}
	fclose(maps);
	if (ino == 0) {
		return -1;
	}
	DIR *d = opendir("/proc/self/fd");
	int found = -1;
	for (struct dirent *e; d != nullptr && (e = readdir(d)) != nullptr;) {
		struct stat st;
		const int fd = atoi(e->d_name);
		if (e->d_name[0] == '.' || fd == dirfd(d)) {
			continue;
		}
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_ino == ino && (uint64_t)st.st_size >= region_size) {
			found = fd;
			break;
		}
	}
	if (d != nullptr) {
		closedir(d);
	}
	return found;
}

void
tell(uint32_t op, uint64_t a0, uint64_t a1, int fd, uint64_t a2 = GSI_GPU_KIND_REIMS)
{
	gsi_gpu_msg m = {};
	m.magic = GSI_GPU_MAGIC;
	m.op = (uint16_t)op;
	m.a[0] = a0;
	m.a[1] = a1;
	m.a[2] = a2;
	struct iovec iov = { &m, sizeof(m) };
	union {
		struct cmsghdr h;
		char buf[CMSG_SPACE(sizeof(int))];
	} cm;
	struct msghdr mh = {};
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	if (fd >= 0) {
		memset(&cm, 0, sizeof(cm));
		mh.msg_control = cm.buf;
		mh.msg_controllen = sizeof(cm.buf);
		struct cmsghdr *h = CMSG_FIRSTHDR(&mh);
		h->cmsg_level = SOL_SOCKET;
		h->cmsg_type = SCM_RIGHTS;
		h->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(h), &fd, sizeof(int));
	}
	if (sendmsg(GSI_GPU_GPUD_SETUP_FD, &mh, MSG_NOSIGNAL) != (ssize_t)sizeof(m)) {
		say("telling the launcher: %s\n", strerror(errno));
	}
}

/* the device from scratch: reset, the features taken, the rings' counters as they stand, ready */
bool
start_device()
{
	reg_write(RGFX_REG_STATUS, RGFX_STATUS_RESET);
	if (reg_read(RGFX_REG_MAGIC) != RGFX_MAGIC || reg_read(RGFX_REG_VERSION) != RGFX_VERSION) {
		say("the device is not reims-graphics of wire %u (magic 0x%x, version %u)\n", RGFX_VERSION,
		    reg_read(RGFX_REG_MAGIC), reg_read(RGFX_REG_VERSION));
		return false;
	}
	const uint64_t offered = ((uint64_t)reg_read(RGFX_REG_FEATURES_HI) << 32) | reg_read(RGFX_REG_FEATURES_LO);
	/*
	 * What this driver carries out of what the kext does: none of the features that need more of it than the calls
	 * above (pages blocks, the pool, Private blocks, deferred surfaces, doorbell pages, the displays' and video's),
	 * only those the bundle carries out alone or that need nothing of a driver.
	 */
	const uint64_t carried = RGFX_FEATURE_SURFACE_ORDER | RGFX_FEATURE_INDIRECT_COMMAND_BUFFERS |
	    RGFX_FEATURE_MANAGED_AT_OFFSET | RGFX_FEATURE_ICB_SLOTS | RGFX_FEATURE_COMMIT_ORDER |
	    RGFX_FEATURE_MANAGED_TEXTURE_SLABS | RGFX_FEATURE_MANAGED_BUFFER_SLABS | RGFX_FEATURE_SMALL_ID_CHUNKS |
	    RGFX_FEATURE_MESH_PIPELINES | RGFX_FEATURE_OPENCL_MODE | RGFX_FEATURE_PRIVATE_RENDER_STATE |
	    RGFX_FEATURE_SCHEDULED_ASK | RGFX_FEATURE_TEXTURE_DID_MODIFY_DATA | RGFX_FEATURE_RATE_MAPS |
	    RGFX_FEATURE_FUNCTION_POINTERS | RGFX_FEATURE_DYNAMIC_LIBRARIES | RGFX_FEATURE_DOORBELL_ASKS |
	    RGFX_FEATURE_UPLOADS_WRITTEN | RGFX_FEATURE_BUFFER_ESCAPED | RGFX_FEATURE_MANAGED_AT_COPY;
	/*
	 * (DARWIN_GPUD_TAKES=1, too: the bundle stamps each command buffer with its times on the guest's clock, which
	 * reims-vgpu's trip line splits the guest's turn by -- its encode and its wait to post; ring 0 holds no offset
	 * between the clocks here, so not the rest)
	 */
	const char *takes = getenv("DARWIN_GPUD_TAKES");
	const uint64_t diagnostic = takes != nullptr && strcmp(takes, "1") == 0 ? RGFX_FEATURE_GUEST_TIMES : 0;
	const uint64_t wanted = offered & (carried | diagnostic);
	reg_write(RGFX_REG_DRIVER_FEATURES_LO, (uint32_t)wanted);
	reg_write(RGFX_REG_DRIVER_FEATURES_HI, (uint32_t)(wanted >> 32));
	const uint64_t took = ((uint64_t)reg_read(RGFX_REG_DRIVER_FEATURES_HI) << 32) |
	    reg_read(RGFX_REG_DRIVER_FEATURES_LO);
	/* (bits 0 to 2 as offered, but SURFACE_PAGES and SURFACE_CACHE, whose calls this driver has not) */
	feature_word = (offered & RGFX_FEATURE_CB_SUBMITTED) | (took & (carried | diagnostic));
	say("features offered 0x%llx, taken 0x%llx; the bundle's word 0x%llx\n", (unsigned long long)offered,
	    (unsigned long long)took, (unsigned long long)feature_word);
	reg_write(RGFX_REG_DRIVER_FEATURES_EXT, 0);
	produced = load64(region + RGFX_CONTROL_SUBMIT_OFFSET + kOffProducer);
	consumed = load64(region + RGFX_CONTROL_COMPLETE_OFFSET + kOffConsumer);
	armed_at = ~0ull;
	reg_write(RGFX_REG_STATUS, RGFX_STATUS_DRIVER_READY);
	{
		std::lock_guard<std::mutex> g(state_mu);
		ready = true;
	}
	/* the blocks: from the contexts' allocations to the cursor's span */
	static RgfxBlock table[kRgfxMaxBlocks];
	blocks = {};
	blocks.blocks = table;
	blocks.capacity = kRgfxMaxBlocks;
	blocks.start = RGFX_CONTEXT_ALLOCATIONS_OFFSET;
	blocks.end = (region_size - RGFX_CURSOR_SPAN) & ~(kRgfxBlockPage - 1);
	RgfxDeviceInfo info;
	memcpy(&info, (const void *)(region + RGFX_DEVICE_INFO_OFFSET), sizeof(info));
	if (info.version == RGFX_DEVICE_INFO_VERSION) {
		max_buffer_length = info.sizes[RGFX_DEVICE_INFO_MAX_BUFFER_LENGTH];
	}
	context_units = rgfxContextUnitsFor(max_buffer_length);
	say("blocks 0x%llx-0x%llx, contexts of %u units (maxBufferLength %llu MiB), device info version %u\n",
	    (unsigned long long)blocks.start, (unsigned long long)blocks.end, context_units,
	    (unsigned long long)(max_buffer_length >> 20), info.version);
	return true;
}

/* the phone's OpenGL ES (gles.cpp), until the launcher goes; or no GPU at all */
[[noreturn]] void
gles_or_fail(int channels)
{
	const int fd = gles_start(channels);
	if (fd < 0) {
		tell(GSI_GPU_FAIL, 0, 0, -1);
		fflush(nullptr);
		_exit(1);
	}
	tell(GSI_GPU_HELLO, gles_region_bytes(), GSI_GPU_GLES_VERSION, fd, GSI_GPU_KIND_GLES);
	char c;
	while (recv(GSI_GPU_GPUD_SETUP_FD, &c, 1, 0) != 0 && errno == EINTR) {
	}
	fflush(nullptr);
	_exit(0);
}

} // namespace

int
main(int argc, char **argv)
{
	if (argc != 7 && argc != 8) {
		fprintf(stderr, "usage: darwin-gpud RAM-FD RAM-PHYS RAM-BYTES CHANNELS PANEL-WIDTH PANEL-HEIGHT [SCANOUT-FD]\n");
		return 2;
	}
	/* the display's memory (gsi_gpu.h): the GPU's for good where it is kgsl's, else of no use here */
	const int scan_fd = argc == 8 ? atoi(argv[7]) : -1;
	const int ram_fd = atoi(argv[1]);
	const uint64_t ram_phys = strtoull(argv[2], nullptr, 0), ram_bytes = strtoull(argv[3], nullptr, 0);
	const int channels = atoi(argv[4]);
	const unsigned width = (unsigned)strtoul(argv[5], nullptr, 0), height = (unsigned)strtoul(argv[6], nullptr, 0);

	void *ram = mmap(nullptr, ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, ram_fd, 0);
	if (ram == MAP_FAILED) {
		say("the machine's memory (%llu bytes): %s\n", (unsigned long long)ram_bytes, strerror(errno));
		tell(GSI_GPU_FAIL, 0, 0, -1);
		return 1;
	}
	/*
	 * DARWIN_GPU=arcturus (gsi/image/start.sh): the phone's Adreno through kgsl, for Arcturus Engine, where kgsl has
	 * it and knows the chip (kgsl.cpp). Else, or where that does not come about, reims-vgpu's device over Vulkan.
	 */
	if (const char *want = getenv("DARWIN_GPU"); want != nullptr && strcmp(want, "arcturus") == 0) {
		const int kfd = kgsl_start(ram_fd, ram, ram_phys, ram_bytes, channels, scan_fd);

		if (kfd >= 0) {
			tell(GSI_GPU_HELLO, 16384, GSI_GPU_KGSL_VERSION, kfd, GSI_GPU_KIND_KGSL);
			char c;
			while (recv(GSI_GPU_GPUD_SETUP_FD, &c, 1, 0) != 0 && errno == EINTR) {
			}
			kgsl_end();
			fflush(nullptr);
			_exit(0);
		}
		say("the phone's Adreno through kgsl is not to be had: reims-vgpu's device over Vulkan\n");
	}
	/*
	 * DARWIN_GPU=mali: the phone's Mali through kbase (kbase.cpp), the Arcturus way: the region memory of the GPU's and
	 * every process's, the job chains the kernel's. Where kbase or the region is not to be had, as if not asked.
	 */
	if (const char *want = getenv("DARWIN_GPU"); want != nullptr && strcmp(want, "mali") == 0) {
		uint64_t region_size = 0;
		const int rfd = kbase_start(ram, ram_phys, ram_bytes, channels, scan_fd, &region_size);

		if (rfd >= 0) {
			tell(GSI_GPU_HELLO, region_size, GSI_GPU_KBASE_VERSION, rfd, GSI_GPU_KIND_KBASE);
			char c;
			while (recv(GSI_GPU_GPUD_SETUP_FD, &c, 1, 0) != 0 && errno == EINTR) {
			}
			kbase_end();
			fflush(nullptr);
			_exit(0);
		}
		say("the phone's Mali through kbase is not to be had: reims-vgpu's device over Vulkan\n");
	}
	if (scan_fd >= 0)
		close(scan_fd);
	/*
	 * DARWIN_GPU=gles: the phone's OpenGL ES whatever its Vulkan is. Otherwise only where reims-vgpu's device is not
	 * to be had (below).
	 */
	const char *want_gpu = getenv("DARWIN_GPU");
	if (want_gpu != nullptr && strcmp(want_gpu, "gles") == 0) {
		gles_or_fail(channels);
	}
	RvgMemoryRange range = {};
	range.physical_address = ram_phys;
	range.physical_length = ram_bytes;
	range.host_address = ram;
	RvgMemoryMap map = { &range, 1 };
	RvgMemoryRangeFile file = { ram_fd, 0, 0 };
	RvgGraphicsCallbacks cb = {};
	cb.struct_size = sizeof(cb);
	cb.raise_interrupt = raise_interrupt;
	RvgGraphicsDeviceConfig cfg = {};
	cfg.struct_size = sizeof(cfg);
	cfg.callbacks = &cb;
	cfg.memory_map = &map;
	cfg.memory_files = &file;
	cfg.guest_arch = RVG_GUEST_ARCH_ARM64_IOS;
	cfg.headless_mode_width = (uint16_t)width;
	cfg.headless_mode_height = (uint16_t)height;
	const uint64_t t0 = now_ns();
	RvgStatus st = rvg_graphics_device_create(&cfg, &dev);
	if (st != RVG_OK) {
		say("no GPU device: %s\n", rvg_status_message(st));
		if (want_gpu == nullptr || strcmp(want_gpu, "reims") != 0) {
			say("the phone's OpenGL ES, then, for CoreAnimation's renderer of it\n");
			gles_or_fail(channels);
		}
		tell(GSI_GPU_FAIL, st, 0, -1);
		return 1;
	}
	region = static_cast<volatile uint8_t *>(rvg_graphics_device_region(dev, &region_size));
	const int rfd = region_fd(region);
	if (rfd < 0 || region_size > GSI_GPU_REGION_MAX) {
		say("the region (%llu MB): %s\n", (unsigned long long)(region_size >> 20),
		    rfd < 0 ? "its memfd was not found" : "too large");
		tell(GSI_GPU_FAIL, 0, 0, -1);
		return 1;
	}
	/* gpud's own view of the region, over the same file: the library's goes when the device is released at the
	 * launcher's end, while the threads here may still look at the rings (the interrupt thread's read of a queue's
	 * ring once fell past it: SIGSEGV) */
	void *own = mmap(nullptr, region_size, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
	if (own != MAP_FAILED) {
		if (memcmp(own, (const void *)region, 64) == 0) {
			region = static_cast<volatile uint8_t *>(own);
		} else {
			munmap(own, region_size);
		}
	}
	if (!start_device()) {
		tell(GSI_GPU_FAIL, 0, 0, -1);
		return 1;
	}
	pthread_t t;
	pthread_create(&t, nullptr, irq_main, nullptr);
	pthread_create(&t, nullptr, release_main, nullptr);
	pthread_create(&t, nullptr, stats_main, nullptr);
	if (const char *takes = getenv("DARWIN_GPUD_TAKES"); takes != nullptr && strcmp(takes, "1") == 0) {
		takes_said = new std::atomic<int>(0);
		pthread_create(&t, nullptr, takes_main, nullptr);
	}
	for (int i = 0; i < channels; i++) {
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		pthread_create(&t, &attr, channel_main, (void *)(intptr_t)(GSI_GPU_GPUD_CHANNEL_FD + i));
		pthread_attr_destroy(&attr);
	}
	say("GPU device made in %llu ms: region %llu MB, %d channels\n", (unsigned long long)((now_ns() - t0) / 1000000),
	    (unsigned long long)(region_size >> 20), channels);
	tell(GSI_GPU_HELLO, region_size, RGFX_VERSION, rfd);
	/* until the launcher goes: its end of the setup socket closes */
	char c;
	while (recv(GSI_GPU_GPUD_SETUP_FD, &c, 1, 0) != 0 && errno == EINTR) {
	}
	rvg_graphics_device_release(dev);
	rvg_quiesce_for_exit(5000);
	/* (not exit(): its destructors would take the globals -- mu among them -- from under the threads here, which run on;
	 * one locked mu after, "FORTIFY: pthread_mutex_lock called on a destroyed mutex", an abort at every machine's end) */
	fflush(nullptr);
	_exit(0);
}
