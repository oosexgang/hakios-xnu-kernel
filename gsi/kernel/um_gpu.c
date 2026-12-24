/*
 * Darwin arch/um: the kernel's end of the GPU's channels (um_gpu.h): a call of a process on the accelerator's user
 * clients (iokit/Kernel/UmGpu.cpp) goes to darwin-gpud on a channel of its own, and the thread sleeps as Darwin's
 * threads do until the answer is there.
 *
 * A thread of Linux's (um_clone_thread(), as the input's) waits in epoll on the channels whose threads wait: a
 * thread that is to wait puts its channel in the set itself (EPOLLONESHOT: once, until it waits again), so that
 * thread never waits in Linux, and what arrives marks the channel ready and interrupts the first processor
 * (UM_IRQ_GPU), whose handler wakes the channel's thread (um_gpu_irq()). The thread then reads the message without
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

#include "um_boot.h"
#include "um_cpu.h"
#include "um_gpu.h"
#include "um_linux.h"

extern long um_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern boolean_t current_thread_aborted(void);
extern struct um_boot um_boot_info;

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
	UMGC_FREE,              /* no thread's */
	UMGC_HELD,              /* a thread's, which does not wait */
	UMGC_WAIT,              /* its thread waits: in the epoll set */
	UMGC_READY,             /* something came while it waited: its thread is woken */
	UMGC_DEAD,              /* gpud's end is gone */
};

struct um_gpu_channel {
	int32_t                 fd;
	uint32_t                index;
	uint32_t                state;
	struct umg_msg *        msg;            /* and UMG_STRUCT_MAX bytes after it */
	/* (with boot-arg um_trapstat: when the call was sent, its answer seen by Linux's thread, the interrupt taken) */
	uint64_t                sent_at, ready_at, irq_at;
};

static struct um_gpu_channel umg[UMG_CHANNELS];
static uint32_t umg_count;
static uint64_t umg_region;
static uint32_t umg_kind;                       /* UMG_KIND_* */
static int32_t umg_epoll = -1;
static LCK_GRP_DECLARE(umg_grp, "um_gpu");
static LCK_SPIN_DECLARE(umg_lock, &umg_grp);
static LCK_MTX_DECLARE(umg_init_lock, &umg_grp);
static bool umg_inited;
static uint32_t umg_pool_event;
static uint8_t umg_stack[32 * 1024] __attribute__((aligned(16)));
static uint64_t umg_calls, umg_upcalls, umg_agains;
/*
 * (boot-arg um_trapstat) Where a call's time goes, in the host's counter's ticks, summed over all calls that waited
 * once: from the call sent to Linux's thread seeing its answer (gpud's own time in it), on to the first processor's
 * interrupt, on to the thread running again. Told at the 256th call, each power of two after and every 4096th, with
 * how the waits spread. The counter read itself, not mach_absolute_time(): Linux's thread is no thread of XNU's, and
 * has no processor's data.
 */
static bool umg_timed;
static uint64_t umg_t_waited, umg_t_answer, umg_t_irq, umg_t_run, umg_t_all;
/* (how the waits to the interrupt and to the thread running spread: under 50 us, 100, 250, 500, 1 ms, 2.5, 5, 10, more) */
#define UMG_SPREAD      9
static const uint32_t umg_spread_us[UMG_SPREAD - 1] = { 50, 100, 250, 500, 1000, 2500, 5000, 10000 };
static uint64_t umg_irq_spread[UMG_SPREAD], umg_run_spread[UMG_SPREAD];

static void
umg_spread(uint64_t *spread, uint64_t ticks, uint64_t hz)
{
	const uint64_t us = hz != 0 ? ticks * 1000000 / hz : 0;
	unsigned b = 0;

	while (b < UMG_SPREAD - 1 && us >= umg_spread_us[b]) {
		b++;
	}
	os_atomic_inc(&spread[b], relaxed);
}

static inline uint64_t
umg_now(void)
{
	uint64_t t;

	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
	return t;
}
/* the watch's findings (umg_main): an answer epoll did not report, a thread not woken a second after its answer */
static uint32_t umg_missed, umg_unwoken, umg_told_missed, umg_told_unwoken;

#define UMG_BUFFER      (sizeof(struct umg_msg) + UMG_STRUCT_MAX)

uint64_t
um_gpu_region_size(void)
{
	return umg_region;
}

uint32_t
um_gpu_kind(void)
{
	return umg_kind;
}

struct umg_msg *
um_gpu_message(struct um_gpu_channel *ch)
{
	return ch->msg;
}

struct um_gpu_channel *
um_gpu_take(void)
{
	for (;;) {
		bool alive = false;

		lck_spin_lock(&umg_lock);
		for (uint32_t i = 0; i < umg_count; i++) {
			if (umg[i].state == UMGC_FREE) {
				umg[i].state = UMGC_HELD;
				lck_spin_unlock(&umg_lock);
				return &umg[i];
			}
			alive |= umg[i].state != UMGC_DEAD;
		}
		if (!alive) {
			lck_spin_unlock(&umg_lock);
			return NULL;
		}
		/* (every channel in a call: the next one given back) */
		assert_wait((event_t)&umg_pool_event, THREAD_UNINT);
		lck_spin_unlock(&umg_lock);
		thread_block(THREAD_CONTINUE_NULL);
	}
}

void
um_gpu_give(struct um_gpu_channel *ch)
{
	lck_spin_lock(&umg_lock);
	if (ch->state != UMGC_DEAD) {
		ch->state = UMGC_FREE;
	}
	lck_spin_unlock(&umg_lock);
	thread_wakeup_one((event_t)&umg_pool_event);
}

static void
umg_dead(struct um_gpu_channel *ch, const char *why)
{
	lck_spin_lock(&umg_lock);
	ch->state = UMGC_DEAD;
	lck_spin_unlock(&umg_lock);
	printf("um-gpu: channel %u: %s: gpud is gone\n", ch->index, why);
	thread_wakeup((event_t)&umg_pool_event);
}

static bool
umg_send(struct um_gpu_channel *ch, const void *m, size_t len)
{
	for (;;) {
		long r = um_linux_syscall(LNX_sendto, ch->fd, (long)m, (long)len, LNX_MSG_NOSIGNAL, 0, 0);

		if (r == (long)len) {
			return true;
		}
		if (r != -LNX_EINTR) {
			umg_dead(ch, "sending");
			return false;
		}
	}
}

/* the channel's next message, sleeping until there is one; its length, or 0 where gpud is gone */
static long
umg_receive(struct um_gpu_channel *ch, bool *aborted)
{
	for (;;) {
		long n = um_linux_syscall(LNX_recvfrom, ch->fd, (long)ch->msg, UMG_BUFFER, LNX_MSG_DONTWAIT, 0, 0);

		if (n > 0) {
			return n;
		}
		if (n == 0 || (n != -LNX_EAGAIN && n != -LNX_EINTR)) {
			umg_dead(ch, "receiving");
			return 0;
		}
		if (n == -LNX_EINTR) {
			continue;
		}
		/* nothing yet: the channel in the waiting set, and the thread asleep until the receiver sees it */
		struct lnx_epoll_event ev = { .events = LNX_EPOLLIN | LNX_EPOLLONESHOT, .data = ch->index };

		os_atomic_store(&ch->state, UMGC_WAIT, release);
		if (um_linux_syscall(LNX_epoll_ctl, umg_epoll, LNX_EPOLL_CTL_MOD, ch->fd, (long)&ev, 0, 0) != 0) {
			umg_dead(ch, "epoll");
			return 0;
		}
		while (os_atomic_load(&ch->state, acquire) == UMGC_WAIT) {
			/* (once the thread is aborted -- its process ends -- it waits on uninterrupted: gpud answers soon,
			 * as the next UMG_AGAIN is answered UMG_CANCEL) */
			assert_wait((event_t)ch, *aborted ? THREAD_UNINT : THREAD_ABORTSAFE);
			if (os_atomic_load(&ch->state, acquire) != UMGC_WAIT) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				break;
			}
			if (thread_block(THREAD_CONTINUE_NULL) == THREAD_INTERRUPTED) {
				*aborted = true;
			}
		}
		if (umg_timed && ch->sent_at != 0 && ch->ready_at > ch->sent_at && ch->irq_at >= ch->ready_at) {
			const uint64_t now = umg_now();

			os_atomic_add(&umg_t_answer, ch->ready_at - ch->sent_at, relaxed);
			os_atomic_add(&umg_t_irq, ch->irq_at - ch->ready_at, relaxed);
			os_atomic_add(&umg_t_run, now - ch->irq_at, relaxed);
			os_atomic_add(&umg_t_all, now - ch->sent_at, relaxed);
			const uint64_t n = os_atomic_inc(&umg_t_waited, relaxed);
			uint64_t hz;
			__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(hz));
			umg_spread(umg_irq_spread, ch->irq_at - ch->ready_at, hz);
			umg_spread(umg_run_spread, now - ch->irq_at, hz);
			if (((n >= 256 && (n & (n - 1)) == 0) || n % 4096 == 0) && hz != 0) {
				/* (microseconds each: ticks * 1000000 / hz / n, in that order for the precision, no overflow at
				 * these sums; at the 256th call and each power of two after, and every 4096th) */
				printf("um-gpu: %llu calls waited: %llu us each to gpud's answer, then %llu us to the interrupt, %llu us "
				    "to the thread running; %llu us in all\n", n,
				    os_atomic_load(&umg_t_answer, relaxed) / n * 1000000 / hz,
				    os_atomic_load(&umg_t_irq, relaxed) / n * 1000000 / hz,
				    os_atomic_load(&umg_t_run, relaxed) / n * 1000000 / hz,
				    os_atomic_load(&umg_t_all, relaxed) / n * 1000000 / hz);
				printf("um-gpu: to the interrupt, under 50 us/100/250/500/1 ms/2.5/5/10/longer: %llu %llu %llu %llu %llu "
				    "%llu %llu %llu %llu; to the thread running: %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
				    umg_irq_spread[0], umg_irq_spread[1], umg_irq_spread[2], umg_irq_spread[3], umg_irq_spread[4],
				    umg_irq_spread[5], umg_irq_spread[6], umg_irq_spread[7], umg_irq_spread[8], umg_run_spread[0],
				    umg_run_spread[1], umg_run_spread[2], umg_run_spread[3], umg_run_spread[4], umg_run_spread[5],
				    umg_run_spread[6], umg_run_spread[7], umg_run_spread[8]);
			}
		}
		ch->sent_at = 0;
		lck_spin_lock(&umg_lock);
		if (ch->state == UMGC_READY) {
			ch->state = UMGC_HELD;
		}
		lck_spin_unlock(&umg_lock);
	}
}

static void umg_report(void);

int32_t
um_gpu_exchange(struct um_gpu_channel *ch, um_gpu_upcall_t up, void *ctx)
{
	struct umg_msg *m = ch->msg;
	bool aborted = false;

	if (ch->state == UMGC_DEAD) {
		return kIOReturnNotReady;
	}
	m->magic = UMG_MAGIC;
	ch->sent_at = umg_timed ? umg_now() : 0;
	ch->ready_at = ch->irq_at = 0;
	if (m->bytes > UMG_STRUCT_MAX || !umg_send(ch, m, sizeof(*m) + m->bytes)) {
		return m->bytes > UMG_STRUCT_MAX ? kIOReturnBadArgument : kIOReturnNotReady;
	}
	os_atomic_inc(&umg_calls, relaxed);
	umg_report();
	for (;;) {
		long n = umg_receive(ch, &aborted);

		if (n == 0) {
			return kIOReturnNotReady;
		}
		if (n < (long)sizeof(*m) || m->magic != UMG_MAGIC || m->bytes > (uint64_t)n - sizeof(*m)) {
			printf("um-gpu: channel %u: a malformed message (%ld bytes)\n", ch->index, n);
			continue;
		}
		switch (m->op) {
		case UMG_RETURN:
			return kIOReturnSuccess;
		case UMG_AGAIN: {
			struct umg_msg a = { .magic = UMG_MAGIC };

			os_atomic_inc(&umg_agains, relaxed);
			a.op = aborted || current_thread_aborted() ? UMG_CANCEL : UMG_GO_ON;
			if (!umg_send(ch, &a, sizeof(a))) {
				return kIOReturnNotReady;
			}
			break;
		}
		case UMG_UPCALL: {
			struct umg_msg a = { .magic = UMG_MAGIC, .op = UMG_UPRET };
			uint64_t in[UMG_SCALARS];
			const uint32_t nin = m->nscalars < UMG_SCALARS ? m->nscalars : UMG_SCALARS;

			os_atomic_inc(&umg_upcalls, relaxed);
			memcpy(in, m->a, sizeof(in));
			a.ret = up != NULL ? up(ctx, m->selector, in, nin, a.a) : kIOReturnUnsupported;
			if (!umg_send(ch, &a, sizeof(a))) {
				return kIOReturnNotReady;
			}
			break;
		}
		default:
			printf("um-gpu: channel %u: op %u?\n", ch->index, m->op);
			break;
		}
	}
}


/* (the first processor's interrupt, um_cpu.c um_irq_handler()): every thread whose channel has something */
void
um_gpu_irq(void)
{
	for (uint32_t i = 0; i < umg_count; i++) {
		if (os_atomic_load(&umg[i].state, acquire) == UMGC_READY) {
			if (umg_timed && umg[i].irq_at == 0) {
				umg[i].irq_at = umg_now();
			}
			thread_wakeup((event_t)&umg[i]);
		}
	}
}

/* the watch's findings, told from a thread's call (never from the interrupt: no console there) */
static void
umg_report(void)
{
	const uint32_t missed = os_atomic_load(&umg_missed, relaxed), unwoken = os_atomic_load(&umg_unwoken, relaxed);
	uint32_t told = os_atomic_load(&umg_told_missed, relaxed);

	if ((missed != told || unwoken != os_atomic_load(&umg_told_unwoken, relaxed)) && missed + unwoken < 64 &&
	    os_atomic_cmpxchg(&umg_told_missed, told, missed, relaxed)) {
		os_atomic_store(&umg_told_unwoken, unwoken, relaxed);
		printf("um-gpu: the watch found %u answers epoll did not report, %u threads not woken a second on\n", missed,
		    unwoken);
	}
}

/* (Linux's thread) */
static void
umg_main(__unused void *arg)
{
	uint64_t all = ~0ULL;
	struct lnx_epoll_event ev[UMG_CHANNELS];

	um_linux_syscall(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, (long)&all, 0, 8, 0, 0);
	for (;;) {
		long n = um_linux_syscall(LNX_epoll_pwait, umg_epoll, (long)ev, UMG_CHANNELS, 1000, 0, 8);
		bool any = false;

		if (n == 0) {
			/* (a second with nothing: the watch, which wakes again what is waiting with an answer there) */
			static bool ready_before[UMG_CHANNELS];

			for (uint32_t i = 0; i < umg_count; i++) {
				const uint32_t s = os_atomic_load(&umg[i].state, acquire);
				uint8_t b;

				if (s == UMGC_READY) {
					if (ready_before[i]) {
						os_atomic_inc(&umg_unwoken, relaxed);
						any = true;
					}
					ready_before[i] = true;
					continue;
				}
				ready_before[i] = false;
				uint32_t waiting = UMGC_WAIT;
				if (s == UMGC_WAIT &&
				    um_linux_syscall(LNX_recvfrom, umg[i].fd, (long)&b, 1, LNX_MSG_DONTWAIT | LNX_MSG_PEEK, 0, 0) > 0 &&
				    os_atomic_cmpxchgv(&umg[i].state, waiting, UMGC_READY, &waiting, acq_rel)) {
					os_atomic_inc(&umg_missed, relaxed);
					any = true;
				}
			}
		}

		for (long k = 0; k < n; k++) {
			const uint64_t i = ev[k].data;
			uint32_t waiting = UMGC_WAIT;

			if (i < umg_count && umg_timed) {
				umg[i].ready_at = umg_now();
			}
			if (i < umg_count &&
			    os_atomic_cmpxchgv(&umg[i].state, waiting, UMGC_READY, &waiting, acq_rel)) {
				any = true;
			}
		}
		if (any) {
			um_cpu_raise_master(UM_IRQ_GPU);
		}
	}
}

static bool
umg_prop(DTEntry node, const char *name, uint64_t *v)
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
static void umg_init_locked(void);

void
darwin_um_gpu_init(void)
{
	lck_mtx_lock(&umg_init_lock);
	if (!umg_inited) {
		umg_inited = true;
		umg_init_locked();
	}
	lck_mtx_unlock(&umg_init_lock);
}

static void
umg_init_locked(void)
{
	DTEntry node;
	uint64_t first = 0, count = 0, size = 0, phys = 0, kind = UMG_KIND_REIMS;
	uint32_t trapstat = 0;

	umg_timed = PE_parse_boot_argn("um_trapstat", &trapstat, sizeof(trapstat)) && trapstat != 0;
	if (SecureDTLookupEntry(NULL, "/um-gpu", &node) != kSuccess) {
		printf("um-gpu: the launcher started no GPU\n");
		return;
	}
	if (!umg_prop(node, "channel-fd", &first) || !umg_prop(node, "channels", &count) ||
	    !umg_prop(node, "region-size", &size) || !umg_prop(node, "region-phys", &phys) ||
	    count == 0 || count > UMG_CHANNELS || phys != um_boot_info.gpu_phys || size != um_boot_info.gpu_size) {
		printf("um-gpu: /um-gpu is not as the launcher's boot info says: no GPU\n");
		return;
	}
	umg_epoll = (int32_t)um_linux_syscall(LNX_epoll_create1, LNX_EPOLL_CLOEXEC, 0, 0, 0, 0, 0);
	if (umg_epoll < 0) {
		printf("um-gpu: epoll_create1: %d: no GPU\n", -umg_epoll);
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		/* (in the set from the start, asleep: EPOLLONESHOT with nothing asked) */
		struct lnx_epoll_event ev = { .events = LNX_EPOLLONESHOT, .data = i };

		umg[i].fd = (int32_t)(first + i);
		umg[i].index = i;
		umg[i].msg = kalloc_data(UMG_BUFFER, Z_WAITOK | Z_ZERO);
		umg[i].state = UMGC_FREE;
		if (umg[i].msg == NULL ||
		    um_linux_syscall(LNX_epoll_ctl, umg_epoll, LNX_EPOLL_CTL_ADD, umg[i].fd, (long)&ev, 0, 0) != 0) {
			printf("um-gpu: channel %u (descriptor %d) cannot be used\n", i, umg[i].fd);
			umg[i].state = UMGC_DEAD;
		}
	}
	umg_count = (uint32_t)count;
	if (um_clone_thread(umg_stack + sizeof(umg_stack), umg_main, NULL) < 0) {
		printf("um-gpu: the receiving thread did not start: no GPU\n");
		umg_count = 0;
		return;
	}
	(void)umg_prop(node, "kind", &kind);
	umg_kind = (uint32_t)kind;
	umg_region = size;
	printf("um-gpu: darwin-gpud's GPU (%s): region %llu KB at 0x%llx, %u channels from descriptor %llu\n",
	    kind == UMG_KIND_KGSL ? "the phone's Adreno through kgsl" : kind == UMG_KIND_GLES ? "the phone's OpenGL ES" :
	    kind == UMG_KIND_KBASE ? "the phone's Mali through kbase" :
	    "reims-vgpu's", size >> 10, phys, umg_count, first);
}
