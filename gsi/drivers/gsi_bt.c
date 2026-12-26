/*
 * Darwin GSI: the Bluetooth controller of the phone the kernel runs on, which Android drives (osfmk/gsi/gsi_bt.h),
 * as the controller of the side bluetoothd talks to (bsd/dev/board/bt_host.c, sys/board/bt.h).
 *
 * The launcher gives the kernel its end of darwin-btd's socket in the device tree (/gsi-bt: "fd"). A thread of Linux's
 * (gsi_clone_thread(), as the Wi-Fi's) waits in ppoll() on it and puts what comes, a packet at a time, in a ring; the
 * first processor is then interrupted (GSI_IRQ_BT), which wakes whoever waits: bt_host.c's thread in the controller's
 * receive, or, until darwin-btd has said whether Android's HAL took the controller (GSI_BT_HELLO), the thread that then
 * hands it to Darwin (board_bt_start) and says so in kern.darwin.bt_state, which BlueTool's stand-in answers
 * bluetoothd's "boot" by. The packets are the HAL's own -- its firmware loaded and its transport kept by the vendor's
 * HAL --, and what bluetoothd asks that a controller other than Broadcom's or Apple's does not answer, bt_host.c
 * answers or changes, as for the phones' own controllers.
 *
 * Sending is a sendto() that does not wait; where the socket is full for longer than SEND_TRIES ms, the packet is
 * dropped (bt_host.c counts it). A packet from the HAL longer than a slot (SLOT_ROOM: an ACL packet of any controller,
 * not an ISO one of LE Audio's) is dropped and counted; the ring is never overrun: Linux's thread waits for room.
 *
 * Without /gsi-bt (no darwin-btd) kern.darwin.bt_state stays 0, and BlueTool's stand-in has bluetoothd's boot fail.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/atomic.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/board/bt.h>

#include "../../../osfmk/gsi/gsi_bt.h"

extern long gsi_linux_syscall(long nr, long a, long b, long c, long d, long e, long f);
extern long gsi_clone_thread(void *stack, void (*fn)(void *), void *arg);
extern void gsi_cpu_raise_master(uint32_t bits);
extern kern_return_t thread_terminate(thread_t thread);
void gsi_bt_irq(void);
void darwin_gsi_bt_init(void);
#define GSI_IRQ_BT              0x20    /* (osfmk/gsi/gsi_cpu.h) */

/* Linux's */
#define LNX_ppoll               73
#define LNX_nanosleep           101
#define LNX_rt_sigprocmask      135
#define LNX_sendto              206
#define LNX_recvfrom            207
#define LNX_EINTR               4
#define LNX_EAGAIN              11
#define LNX_POLLIN              0x1
#define LNX_POLLERR             0x8
#define LNX_POLLHUP             0x10
#define LNX_MSG_TRUNC           0x20
#define LNX_MSG_DONTWAIT        0x40
#define LNX_MSG_NOSIGNAL        0x4000

struct lnx_pollfd {
	int32_t         fd;
	int16_t         events, revents;
};
struct lnx_ts {
	int64_t         sec, nsec;
};

#define SLOTS                   64
#define SLOT_ROOM               2048
#define HELLO_WAIT_S            60      /* (as long as BlueTool's stand-in waits for a controller coming up) */
#define SEND_TRIES              50

struct gsi_bt_slot {
	uint32_t        length;
	uint8_t         bytes[SLOT_ROOM];
};

/* ---- the ring: Linux's thread puts at the tail, the controller's receive takes at the head ------------------------ */

static struct gsi_bt_slot *slots;
static volatile uint32_t head, tail;
static int32_t gsi_bt_fd = -1;
static volatile uint32_t linux_dead;            /* darwin-btd's end went */
static volatile int32_t hello = -1;             /* its HELLO's status (-1: none yet), and its HAL */
static volatile int32_t hello_hal;
static volatile uint64_t packets_in, packets_big, ring_waited;
static uint8_t linux_stack[32 * 1024] __attribute__((aligned(16)));

static volatile bool kicked;
static int gsi_bt_event;                        /* (what the receive and the start wait on) */
static uint64_t sends_dropped;

/* (a thread of the kernel's, sleeping) */
static void
gsi_bt_sleep_ms(unsigned ms)
{
	assert_wait_timeout((event_t)&sends_dropped, THREAD_UNINT, ms, 1000 * NSEC_PER_USEC);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
linux_pause_ms(long ms)
{
	struct lnx_ts ts = { .sec = 0, .nsec = ms * 1000000 };

	gsi_linux_syscall(LNX_nanosleep, (long)&ts, 0, 0, 0, 0, 0);
}

/* what darwin-btd has sent, until there is no more: true where anything came that someone may wait for */
static bool
linux_take(void)
{
	bool any = false;

	for (;;) {
		uint32_t t = tail;

		while (t - os_atomic_load(&head, acquire) == SLOTS) {
			ring_waited++;          /* (the receive empties it soon: nothing of the controller's may be lost) */
			if (any) {
				gsi_cpu_raise_master(GSI_IRQ_BT);
			}
			linux_pause_ms(2);
		}
		struct gsi_bt_slot *s = &slots[t % SLOTS];
		long got = gsi_linux_syscall(LNX_recvfrom, gsi_bt_fd, (long)s->bytes, SLOT_ROOM, LNX_MSG_DONTWAIT | LNX_MSG_TRUNC, 0, 0);

		if (got == -LNX_EINTR) {
			continue;
		}
		if (got == -LNX_EAGAIN) {
			return any;
		}
		if (got <= 0) {
			os_atomic_store(&linux_dead, 1, release);
			return true;
		}
		if (got > SLOT_ROOM) {
			packets_big++;          /* (MSG_TRUNC: its length; the rest of it is gone with it) */
			continue;
		}
		if (s->bytes[0] == GSI_BT_HELLO) {
			if (got >= 3) {
				hello_hal = s->bytes[2];
				os_atomic_store(&hello, (int32_t)s->bytes[1], release);
				any = true;
			}
			continue;
		}
		if (os_atomic_load(&hello, acquire) != GSI_BT_OK) {
			continue;               /* (nothing before the HAL is there) */
		}
		s->length = (uint32_t)got;
		packets_in++;
		os_atomic_store(&tail, t + 1, release);
		any = true;
	}
}

static void
linux_main(__unused void *arg)
{
	uint64_t all = ~0ULL;

	gsi_linux_syscall(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, (long)&all, 0, 8, 0, 0);
	while (!os_atomic_load(&linux_dead, acquire)) {
		struct lnx_pollfd pfd = { .fd = gsi_bt_fd, .events = LNX_POLLIN };
		long r = gsi_linux_syscall(LNX_ppoll, (long)&pfd, 1, 0, 0, 0, 0);

		if (r < 0 && r != -LNX_EINTR) {
			linux_pause_ms(10);
			continue;
		}
		if (r > 0 && (pfd.revents & (LNX_POLLIN | LNX_POLLHUP | LNX_POLLERR)) && linux_take()) {
			gsi_cpu_raise_master(GSI_IRQ_BT);
		}
	}
	for (;;) {
		gsi_linux_syscall(LNX_ppoll, 0, 0, 0, 0, 0, 0); /* (darwin-btd is gone: nothing more to wait for) */
	}
}

/* (the first processor's interrupt, gsi_cpu.c gsi_irq_handler()) */
void
gsi_bt_irq(void)
{
	thread_wakeup((event_t)&gsi_bt_event);
}

/* ---- the controller (sys/board/bt.h) ----------------------------------------------------------------------------- */

static int
gsi_bt_send(const uint8_t *h4, unsigned length)
{
	long r = 0;

	if (os_atomic_load(&linux_dead, acquire)) {
		return ENXIO;
	}
	for (unsigned tries = 0; tries < SEND_TRIES; tries++) {
		do {
			r = gsi_linux_syscall(LNX_sendto, gsi_bt_fd, (long)h4, length, LNX_MSG_DONTWAIT | LNX_MSG_NOSIGNAL, 0, 0);
		} while (r == -LNX_EINTR);
		if (r != -LNX_EAGAIN) {
			break;
		}
		gsi_bt_sleep_ms(1);
	}
	if (r == (long)length) {
		return 0;
	}
	if (sends_dropped++ < 4) {
		printf("gsi-bt: a packet of %u bytes not sent to darwin-btd (%ld)\n", length, r);
	}
	return r == -LNX_EAGAIN ? ENOBUFS : EIO;
}

static int
gsi_bt_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint32_t h = head;

	if (h == os_atomic_load(&tail, acquire)) {
		if (wait_ms == 0 || kicked) {
			kicked = false;
			return 0;
		}
		assert_wait_timeout((event_t)&gsi_bt_event, THREAD_UNINT, wait_ms, 1000 * NSEC_PER_USEC);
		if (h != os_atomic_load(&tail, acquire) || kicked) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
		if (h == os_atomic_load(&tail, acquire)) {
			kicked = false;
			return 0;
		}
	}
	const struct gsi_bt_slot *s = &slots[h % SLOTS];
	int n = -1;

	if (s->length <= room) {
		memcpy(h4, s->bytes, s->length);
		n = (int)s->length;
	}
	os_atomic_store(&head, h + 1, release);
	return n;
}

static void
gsi_bt_kick(void)
{
	kicked = true;
	thread_wakeup((event_t)&gsi_bt_event);
}

static const struct board_bt_controller gsi_bt_controller = {
	.name = "Android's Bluetooth (darwin-btd)", .send = gsi_bt_send, .receive = gsi_bt_receive, .kick = gsi_bt_kick,
};

/* ---- the start: darwin-btd's HELLO waited for, then the controller is Darwin's -------------------------------------- */

static void
gsi_bt_start(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t deadline;
	int32_t said;

	clock_interval_to_deadline(HELLO_WAIT_S, NSEC_PER_SEC, &deadline);
	while ((said = os_atomic_load(&hello, acquire)) < 0 && !os_atomic_load(&linux_dead, acquire) &&
	    mach_absolute_time() < deadline) {
		assert_wait_deadline((event_t)&gsi_bt_event, THREAD_UNINT, deadline);
		if (os_atomic_load(&hello, acquire) >= 0 || os_atomic_load(&linux_dead, acquire)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	if (said != GSI_BT_OK) {
		printf("gsi-bt: %s: no Bluetooth\n", said == GSI_BT_NO_HAL ? "darwin-btd found no Bluetooth HAL" :
		    said == GSI_BT_HAL_FAILED ? "Android's Bluetooth HAL did not take the controller" :
		    os_atomic_load(&linux_dead, acquire) ? "darwin-btd is gone" : "darwin-btd said nothing in a minute");
		board_bt_set_state(-1);
		thread_terminate(current_thread());
		return;
	}
	if (hello_hal >= 100) {
		printf("gsi-bt: Android's Bluetooth HAL (AIDL version %d) took the controller\n", hello_hal - 100);
	} else {
		printf("gsi-bt: Android's Bluetooth HAL (HIDL %d.%d) took the controller\n", hello_hal / 10, hello_hal % 10);
	}
	{
		int error = board_bt_start(&gsi_bt_controller);

		if (error != 0) {
			printf("gsi-bt: not handed to Darwin (%d)\n", error);
			board_bt_set_state(-1);
		} else {
			board_bt_set_state(2);
		}
	}
	thread_terminate(current_thread());
}

void
darwin_gsi_bt_init(void)
{
	DTEntry node;
	void const *value;
	unsigned int size;
	thread_t thread;

	if (SecureDTLookupEntry(NULL, "/gsi-bt", &node) != kSuccess) {
		printf("gsi-bt: the launcher started no darwin-btd: no Bluetooth\n");
		return;
	}
	if (SecureDTGetProperty(node, "fd", &value, &size) != kSuccess || size < 4) {
		printf("gsi-bt: /gsi-bt has no fd: no Bluetooth\n");
		return;
	}
	gsi_bt_fd = *(const int32_t *)value;
	slots = kalloc_data(SLOTS * sizeof(*slots), Z_WAITOK | Z_ZERO);
	if (slots == NULL) {
		printf("gsi-bt: no memory for the ring: no Bluetooth\n");
		return;
	}
	board_bt_set_state(1);
	if (kernel_thread_start(gsi_bt_start, NULL, &thread) != KERN_SUCCESS) {
		printf("gsi-bt: no thread: no Bluetooth\n");
		board_bt_set_state(-1);
		return;
	}
	thread_set_thread_name(thread, "gsi-bt");
	thread_deallocate(thread);
	if (gsi_clone_thread(linux_stack + sizeof(linux_stack), linux_main, NULL) < 0) {
		printf("gsi-bt: Linux's thread did not start: no Bluetooth\n");
		os_atomic_store(&linux_dead, 1, release);
		thread_wakeup((event_t)&gsi_bt_event);
		return;
	}
	printf("gsi-bt: darwin-btd's, descriptor %d: the controller is Darwin's once Android's HAL has it\n", gsi_bt_fd);
}
