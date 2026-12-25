/*
 * Darwin GSI: the kernel's end of the GPU's channels (gsi_gpu.h): a call of a process on the accelerator's user
 * clients (iokit/Kernel/GsiGpu.cpp) goes to darwin-gpud on a channel of its own, and the thread sleeps as Darwin's
 * threads do until the answer is there.
 *
 * A thread of Linux's (gsi_clone_thread(), as the input's) waits in epoll on the channels whose threads wait: a
 * thread that is to wait puts its channel in the set itself (EPOLLONESHOT: once, until it waits again), so that
 * thread never waits in Linux, and what arrives marks the channel ready and interrupts the first processor
 * (GSI_IRQ_GPU), whose handler wakes the channel's thread (gsi_gpu_irq()). The thread then reads the message without
 * waiting: an answer, an upcall it carries out and answers, or gpud's question whether to go on waiting.
 */
#include <mach/mach_types.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <string.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <machine/atomic.h>
#include <IOKit/IOReturn.h>

#include "gsi_boot.h"
#include "gsi_cpu.h"
#include "gsi_gpu.h"
#include "gsi_linux.h"

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern boolean_t current_thread_aborted(void);
extern struct gsi_boot gsi_boot_info;

#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_EPOLLIN             0x001
#define LNX_EPOLLERR            0x008
#define LNX_EPOLLHUP            0x010
#define LNX_EPOLLONESHOT        (1u << 30)
#define LNX_EPOLL_CTL_ADD       1
#define LNX_EPOLL_CTL_MOD       3
#define LNX_EPOLL_CLOEXEC       02000000
#define LNX_MSG_PEEK            0x2
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

/* (arm64's layout: packed only on x86-64, so data at 8 and 16 bytes an event) */
struct lnx_epoll_event {
	uint32_t        events;
	uint64_t        data;
};
_Static_assert(sizeof(struct lnx_epoll_event) == 16, "Linux's struct epoll_event on arm64");

enum {
	GSI_GPU_CALL_FREE,      /* no thread's */
	GSI_GPU_CALL_HELD,      /* a thread's, which does not wait */
	GSI_GPU_CALL_WAIT,      /* its thread waits: in the epoll set */
	GSI_GPU_CALL_READY,     /* something came while it waited: its thread is woken */
	GSI_GPU_CALL_DEAD,      /* gpud's end is gone */
};

struct gsi_gpu_channel {
	int32_t                 fd;
	uint32_t                index;
	uint32_t                state;
	struct gsi_gpu_msg *    msg;            /* and GSI_GPU_STRUCT_MAX bytes after it */
	/* (with boot-arg gsi_trapstat: when the call was sent, its answer seen by Linux's thread, the interrupt taken) */
	uint64_t                sent_at, ready_at, irq_at;
};

static struct gsi_gpu_channel umg[GSI_GPU_CHANNELS];
static uint32_t gsi_gpu_count;
static uint64_t gsi_gpu_region;
static uint32_t gsi_gpu_host_kind;              /* GSI_GPU_KIND_* */
static int32_t gsi_gpu_epoll = -1;
static LCK_GRP_DECLARE(gsi_gpu_grp, "gsi_gpu");
static LCK_SPIN_DECLARE(gsi_gpu_lock, &gsi_gpu_grp);
static LCK_MTX_DECLARE(gsi_gpu_init_lock, &gsi_gpu_grp);
static bool gsi_gpu_inited;
static uint32_t gsi_gpu_pool_event;
static uint8_t gsi_gpu_stack[32 * 1024] __attribute__((aligned(16)));
static uint64_t gsi_gpu_calls, gsi_gpu_upcalls, gsi_gpu_agains;
/*
 * (boot-arg gsi_trapstat) Where a call's time goes, in the host's counter's ticks, summed over all calls that waited
 * once: from the call sent to Linux's thread seeing its answer (gpud's own time in it), on to the first processor's
 * interrupt, on to the thread running again. Told at the 256th call, each power of two after and every 4096th, with
 * how the waits spread. The counter read itself, not mach_absolute_time(): Linux's thread is no thread of XNU's, and
 * has no processor's data.
 */
static bool gsi_gpu_timed;
static uint64_t gsi_gpu_t_waited, gsi_gpu_t_answer, gsi_gpu_t_irq, gsi_gpu_t_run, gsi_gpu_t_all;
/* (how the waits to the interrupt and to the thread running spread: under 50 us, 100, 250, 500, 1 ms, 2.5, 5, 10, more) */
#define GSI_GPU_SPREAD  9
static const uint32_t gsi_gpu_spread_us[GSI_GPU_SPREAD - 1] = { 50, 100, 250, 500, 1000, 2500, 5000, 10000 };
static uint64_t gsi_gpu_irq_spread[GSI_GPU_SPREAD], gsi_gpu_run_spread[GSI_GPU_SPREAD];

static void
gsi_gpu_spread(uint64_t *spread, uint64_t ticks, uint64_t hz)
{
	const uint64_t us = hz != 0 ? ticks * 1000000 / hz : 0;
	unsigned b = 0;

	while (b < GSI_GPU_SPREAD - 1 && us >= gsi_gpu_spread_us[b]) {
		b++;
	}
	os_atomic_inc(&spread[b], relaxed);
}

static inline uint64_t
gsi_gpu_now(void)
{
	uint64_t t;

	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
	return t;
}
/* the watch's findings (gsi_gpu_main): an answer epoll did not report, a thread not woken a second after its answer */
static uint32_t gsi_gpu_missed, gsi_gpu_unwoken, gsi_gpu_told_missed, gsi_gpu_told_unwoken;

#define GSI_GPU_BUFFER  (sizeof(struct gsi_gpu_msg) + GSI_GPU_STRUCT_MAX)

uint64_t
gsi_gpu_region_size(void)
{
	return gsi_gpu_region;
}

uint32_t
gsi_gpu_kind(void)
{
	return gsi_gpu_host_kind;
}

struct gsi_gpu_msg *
gsi_gpu_message(struct gsi_gpu_channel *ch)
{
	return ch->msg;
}

struct gsi_gpu_channel *
gsi_gpu_take(void)
{
	for (;;) {
		bool alive = false;

		lck_spin_lock(&gsi_gpu_lock);
		for (uint32_t i = 0; i < gsi_gpu_count; i++) {
			if (umg[i].state == GSI_GPU_CALL_FREE) {
				umg[i].state = GSI_GPU_CALL_HELD;
				lck_spin_unlock(&gsi_gpu_lock);
				return &umg[i];
			}
			alive |= umg[i].state != GSI_GPU_CALL_DEAD;
		}
		if (!alive) {
			lck_spin_unlock(&gsi_gpu_lock);
			return NULL;
		}
		/* (every channel in a call: the next one given back) */
		assert_wait((event_t)&gsi_gpu_pool_event, THREAD_UNINT);
		lck_spin_unlock(&gsi_gpu_lock);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

void
gsi_gpu_give(struct gsi_gpu_channel *ch)
{
	lck_spin_lock(&gsi_gpu_lock);
	if (ch->state != GSI_GPU_CALL_DEAD) {
		ch->state = GSI_GPU_CALL_FREE;
	}
	lck_spin_unlock(&gsi_gpu_lock);
	thread_wakeup_one((event_t)&gsi_gpu_pool_event);
}

static void
gsi_gpu_dead(struct gsi_gpu_channel *ch, const char *why)
{
	lck_spin_lock(&gsi_gpu_lock);
	ch->state = GSI_GPU_CALL_DEAD;
	lck_spin_unlock(&gsi_gpu_lock);
	printf("gsi-gpu: channel %u: %s: gpud is gone\n", ch->index, why);
	thread_wakeup((event_t)&gsi_gpu_pool_event);
}

static bool
gsi_gpu_send(struct gsi_gpu_channel *ch, const void *m, size_t len)
{
	for (;;) {
		long r = gsi_linux_syscall(LNX_sendto, ch->fd, (long)m, (long)len, LNX_MSG_NOSIGNAL, 0, 0);

		if (r == (long)len) {
			return true;
		}
		if (r != -LNX_EINTR) {
			gsi_gpu_dead(ch, "sending");
			return false;
		}
	}
}

/* the channel's next message, sleeping until there is one; its length, or 0 where gpud is gone */
static long
gsi_gpu_receive(struct gsi_gpu_channel *ch, bool *aborted)
{
	for (;;) {
		long n = gsi_linux_syscall(LNX_recvfrom, ch->fd, (long)ch->msg, GSI_GPU_BUFFER, LNX_MSG_DONTWAIT, 0, 0);

		if (n > 0) {
			return n;
		}
		if (n == 0 || (n != -LNX_EAGAIN && n != -LNX_EINTR)) {
			gsi_gpu_dead(ch, "receiving");
			return 0;
		}
		if (n == -LNX_EINTR) {
			continue;
		}
		/* nothing yet: the channel in the waiting set, and the thread asleep until the receiver sees it */
		struct lnx_epoll_event ev = { .events = LNX_EPOLLIN | LNX_EPOLLONESHOT, .data = ch->index };

		os_atomic_store(&ch->state, GSI_GPU_CALL_WAIT, release);
		if (gsi_linux_syscall(LNX_epoll_ctl, gsi_gpu_epoll, LNX_EPOLL_CTL_MOD, ch->fd, (long)&ev, 0, 0) != 0) {
			gsi_gpu_dead(ch, "epoll");
			return 0;
		}
		while (os_atomic_load(&ch->state, acquire) == GSI_GPU_CALL_WAIT) {
			/* (once the thread is aborted -- its process ends -- it waits on uninterrupted: gpud answers soon,
			 * as the next GSI_GPU_AGAIN is answered GSI_GPU_CANCEL) */
			assert_wait((event_t)ch, *aborted ? THREAD_UNINT : THREAD_ABORTSAFE);
			if (os_atomic_load(&ch->state, acquire) != GSI_GPU_CALL_WAIT) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				break;
			}
			if (thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED) {
				*aborted = true;
			}
		}
		if (gsi_gpu_timed && ch->sent_at != 0 && ch->ready_at > ch->sent_at && ch->irq_at >= ch->ready_at) {
			const uint64_t now = gsi_gpu_now();

			os_atomic_add(&gsi_gpu_t_answer, ch->ready_at - ch->sent_at, relaxed);
			os_atomic_add(&gsi_gpu_t_irq, ch->irq_at - ch->ready_at, relaxed);
			os_atomic_add(&gsi_gpu_t_run, now - ch->irq_at, relaxed);
			os_atomic_add(&gsi_gpu_t_all, now - ch->sent_at, relaxed);
			const uint64_t n = os_atomic_inc(&gsi_gpu_t_waited, relaxed);
			uint64_t hz;
			__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(hz));
			gsi_gpu_spread(gsi_gpu_irq_spread, ch->irq_at - ch->ready_at, hz);
			gsi_gpu_spread(gsi_gpu_run_spread, now - ch->irq_at, hz);
			if (((n >= 256 && (n & (n - 1)) == 0) || n % 4096 == 0) && hz != 0) {
				/* (microseconds each: ticks * 1000000 / hz / n, in that order for the precision, no overflow at
				 * these sums; at the 256th call and each power of two after, and every 4096th) */
				printf("gsi-gpu: %llu calls waited: %llu us each to gpud's answer, then %llu us to the interrupt, %llu us "
				    "to the thread running; %llu us in all\n", n,
				    os_atomic_load(&gsi_gpu_t_answer, relaxed) / n * 1000000 / hz,
				    os_atomic_load(&gsi_gpu_t_irq, relaxed) / n * 1000000 / hz,
				    os_atomic_load(&gsi_gpu_t_run, relaxed) / n * 1000000 / hz,
				    os_atomic_load(&gsi_gpu_t_all, relaxed) / n * 1000000 / hz);
				printf("gsi-gpu: to the interrupt, under 50 us/100/250/500/1 ms/2.5/5/10/longer: %llu %llu %llu %llu %llu "
				    "%llu %llu %llu %llu; to the thread running: %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
				    gsi_gpu_irq_spread[0], gsi_gpu_irq_spread[1], gsi_gpu_irq_spread[2], gsi_gpu_irq_spread[3], gsi_gpu_irq_spread[4],
				    gsi_gpu_irq_spread[5], gsi_gpu_irq_spread[6], gsi_gpu_irq_spread[7], gsi_gpu_irq_spread[8], gsi_gpu_run_spread[0],
				    gsi_gpu_run_spread[1], gsi_gpu_run_spread[2], gsi_gpu_run_spread[3], gsi_gpu_run_spread[4], gsi_gpu_run_spread[5],
				    gsi_gpu_run_spread[6], gsi_gpu_run_spread[7], gsi_gpu_run_spread[8]);
			}
		}
		ch->sent_at = 0;
		lck_spin_lock(&gsi_gpu_lock);
		if (ch->state == GSI_GPU_CALL_READY) {
			ch->state = GSI_GPU_CALL_HELD;
		}
		lck_spin_unlock(&gsi_gpu_lock);
	}
}

static void gsi_gpu_report(void);

int32_t
gsi_gpu_exchange(struct gsi_gpu_channel *ch, gsi_gpu_upcall_t up, void *ctx)
{
	struct gsi_gpu_msg *m = ch->msg;
	bool aborted = false;

	if (ch->state == GSI_GPU_CALL_DEAD) {
		return kIOReturnNotReady;
	}
	m->magic = GSI_GPU_MAGIC;
	ch->sent_at = gsi_gpu_timed ? gsi_gpu_now() : 0;
	ch->ready_at = ch->irq_at = 0;
	if (m->bytes > GSI_GPU_STRUCT_MAX || !gsi_gpu_send(ch, m, sizeof(*m) + m->bytes)) {
		return m->bytes > GSI_GPU_STRUCT_MAX ? kIOReturnBadArgument : kIOReturnNotReady;
	}
	os_atomic_inc(&gsi_gpu_calls, relaxed);
	gsi_gpu_report();
	for (;;) {
		long n = gsi_gpu_receive(ch, &aborted);

		if (n == 0) {
			return kIOReturnNotReady;
		}
		if (n < (long)sizeof(*m) || m->magic != GSI_GPU_MAGIC || m->bytes > (uint64_t)n - sizeof(*m)) {
			printf("gsi-gpu: channel %u: a malformed message (%ld bytes)\n", ch->index, n);
			continue;
		}
		switch (m->op) {
		case GSI_GPU_RETURN:
			return kIOReturnSuccess;
		case GSI_GPU_AGAIN: {
			struct gsi_gpu_msg a = { .magic = GSI_GPU_MAGIC };

			os_atomic_inc(&gsi_gpu_agains, relaxed);
			a.op = aborted || current_thread_aborted() ? GSI_GPU_CANCEL : GSI_GPU_GO_ON;
			if (!gsi_gpu_send(ch, &a, sizeof(a))) {
				return kIOReturnNotReady;
			}
			break;
		}
		case GSI_GPU_UPCALL: {
			struct gsi_gpu_msg a = { .magic = GSI_GPU_MAGIC, .op = GSI_GPU_UPRET };
			uint64_t in[GSI_GPU_SCALARS];
			const uint32_t nin = m->nscalars < GSI_GPU_SCALARS ? m->nscalars : GSI_GPU_SCALARS;

			os_atomic_inc(&gsi_gpu_upcalls, relaxed);
			memcpy(in, m->a, sizeof(in));
			a.ret = up != NULL ? up(ctx, m->selector, in, nin, a.a) : kIOReturnUnsupported;
			if (!gsi_gpu_send(ch, &a, sizeof(a))) {
				return kIOReturnNotReady;
			}
			break;
		}
		default:
			printf("gsi-gpu: channel %u: op %u?\n", ch->index, m->op);
			break;
		}
	}
}


/* (the first processor's interrupt, gsi_cpu.c gsi_irq_handler()): every thread whose channel has something */
void
gsi_gpu_irq(void)
{
	for (uint32_t i = 0; i < gsi_gpu_count; i++) {
		if (os_atomic_load(&umg[i].state, acquire) == GSI_GPU_CALL_READY) {
			if (gsi_gpu_timed && umg[i].irq_at == 0) {
				umg[i].irq_at = gsi_gpu_now();
			}
			thread_wakeup((event_t)&umg[i]);
		}
	}
}

/* the watch's findings, told from a thread's call (never from the interrupt: no console there) */
static void
gsi_gpu_report(void)
{
	const uint32_t missed = os_atomic_load(&gsi_gpu_missed, relaxed), unwoken = os_atomic_load(&gsi_gpu_unwoken, relaxed);
	uint32_t told = os_atomic_load(&gsi_gpu_told_missed, relaxed);

	if ((missed != told || unwoken != os_atomic_load(&gsi_gpu_told_unwoken, relaxed)) && missed + unwoken < 64 &&
	    os_atomic_cmpxchg(&gsi_gpu_told_missed, told, missed, relaxed)) {
		os_atomic_store(&gsi_gpu_told_unwoken, unwoken, relaxed);
		printf("gsi-gpu: the watch found %u answers epoll did not report, %u threads not woken a second on\n", missed,
		    unwoken);
	}
}

/* (Linux's thread) */
static void
gsi_gpu_main(__unused void *arg)
{
	uint64_t all = ~0ULL;
	struct lnx_epoll_event ev[GSI_GPU_CHANNELS];

	gsi_linux_syscall(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, (long)&all, 0, 8, 0, 0);
	for (;;) {
		long n = gsi_linux_syscall(LNX_epoll_pwait, gsi_gpu_epoll, (long)ev, GSI_GPU_CHANNELS, 1000, 0, 8);
		bool any = false;

		if (n == 0) {
			/* (a second with nothing: the watch, which wakes again what is waiting with an answer there) */
			static bool ready_before[GSI_GPU_CHANNELS];

			for (uint32_t i = 0; i < gsi_gpu_count; i++) {
				const uint32_t s = os_atomic_load(&umg[i].state, acquire);
				uint8_t b;

				if (s == GSI_GPU_CALL_READY) {
					if (ready_before[i]) {
						os_atomic_inc(&gsi_gpu_unwoken, relaxed);
						any = true;
					}
					ready_before[i] = true;
					continue;
				}
				ready_before[i] = false;
				uint32_t waiting = GSI_GPU_CALL_WAIT;
				if (s == GSI_GPU_CALL_WAIT &&
				    gsi_linux_syscall(LNX_recvfrom, umg[i].fd, (long)&b, 1, LNX_MSG_DONTWAIT | LNX_MSG_PEEK, 0, 0) > 0 &&
				    os_atomic_cmpxchgv(&umg[i].state, waiting, GSI_GPU_CALL_READY, &waiting, acq_rel)) {
					os_atomic_inc(&gsi_gpu_missed, relaxed);
					any = true;
				}
			}
		}

		for (long k = 0; k < n; k++) {
			const uint64_t i = ev[k].data;
			uint32_t waiting = GSI_GPU_CALL_WAIT;

			if (i < gsi_gpu_count && gsi_gpu_timed) {
				umg[i].ready_at = gsi_gpu_now();
			}
			if (i < gsi_gpu_count &&
			    os_atomic_cmpxchgv(&umg[i].state, waiting, GSI_GPU_CALL_READY, &waiting, acq_rel)) {
				any = true;
			}
		}
		if (any) {
			gsi_cpu_raise_master(GSI_IRQ_GPU);
		}
	}
}

static bool
gsi_gpu_prop(DTEntry node, const char *name, uint64_t *v)
{
	void const *value;
	unsigned int size;

	if (SecureDTGetProperty(node, name, &value, &size) != kSuccess) {
		return false;
	}
	if (size == 4) {
		*v = *(const uint32_t *)value;
	} else if (size == 8) {
		*v = *(const uint64_t *)value;
	} else {
		return false;
	}
	return true;
}

/* once, by whichever asks first: the accelerator's start (IOKit's matching) or the drivers' (bsd_init()) */
static void gsi_gpu_init_locked(void);

void
darwin_gsi_gpu_init(void)
{
	lck_mtx_lock(&gsi_gpu_init_lock);
	if (!gsi_gpu_inited) {
		gsi_gpu_inited = true;
		gsi_gpu_init_locked();
	}
	lck_mtx_unlock(&gsi_gpu_init_lock);
}

static void
gsi_gpu_init_locked(void)
{
	DTEntry node;
	uint64_t first = 0, count = 0, size = 0, phys = 0, kind = GSI_GPU_KIND_REIMS;
	uint32_t trapstat = 0;

	gsi_gpu_timed = PE_parse_boot_argn("gsi_trapstat", &trapstat, sizeof(trapstat)) && trapstat != 0;
	if (SecureDTLookupEntry(NULL, "/gsi-gpu", &node) != kSuccess) {
		printf("gsi-gpu: the launcher started no GPU\n");
		return;
	}
	if (!gsi_gpu_prop(node, "channel-fd", &first) || !gsi_gpu_prop(node, "channels", &count) ||
	    !gsi_gpu_prop(node, "region-size", &size) || !gsi_gpu_prop(node, "region-phys", &phys) ||
	    count == 0 || count > GSI_GPU_CHANNELS || phys != gsi_boot_info.gpu_phys || size != gsi_boot_info.gpu_size) {
		printf("gsi-gpu: /gsi-gpu is not as the launcher's boot info says: no GPU\n");
		return;
	}
	gsi_gpu_epoll = (int32_t)gsi_linux_syscall(LNX_epoll_create1, LNX_EPOLL_CLOEXEC, 0, 0, 0, 0, 0);
	if (gsi_gpu_epoll < 0) {
		printf("gsi-gpu: epoll_create1: %d: no GPU\n", -gsi_gpu_epoll);
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		/* (in the set from the start, asleep: EPOLLONESHOT with nothing asked) */
		struct lnx_epoll_event ev = { .events = LNX_EPOLLONESHOT, .data = i };

		umg[i].fd = (int32_t)(first + i);
		umg[i].index = i;
		umg[i].msg = kalloc_data(GSI_GPU_BUFFER, Z_WAITOK | Z_ZERO);
		umg[i].state = GSI_GPU_CALL_FREE;
		if (umg[i].msg == NULL ||
		    gsi_linux_syscall(LNX_epoll_ctl, gsi_gpu_epoll, LNX_EPOLL_CTL_ADD, umg[i].fd, (long)&ev, 0, 0) != 0) {
			printf("gsi-gpu: channel %u (descriptor %d) cannot be used\n", i, umg[i].fd);
			umg[i].state = GSI_GPU_CALL_DEAD;
		}
	}
	gsi_gpu_count = (uint32_t)count;
	if (gsi_clone_thread(gsi_gpu_stack + sizeof(gsi_gpu_stack), gsi_gpu_main, NULL) < 0) {
		printf("gsi-gpu: the receiving thread did not start: no GPU\n");
		gsi_gpu_count = 0;
		return;
	}
	(void)gsi_gpu_prop(node, "kind", &kind);
	gsi_gpu_host_kind = (uint32_t)kind;
	gsi_gpu_region = size;
	printf("gsi-gpu: darwin-gpud's GPU (%s): region %llu KB at 0x%llx, %u channels from descriptor %llu\n",
	    kind == GSI_GPU_KIND_KGSL ? "the phone's Adreno through kgsl" : kind == GSI_GPU_KIND_GLES ? "the phone's OpenGL ES" :
	    kind == GSI_GPU_KIND_KBASE ? "the phone's Mali through kbase" :
	    kind == GSI_GPU_KIND_VULKAN ? "the phone's Vulkan driver" :
	    "reims-vgpu's", size >> 10, phys, gsi_gpu_count, first);
}
