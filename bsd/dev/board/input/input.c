/*
 * /dev/darwin-touch: a queue of touch samples (see sys/board/input.h).
 *
 * The node is open to every user, as the window server reading it (inject26.c, in backboardd) is
 * not root; but what goes through it is every touch on the screen, a passcode's among them, and
 * what is written to it is taken for touches. So:
 *   - only root writes (rwtouch, from the run's jobs or a shell): any other program's samples
 *     would be taps on whatever the screen shows -- an "Allow", a purchase -- refused with EPERM;
 *   - one program reads, the first to open the node for reading (the window server, at its
 *     start): a second gets EBUSY while the first is alive. Two readers would share the queue,
 *     each taking samples from the other -- touches lost to the screen -- and a second could be
 *     any application, watching the passcode typed. Root is let through (a look with rwtouch
 *     read, knowing that it takes them).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/board/cpu.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <pexpert/pexpert.h>

#include "kernel.h"

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (BENCH_FOLLOW) then misses nothing.
 *
 * Boot-arg tl_console=1: into the kernel's console as well. In QEMU the loader's log is read only when the kernel
 * returns to it, and the shell's runs do not: the profiler's lines (darwin_prof=, "dprof:") are then on the serial port
 * as they come. Not for a phone, whose console is slow.
 */

static uint32_t tl_console = 2;         /* 2: not yet looked up */

void
darwin_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	if (tl_console == 2) {
		uint32_t on = 0;

		tl_console = PE_parse_boot_argn("tl_console", &on, sizeof(on)) && on != 0;
	}
	if (tl_console) {
		printf("%s", line);
	}
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "darwin-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);

static struct darwin_touch touch_queue[TOUCH_QUEUE];
static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, as when loader_return_after expires.
 * Only a driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	printf("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	darwin_drivers_stop();
	loader_return();
}

/*
 * And when there is no loader to go back to -- its USB gone while the kernel runs on, which a modem run on
 * seven cores once did --: sysctl kern.darwin.restart_phone=1 (root) restarts the whole phone through
 * PSCI SYSTEM_RESET, into Android, where `reboot` would hand control to a loader that no longer answers.
 * The GPU and the other processors are shut down first, as at the end of a run.
 */
static int
sysctl_restart_phone SYSCTL_HANDLER_ARGS
{
	int value = 0, error;

#pragma unused(oidp, arg1, arg2)
	error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL || value != 1) {
		return error;
	}
	printf("\n--- kern.darwin.restart_phone: the whole phone restarts (PSCI SYSTEM_RESET), into Android ---\n");
	darwin_drivers_stop();
	psci_system_reset();
	return EIO;
}

SYSCTL_DECL(_kern_darwin);
SYSCTL_PROC(_kern_darwin, OID_AUTO, restart_phone, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    sysctl_restart_phone, "I", "1: restart the whole phone (PSCI SYSTEM_RESET), into Android");

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != DARWIN_TOUCH_DOWN && type != DARWIN_TOUCH_UP)) {
		return;
	}
	if (type == DARWIN_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	struct darwin_touch *t;

	darwin_cpufreq_hint();          /* (the interface is about to move: bsd/dev/board/cpufreq/cpufreq.c GOV_HINT_MS) */

	lck_mtx_lock(&touch_lock);
	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if (latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		darwin_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
	if (from_driver) {
		count_fingers(type, finger);
	}
	lck_mtx_unlock(&touch_lock);
	wakeup(&touch_queue);
}

/* when a finger last touched the screen, in absolute time */
static uint64_t darwin_touch_last;

void
darwin_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	darwin_touch_last = mach_absolute_time();
	touch_post(type, finger, x, y, true);
}

/* the program reading the queue (its process ID), 0: none yet; with touch_lock held */
static int touch_reader;

static bool
touch_root(void)
{
	return suser(kauth_cred_get(), NULL) == 0;
}

static int
touch_open(__unused dev_t dev, int flags, __unused int devtype, __unused struct proc *p)
{
	int me = proc_selfpid(), held = 0, error = 0;

	if ((flags & FWRITE) != 0 && !touch_root()) {
		return EPERM;
	}
	if ((flags & FREAD) == 0 || touch_root()) {
		return 0;
	}
	lck_mtx_lock(&touch_lock);
	if (touch_reader != 0 && touch_reader != me) {
		proc_t reader = proc_find(touch_reader);

		if (reader != NULL) {
			proc_rele(reader);
			held = touch_reader;
			error = EBUSY;
		}
	}
	if (error == 0) {
		touch_reader = me;      /* (the one before gone: its process ended without the node's last close) */
	}
	lck_mtx_unlock(&touch_lock);
	if (error != 0) {
		printf("darwin-touch: pid %d may not read the touches: pid %d does\n", me, held);
	}
	return error;
}

/* (the node's last close: nobody has it open any more) */
static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&touch_lock);
	touch_reader = 0;
	lck_mtx_unlock(&touch_lock);
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_touch t;
	int error = 0, moved = 0;

	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		/* (room for no record: refused at once, not slept on until a touch and then answered as the end of the file) */
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "darwin-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct darwin_touch t;
	int error = 0;

	if (!touch_root()) {
		return EPERM;           /* (also for a descriptor root opened and handed on) */
	}
	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type < DARWIN_TOUCH_DOWN || t.type > DARWIN_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

#define LOADER_TOUCH_MAGIC   0x4843554f54574452ULL
#define LOADER_TOUCH_VERSION 1u
#define LOADER_TOUCH_PAGE    0x1000ULL

struct loader_touch {
	uint64_t magic;
	uint32_t version;
	uint32_t size;
	volatile uint32_t sequence;
	volatile uint32_t active;
	volatile uint32_t down;
	volatile uint32_t x;
	volatile uint32_t y;
	volatile uint32_t max_x;
	volatile uint32_t max_y;
	volatile uint64_t polls;
};

static volatile struct loader_touch *uefi_touch;
static uint32_t uefi_touch_seq;
static uint32_t uefi_touch_down, uefi_touch_x, uefi_touch_y;

static void
uefi_touch_poll(void)
{
	uint32_t before, after, active, down, x, y;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = uefi_touch->sequence;
		if (before & 1u) {
			continue;
		}
#if defined(__arm64__) || defined(__aarch64__)
		__asm__ volatile ("dmb ishld" ::: "memory");
#else
		__asm__ volatile ("" ::: "memory");
#endif
		active = uefi_touch->active;
		down = uefi_touch->down;
		x = uefi_touch->x;
		y = uefi_touch->y;
#if defined(__arm64__) || defined(__aarch64__)
		__asm__ volatile ("dmb ishld" ::: "memory");
#else
		__asm__ volatile ("" ::: "memory");
#endif
		after = uefi_touch->sequence;
		if (before == after && !(after & 1u)) {
			goto snapshot_ok;
		}
	}
	return;

snapshot_ok:
	if (!active) {
		if (uefi_touch_down) {
			uefi_touch_down = 0;
			darwin_touch_post(DARWIN_TOUCH_UP, 0, uefi_touch_x, uefi_touch_y);
		}
		return;
	}
	if (before == uefi_touch_seq) {
		return;
	}
	uefi_touch_seq = before;
	if (down && !uefi_touch_down) {
		uefi_touch_down = 1;
		uefi_touch_x = x;
		uefi_touch_y = y;
		darwin_touch_post(DARWIN_TOUCH_DOWN, 0, x, y);
	} else if (down && uefi_touch_down) {
		if (x != uefi_touch_x || y != uefi_touch_y) {
			uefi_touch_x = x;
			uefi_touch_y = y;
			darwin_touch_post(DARWIN_TOUCH_MOVE, 0, x, y);
		}
	} else if (!down && uefi_touch_down) {
		uefi_touch_down = 0;
		uefi_touch_x = x;
		uefi_touch_y = y;
		darwin_touch_post(DARWIN_TOUCH_UP, 0, x, y);
	}
}

static void
uefi_touch_thread(__unused void *parameter, __unused wait_result_t result)
{
	while (uefi_touch != NULL) {
		uefi_touch_poll();
		delay_for_interval(8, NSEC_PER_MSEC);
	}
	thread_terminate(current_thread());
}

void
darwin_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);
	uint64_t shared_pa = 0;

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "darwin-touch") == NULL) {
		printf("darwin-touch: cannot create the device\n");
	}
	exit_call = thread_call_allocate(exit_hold_elapsed, NULL);
	/* uefi_touch_shared_pa=ADDRESS: the page the loader shares UEFI AbsolutePointer touches in (the loader gives it) */
	if (PE_parse_boot_argn("uefi_touch_shared_pa", &shared_pa, sizeof(shared_pa)) && shared_pa != 0) {
		vm_offset_t page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_TOUCH_PAGE - 1)), LOADER_TOUCH_PAGE);

		if (page != 0) {
			volatile struct loader_touch *lt =
			    (volatile struct loader_touch *)(page + (shared_pa & (LOADER_TOUCH_PAGE - 1)));
			if (lt->magic == LOADER_TOUCH_MAGIC && lt->version == LOADER_TOUCH_VERSION &&
			    lt->size >= sizeof(struct loader_touch)) {
				thread_t thread;

				uefi_touch = lt;
				printf("touch: UEFI AbsolutePointer cache at pa %#llx; polling every 8 ms\n", shared_pa);
				if (kernel_thread_start(uefi_touch_thread, NULL, &thread) == KERN_SUCCESS) {
					thread_deallocate(thread);
				}
			}
		}
	}
}
