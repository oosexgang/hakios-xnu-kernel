/*
 * The fake kernel of the driver tests (fakekernel.h): pthreads for threads, condition variables for waits,
 * the host's monotonic clock, a table of sysctls, boot-args and the board's name set by the test.
 */
#include <pthread.h>
#include <time.h>
#include <setjmp.h>
#include <unistd.h>

#include "fakekernel.h"

/* ---- the fake kernel ---------------------------------------------------------------------------- */

const char *boot_args = "";
const char *board = "";
static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t woken;
static uint64_t wake_generation;
static __thread uint64_t wait_until_ns, wait_generation;
char log_text[1 << 16];
static size_t log_length;

/* the waits' deadlines are by the monotonic clock, as mach_absolute_time() below */
__attribute__((constructor)) static void
fake_kernel_init(void)
{
	pthread_condattr_t attributes;

	pthread_condattr_init(&attributes);
#ifndef __APPLE__               /* (which waits for a time from now instead: wait_until()) */
	pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
#endif
	pthread_cond_init(&woken, &attributes);
}

uint64_t
mach_absolute_time(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * NSEC_PER_SEC + (uint64_t)t.tv_nsec;
}

/* (absolute time is nanoseconds here) */
void
clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
	*deadline = mach_absolute_time() + (uint64_t)interval * scale;
}

void
absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result)
{
	*result = abstime;
}

void
delay(int usec)
{
	usleep((useconds_t)(usec > 0 ? usec : 0));
}

void (*fake_before_wait)(void);

void
assert_wait(void *event, int interruptible __unused)
{
	if (fake_before_wait != NULL) {
		void (*now)(void) = fake_before_wait;

		fake_before_wait = NULL;        /* (once) */
		now();
	}
	pthread_mutex_lock(&big);
	wait_until_ns = 0;
	wait_generation = wake_generation;
	pthread_mutex_unlock(&big);
}

void
assert_wait_timeout(void *event, int interruptible __unused, uint32_t interval, uint64_t scale)
{
	pthread_mutex_lock(&big);
	wait_until_ns = mach_absolute_time() + interval * scale;
	wait_generation = wake_generation;
	pthread_mutex_unlock(&big);
}

void
assert_wait_deadline(void *event, int interruptible, uint64_t deadline)
{
	const uint64_t now = mach_absolute_time();

	assert_wait_timeout(event, interruptible, 1, deadline > now ? (deadline - now) / fake_delay_divisor : 0);
}

/* for `woken', with `big' held, until the monotonic clock says `deadline' */
static void
wait_until(uint64_t deadline)
{
	uint64_t now = mach_absolute_time(), when = deadline;

	if (now >= deadline) {
		return;
	}
#ifdef __APPLE__
	when -= now;
#endif
	struct timespec t = { (time_t)(when / NSEC_PER_SEC), (long)(when % NSEC_PER_SEC) };
#ifdef __APPLE__
	pthread_cond_timedwait_relative_np(&woken, &big, &t);
#else
	pthread_cond_timedwait(&woken, &big, &t);
#endif
}

wait_result_t
thread_block(thread_continue_t continuation __unused)
{
	wait_result_t result = THREAD_AWAKENED;

	pthread_mutex_lock(&big);
	while (wake_generation == wait_generation) {
		if (wait_until_ns != 0) {
			if (mach_absolute_time() >= wait_until_ns) {
				result = THREAD_TIMED_OUT;
				break;
			}
			wait_until(wait_until_ns);
		} else {
			pthread_cond_wait(&woken, &big);
		}
	}
	pthread_mutex_unlock(&big);
	return result;
}

/* (a wait is only declared until thread_block(): taking it back is to do nothing) */
kern_return_t
clear_wait(thread_t thread __unused, wait_result_t result __unused)
{
	return KERN_SUCCESS;
}

/* (every page a test gives a driver stands for the VM system's: fakekernel.h, ppnum_t; a test may have its own) */
__attribute__((weak)) boolean_t
pmap_valid_page(ppnum_t pn __unused)
{
	return TRUE;
}

void
thread_wakeup(void *event __unused)
{
	pthread_mutex_lock(&big);
	wake_generation++;
	pthread_cond_broadcast(&woken);
	pthread_mutex_unlock(&big);
}

struct start { thread_continue_t fn; void *arg; };

/* where thread_terminate() takes a driver's thread: back to its start, which returns it to pthreads. Not
 * pthread_exit(): that unwinds the stack, and an unwind at the moment the test's main thread called exit()
 * aborted the program now and then (qemu-aarch64, a loaded machine: torch_driver_test battery_hot) */
static __thread jmp_buf *thread_start;

static void *
thread_main(void *p)
{
	struct start s = *(struct start *)p;
	jmp_buf start;

	free(p);
	thread_start = &start;
	if (setjmp(start) == 0) {
		s.fn(s.arg, 0);
	}
	return NULL;
}

kern_return_t
kernel_thread_start(thread_continue_t fn, void *arg, thread_t *thread)
{
	pthread_t t;
	struct start *s = malloc(sizeof(*s));

	s->fn = fn;
	s->arg = arg;
	if (pthread_create(&t, NULL, thread_main, s) != 0) {
		*thread = NULL;
		return KERN_FAILURE;
	}
	*thread = (thread_t)(void *)t;          /* (a reference the caller is given, and must let go of) */
	__atomic_fetch_add(&fake_threads_started, 1, __ATOMIC_RELAXED);
	return KERN_SUCCESS;
}

/* threads a driver started, and the references to them it let go of: the two counts should end equal */
unsigned fake_threads_started, fake_threads_released;

void
thread_deallocate(thread_t thread)
{
	if (thread != NULL) {
		__atomic_fetch_add(&fake_threads_released, 1, __ATOMIC_RELAXED);
	}
}
void thread_set_thread_name(thread_t thread __unused, const char *name __unused) {}

/* ---- devices: the nodes drivers make, by name ---- */

/*
 * A driver adds its switch and gets a major number (character devices 0 to 7, block devices 8 to 11), then
 * makes nodes of it, one for each minor number. A test reaches a node by its name, as a program would. A
 * switch taken back (cdevsw_remove(), bdevsw_remove()) leaves its major free for the next to be added, and
 * its nodes reach nothing.
 */
#define CHAR_MAJORS             8
#define BLOCK_MAJORS            4
#define NODES                   512
static const struct cdevsw *added[CHAR_MAJORS];
static unsigned added_n;
static const struct bdevsw *disks[BLOCK_MAJORS];
static unsigned disks_n;
static struct { dev_t dev; char name[48]; } nodes[NODES];
static unsigned nodes_n;

int
cdevsw_add(int index __unused, const struct cdevsw *devsw)
{
	for (unsigned i = 0; i < added_n; i++) {
		if (added[i] == NULL) {
			added[i] = devsw;
			return (int)i;
		}
	}
	if (added_n >= CHAR_MAJORS) {
		return -1;
	}
	added[added_n] = devsw;
	return (int)added_n++;
}

int
bdevsw_add(int index __unused, const struct bdevsw *devsw)
{
	for (unsigned i = 0; i < disks_n; i++) {
		if (disks[i] == NULL) {
			disks[i] = devsw;
			return CHAR_MAJORS + (int)i;
		}
	}
	if (disks_n >= BLOCK_MAJORS) {
		return -1;
	}
	disks[disks_n] = devsw;
	return CHAR_MAJORS + (int)disks_n++;
}

/* (as the kernel's: the major back, if that switch is the one there; -1 if not) */
int
cdevsw_remove(int index, const struct cdevsw *devsw)
{
	if (index < 0 || (unsigned)index >= added_n || added[index] != devsw) {
		return -1;
	}
	added[index] = NULL;
	return index;
}

int
bdevsw_remove(int index, const struct bdevsw *devsw)
{
	if (index < CHAR_MAJORS || (unsigned)(index - CHAR_MAJORS) >= disks_n || disks[index - CHAR_MAJORS] != devsw) {
		return -1;
	}
	disks[index - CHAR_MAJORS] = NULL;
	return index;
}

int
cdevsw_add_with_bdev(int index, const struct cdevsw *devsw, int bdev __unused)
{
	return cdevsw_add(index, devsw);
}

/* (the name is a format with its arguments, as devfs takes it; a name that is there already is refused) */
void *
devfs_make_node(dev_t dev, int type __unused, int uid __unused, int gid __unused, int perms __unused, const char *name, ...)
{
	unsigned index = major(dev);
	char text[48];
	va_list arguments;

	va_start(arguments, name);
	vsnprintf(text, sizeof(text), name, arguments);
	va_end(arguments);
	if (nodes_n >= NODES || (index < CHAR_MAJORS ? index >= added_n || added[index] == NULL :
	    index - CHAR_MAJORS >= disks_n || disks[index - CHAR_MAJORS] == NULL)) {
		return NULL;
	}
	for (unsigned i = 0; i < nodes_n; i++) {
		if (strcmp(nodes[i].name, text) == 0) {
			return NULL;
		}
	}
	nodes[nodes_n].dev = dev;
	snprintf(nodes[nodes_n].name, sizeof(nodes[nodes_n].name), "%s", text);
	return &nodes[nodes_n++];
}

void
devfs_remove(void *handle)
{
	if (handle != NULL) {
		((__typeof__(nodes[0]) *)handle)->name[0] = '\0';
	}
}

/* the node of that name and of that kind, of a switch that is still there: its number, or false */
static bool
node_named(const char *name, bool disk, dev_t *dev)
{
	for (unsigned i = 0; i < nodes_n; i++) {
		if (strcmp(nodes[i].name, name) == 0 && (major(nodes[i].dev) >= CHAR_MAJORS) == disk) {
			if (disk ? disks[major(nodes[i].dev) - CHAR_MAJORS] == NULL : added[major(nodes[i].dev)] == NULL) {
				return false;
			}
			*dev = nodes[i].dev;
			return true;
		}
	}
	return false;
}

/* ---- block devices ---- */

int
fake_disk_request(const char *name, struct buf *request)
{
	const struct bdevsw *devsw;

	if (!node_named(name, true, &request->dev)) {
		return -1;
	}
	devsw = disks[major(request->dev) - CHAR_MAJORS];
	if (devsw->d_strategy == NULL) {
		return -1;
	}
	devsw->d_strategy(request);
	return request->done ? request->error : -2;
}

static int
disk_request(const char *name, int flags, uint64_t sector, void *data, size_t size, size_t *resid)
{
	struct buf request = { .flags = flags, .blkno = (int64_t)sector, .count = (uint32_t)size, .resid = (uint32_t)size, .data = data };
	const int error = fake_disk_request(name, &request);

	if (error != -1 && resid != NULL) {
		*resid = request.resid;
	}
	return error;
}

int
fake_disk_read(const char *name, uint64_t sector, void *data, size_t size, size_t *resid)
{
	return disk_request(name, B_READ, sector, data, size, resid);
}

int
fake_disk_read_async(const char *name, uint64_t sector, void *data, size_t size, struct buf *request)
{
	const struct bdevsw *devsw;

	*request = (struct buf){ .flags = B_READ | B_ASYNC, .blkno = (int64_t)sector, .count = (uint32_t)size, .resid = (uint32_t)size,
		                 .data = data };
	if (!node_named(name, true, &request->dev)) {
		return -1;
	}
	devsw = disks[major(request->dev) - CHAR_MAJORS];
	if (devsw->d_strategy == NULL) {
		return -1;
	}
	devsw->d_strategy(request);
	return 0;
}

int
fake_disk_write(const char *name, uint64_t sector, const void *data, size_t size, size_t *resid)
{
	return disk_request(name, 0, sector, __DEVOLATILE(void *, data), size, resid);
}

int
fake_disk_open(const char *name, int flags)
{
	dev_t dev;

	if (!node_named(name, true, &dev) || disks[major(dev) - CHAR_MAJORS]->d_open == NULL) {
		return -1;
	}
	return disks[major(dev) - CHAR_MAJORS]->d_open(dev, flags, 0, NULL);
}

int
fake_disk_ioctl(const char *name, unsigned long cmd, void *data)
{
	dev_t dev;

	if (!node_named(name, true, &dev) || disks[major(dev) - CHAR_MAJORS]->d_ioctl == NULL) {
		return -1;
	}
	return disks[major(dev) - CHAR_MAJORS]->d_ioctl(dev, cmd, data, 0, NULL);
}

/* ---- character devices ---- */

user_ssize_t uio_resid(struct uio *uio) { return (user_ssize_t)uio->resid; }
off_t uio_offset(struct uio *uio) { return uio->offset; }
void uio_setoffset(struct uio *uio, off_t offset) { uio->offset = offset; }

/* (what was not moved after all is the program's again: the bytes are where they were) */
void
uio_setresid(struct uio *uio, user_ssize_t resid)
{
	uio->base -= (size_t)resid - uio->resid;
	uio->resid = (size_t)resid;
}

/* uiomove()s made so far; the one numbered fake_uiomove_fault_at (from 1) meets a bad user address */
unsigned fake_uiomove_calls, fake_uiomove_fault_at;

int
uiomove(caddr_t kernel, int n, struct uio *uio)
{
	size_t count = (size_t)n < uio->resid ? (size_t)n : uio->resid;

	if (++fake_uiomove_calls == fake_uiomove_fault_at) {
		return EFAULT;
	}

	if (uio->to_kernel) {
		memcpy(kernel, uio->base, count);
	} else {
		memcpy(uio->base, kernel, count);
	}
	uio->base += count;
	uio->resid -= count;
	uio->offset += (off_t)count;
	return 0;
}

/* a caller's buffer is a host pointer; none at all is a fault, as in the kernel */
size_t fake_copied_out;

int
copyin(user_addr_t from, void *to, size_t length)
{
	if (from == USER_ADDR_NULL) {
		return EFAULT;
	}
	memcpy(to, (const void *)(uintptr_t)from, length);
	return 0;
}

int
copyout(const void *from, user_addr_t to, size_t length)
{
	if (to == USER_ADDR_NULL) {
		return EFAULT;
	}
	memcpy((void *)(uintptr_t)to, from, length);
	fake_copied_out = length;
	return 0;
}

void
proc_selfname(char *buffer, int size)
{
	snprintf(buffer, (size_t)size, "wifid");
}

int
memset_s(void *to, size_t room, int value, size_t length)
{
	memset(to, value, length < room ? length : room);
	return 0;
}

struct kev_msg fake_last_event;
unsigned fake_events;
uint8_t fake_last_event_data[1024];
uint32_t fake_last_event_length, fake_event_codes[16];

int
kev_post_msg(struct kev_msg *message)
{
	fake_last_event = *message;
	fake_event_codes[fake_events % 16] = message->event_code;
	fake_events++;
	fake_last_event_length = 0;
	for (unsigned i = 0; i < 5 && message->dv[i].data_length != 0; i++) {
		uint32_t n = message->dv[i].data_length;

		if (n > sizeof(fake_last_event_data) - fake_last_event_length) {
			n = (uint32_t)(sizeof(fake_last_event_data) - fake_last_event_length);
		}
		memcpy(fake_last_event_data + fake_last_event_length, message->dv[i].data_ptr, n);
		fake_last_event_length += n;
	}
	return 0;
}

int
fake_dev_pwrite(const char *name, const void *data, size_t size, off_t offset, size_t *done)
{
	struct uio uio = { __DEVOLATILE(char *, data), size, true, offset };
	dev_t dev;
	int error;

	if (!node_named(name, false, &dev) || added[major(dev)]->d_write == NULL) {
		return -1;
	}
	error = added[major(dev)]->d_write(dev, &uio, 0);
	if (done != NULL) {
		*done = size - uio.resid;
	}
	return error;
}

int
fake_dev_pread(const char *name, void *data, size_t size, off_t offset, size_t *done)
{
	struct uio uio = { data, size, false, offset };
	dev_t dev;
	int error;

	if (!node_named(name, false, &dev) || added[major(dev)]->d_read == NULL) {
		return -1;
	}
	error = added[major(dev)]->d_read(dev, &uio, 0);
	if (done != NULL) {
		*done = size - uio.resid;
	}
	return error;
}

int fake_dev_write(const char *name, const void *data, size_t size) { return fake_dev_pwrite(name, data, size, 0, NULL); }
int fake_dev_read(const char *name, void *data, size_t size) { return fake_dev_pread(name, data, size, 0, NULL); }

int
fake_dev_open(const char *name, int flags)
{
	dev_t dev;

	if (!node_named(name, false, &dev) || added[major(dev)]->d_open == NULL) {
		return -1;
	}
	return added[major(dev)]->d_open(dev, flags, 0, NULL);
}

int
fake_dev_ioctl(const char *name, unsigned long cmd, void *data)
{
	int (*ioctl)(dev_t, unsigned long, caddr_t, int, struct proc *);
	dev_t dev;

	if (!node_named(name, false, &dev) || added[major(dev)]->d_ioctl == NULL) {
		return -1;
	}
	ioctl = (int (*)(dev_t, unsigned long, caddr_t, int, struct proc *))added[major(dev)]->d_ioctl;
	return ioctl(dev, cmd, (caddr_t)data, 0, NULL);
}

int
fake_dev_close(const char *name)
{
	dev_t dev;

	if (!node_named(name, false, &dev) || added[major(dev)]->d_close == NULL) {
		return -1;
	}
	return added[major(dev)]->d_close(dev, 0, 0, NULL);
}

/* ---- processes, sleeps on a channel, and what else of the kernel a storage driver uses ---- */

int fake_pid = 100, fake_other_pid;

int proc_selfpid(void) { return fake_pid; }
int proc_pid(proc_t p __unused) { return fake_pid; }
/* (pid 0 is the kernel's own process, as XNU's proc_find() finds it: alive always -- so 0 is no "nobody" to look up) */
struct proc *proc_find(int pid) { return pid == 0 || pid == fake_pid || pid == fake_other_pid ? (struct proc *)&fake_pid : NULL; }
void proc_rele(struct proc *p __unused) {}

int fake_uid;

kauth_cred_t kauth_cred_get(void) { return (kauth_cred_t)&fake_uid; }
int suser(kauth_cred_t cred, unsigned short *acflag __unused) { return *(const int *)cred == 0 ? 0 : EPERM; }

int
msleep(void *channel __unused, struct fake_lock *lock, int priority __unused, const char *why __unused, void *time __unused)
{
	if (lock != NULL) {
		pthread_mutex_unlock(&lock->mutex);
	}
	usleep(200);
	if (lock != NULL) {
		pthread_mutex_lock(&lock->mutex);
	}
	return 0;
}

void wakeup(void *channel __unused) {}
void wakeup_one(void *channel __unused) {}

wait_result_t
lck_mtx_sleep(struct fake_lock *lock, int flags __unused, event_t event, int interruptible __unused)
{
	msleep(event, lock, 0, NULL, NULL);
	return THREAD_AWAKENED;
}

wait_result_t
lck_mtx_sleep_deadline(struct fake_lock *lock, int flags __unused, event_t event, int interruptible __unused,
    uint64_t deadline __unused)
{
	msleep(event, lock, 0, NULL, NULL);
	return THREAD_TIMED_OUT;
}

/* the cores the scheduler is told to prefer (kern/sched_prim.c), as the CPU frequency driver parks the small ones */
uint32_t fake_recommended_cores = ~0u;
void sched_perfcontrol_update_recommended_cores(uint32_t recommended_cores) { fake_recommended_cores = recommended_cores; }

/*
 * How long a core has been idle (the kernel's own counter, patches/0002): not kept unless a test says
 * (fake_idle_kept), and then each core is fake_busy_pct[] busy, its idle time growing by the rest of each
 * moment since it was last asked.
 */
bool fake_idle_kept;
volatile unsigned fake_busy_pct[MAX_CPUS];

bool
ml_cpu_idle_time(int cpu_id, uint64_t *idle)
{
	static uint64_t idle_of[MAX_CPUS], asked_at[MAX_CPUS];
	uint64_t now = mach_absolute_time();

	if (!fake_idle_kept || cpu_id < 0 || cpu_id >= MAX_CPUS) {
		return false;
	}
	if (asked_at[cpu_id] != 0) {
		idle_of[cpu_id] += (now - asked_at[cpu_id]) * (100 - (fake_busy_pct[cpu_id] > 100 ? 100 : fake_busy_pct[cpu_id])) / 100;
	}
	asked_at[cpu_id] = now;
	*idle = idle_of[cpu_id];
	return true;
}

void
IOSleep(unsigned int milliseconds)
{
	usleep(milliseconds * 1000 / fake_delay_divisor);
}

#include <libkern/crc.h>
uint32_t
crc32(uint32_t crc, const void *data, size_t size)
{
	const uint8_t *byte = data;

	crc = ~crc;
	while (size-- > 0) {
		crc ^= *byte++;
		for (int bit = 0; bit < 8; bit++) {
			crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
		}
	}
	return ~crc;
}

/* ---- calls made later ---- */

struct fake_thread_call {
	thread_call_func_t func;
	thread_call_param_t p0;
	uint64_t deadline;
	unsigned generation;            /* entered again or cancelled: a waiting one runs only if it is still this */
	unsigned to_come, running;
	pthread_mutex_t lock;
};

thread_call_t
thread_call_allocate(thread_call_func_t func, thread_call_param_t p0)
{
	thread_call_t call = calloc(1, sizeof(*call));

	call->func = func;
	call->p0 = p0;
	pthread_mutex_init(&call->lock, NULL);
	return call;
}

struct fake_call_wait {
	thread_call_t call;
	unsigned generation;
};

static void *
thread_call_main(void *p)
{
	struct fake_call_wait wait = *(struct fake_call_wait *)p;
	bool still;

	free(p);
	for (;;) {
		uint64_t now = mach_absolute_time();

		pthread_mutex_lock(&wait.call->lock);
		still = wait.call->generation == wait.generation;
		if (!still || now >= wait.call->deadline) {
			wait.call->running += still;
			wait.call->to_come -= !still;
			pthread_mutex_unlock(&wait.call->lock);
			break;
		}
		pthread_mutex_unlock(&wait.call->lock);
		usleep(200);
	}
	if (still) {
		wait.call->func(wait.call->p0, NULL);
		pthread_mutex_lock(&wait.call->lock);
		wait.call->running--;
		wait.call->to_come--;
		pthread_mutex_unlock(&wait.call->lock);
	}
	return NULL;
}

bool
thread_call_enter_delayed(thread_call_t call, uint64_t deadline)
{
	struct fake_call_wait *wait = malloc(sizeof(*wait));
	uint64_t now = mach_absolute_time();
	pthread_t thread;

	pthread_mutex_lock(&call->lock);
	call->generation++;
	call->deadline = now + (deadline > now ? (deadline - now) / fake_delay_divisor : 0);
	call->to_come++;
	wait->call = call;
	wait->generation = call->generation;
	pthread_mutex_unlock(&call->lock);
	pthread_create(&thread, NULL, thread_call_main, wait);
	pthread_detach(thread);
	return false;
}

bool
thread_call_enter(thread_call_t call)
{
	return thread_call_enter_delayed(call, 0);
}

bool
thread_call_cancel(thread_call_t call)
{
	pthread_mutex_lock(&call->lock);
	call->generation++;
	pthread_mutex_unlock(&call->lock);
	return true;
}

bool
thread_call_cancel_wait(thread_call_t call)
{
	bool runs;

	thread_call_cancel(call);
	do {
		pthread_mutex_lock(&call->lock);
		runs = call->running != 0;
		pthread_mutex_unlock(&call->lock);
		if (runs) {
			usleep(200);
		}
	} while (runs);
	return true;
}

bool
thread_call_free(thread_call_t call)
{
	unsigned now, to_come;

	pthread_mutex_lock(&call->lock);
	now = call->generation;
	to_come = call->to_come;
	pthread_mutex_unlock(&call->lock);
	/* (the threads of those that were cancelled look every 200 us: gone in a moment; one that was not stays) */
	for (int i = 0; to_come != 0 && i < 1000; i++) {
		usleep(200);
		pthread_mutex_lock(&call->lock);
		to_come = call->to_come;
		pthread_mutex_unlock(&call->lock);
	}
	if (to_come != 0 || call->generation != now) {
		fprintf(stderr, "FAIL: the kernel would panic: a thread call freed that is still to come\n");
		_exit(3);
	}
	free(call);
	return true;
}

void *kernel_map;

int
kmem_alloc_contig(void *map __unused, vm_offset_t *address, vm_size_t size, vm_offset_t mask, int max_pnum __unused,
    int pnum_mask __unused, int flags __unused, int tag __unused)
{
	void *memory = NULL;

	if (posix_memalign(&memory, mask + 1 > sizeof(void *) ? mask + 1 : sizeof(void *), size) != 0) {
		return KERN_FAILURE;
	}
	memset(memory, 0, size);
	*address = (vm_offset_t)memory;
	return KERN_SUCCESS;
}

/* (weak: a test that counts or refuses the allocations has its own) */
__attribute__((weak)) int
kmem_alloc(void *map, vm_offset_t *address, vm_size_t size, int flags, int tag)
{
	return kmem_alloc_contig(map, address, size, PAGE_MASK, 0, 0, flags, tag);
}

__attribute__((weak)) void kmem_free(void *map __unused, vm_offset_t address, vm_size_t size __unused) { free((void *)address); }

/* (each thread has a handle of its own, the one kernel_thread_start() gave for it) */
thread_t current_thread(void) { return (thread_t)(void *)pthread_self(); }

kern_return_t
thread_terminate(thread_t thread __unused)
{
	if (thread_start != NULL) {
		longjmp(*thread_start, 1);
	}
	pthread_exit(NULL);             /* (a thread not started by kernel_thread_start) */
}

void
nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result)
{
	*result = nanoseconds;          /* (the fake clock counts nanoseconds) */
}

unsigned fake_delay_divisor = 1;

/* ---- the cores ---------------------------------------------------------------------------------- */

unsigned fake_cores = 1, fake_core, fake_small_cores;

const ml_topology_info_t *
ml_get_topology_info(void)
{
	static ml_topology_info_t topology;

	topology.num_cpus = fake_cores > MAX_CPUS ? MAX_CPUS : fake_cores;
	for (unsigned i = 0; i < topology.num_cpus; i++) {
		topology.cpus[i].phys_id = i << 8;
		topology.cpus[i].l2_access_penalty = (fake_small_cores >> i) & 1;
	}
	return &topology;
}

void
clock_delay_until(uint64_t deadline)
{
	const uint64_t now = mach_absolute_time();

	if (deadline > now) {
		uint64_t nanoseconds = (deadline - now) / (fake_delay_divisor ? fake_delay_divisor : 1);
		struct timespec t = { (time_t)(nanoseconds / 1000000000ull), (long)(nanoseconds % 1000000000ull) };

		nanosleep(&t, NULL);
	}
}

void
delay_for_interval(uint32_t interval, uint32_t scale)
{
	uint64_t nanoseconds = (uint64_t)interval * scale / (fake_delay_divisor ? fake_delay_divisor : 1);
	struct timespec t = { (time_t)(nanoseconds / 1000000000ull), (long)(nanoseconds % 1000000000ull) };

	nanosleep(&t, NULL);
}

void
clock_get_calendar_microtime(clock_sec_t *seconds, clock_usec_t *micro)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	*seconds = (clock_sec_t)t.tv_sec;
	*micro = (clock_usec_t)(t.tv_nsec / 1000);
}
void
clock_get_calendar_nanotime(clock_sec_t *seconds, clock_nsec_t *nano)
{
	struct timespec t;

	clock_gettime(CLOCK_REALTIME, &t);
	*seconds = (clock_sec_t)t.tv_sec;
	*nano = (clock_nsec_t)t.tv_nsec;
}

static struct timespec started;

__attribute__((constructor)) static void
fake_kernel_started(void)
{
	clock_gettime(CLOCK_REALTIME, &started);
}

void
clock_get_boottime_nanotime(clock_sec_t *seconds, clock_nsec_t *nano)
{
	*seconds = (clock_sec_t)started.tv_sec;
	*nano = (clock_nsec_t)started.tv_nsec;
}

uint64_t
mach_continuous_time(void)
{
	return mach_absolute_time();
}

uint64_t
thread_tid(thread_t thread)
{
	return (uint64_t)(uintptr_t)thread;
}

bool ml_get_interrupts_enabled(void) { return false; }      /* (everything to the loader's log only) */

/* a line at once, as the kernel's loader_log_line does it under its lock */
void
loader_log_line(const char *line)
{
	pthread_mutex_lock(&big);
	for (const char *c = line; *c != 0; c++) {
		if (log_length + 1 < sizeof(log_text)) {
			log_text[log_length++] = *c;
			log_text[log_length] = 0;
		}
	}
	pthread_mutex_unlock(&big);
	if (getenv("BL_VERBOSE")) {
		fputs(line, stderr);
	}
}

void
loader_log_putc(char c)
{
	pthread_mutex_lock(&big);
	if (log_length + 1 < sizeof(log_text)) {
		log_text[log_length++] = c;
		log_text[log_length] = 0;
	}
	pthread_mutex_unlock(&big);
	if (getenv("BL_VERBOSE")) {
		fputc(c, stderr);
	}
}

bool
logged(const char *text)
{
	bool found;

	pthread_mutex_lock(&big);
	found = strstr(log_text, text) != NULL;
	pthread_mutex_unlock(&big);
	return found;
}

/* the log begun again, for a test that asks what one call said */
void
log_forget(void)
{
	pthread_mutex_lock(&big);
	log_length = 0;
	log_text[0] = 0;
	pthread_mutex_unlock(&big);
}

/* The device tree as the loader leaves it: /chosen with darwin-board, the test's `board` with its end.
 * A test that sets `board` to NULL has a loader that named none. */
__attribute__((weak)) int
SecureDTLookupEntry(const DTEntry search, const char *path, DTEntry *entry)
{
	(void)search;
	if (strcmp(path, "/chosen") != 0) {
		return kError;
	}
	*entry = (DTEntry)&board;
	return kSuccess;
}

static struct {
	const char *name;
	const void *value;
	unsigned int size;
} fake_chosen_props[16];
static unsigned fake_chosen_count;

void
fake_chosen_set(const char *name, const void *value, unsigned int size)
{
	for (unsigned i = 0; i < fake_chosen_count; i++) {
		if (strcmp(fake_chosen_props[i].name, name) == 0) {
			fake_chosen_props[i].value = value;
			fake_chosen_props[i].size = size;
			return;
		}
	}
	if (fake_chosen_count < sizeof(fake_chosen_props) / sizeof(fake_chosen_props[0])) {
		fake_chosen_props[fake_chosen_count].name = name;
		fake_chosen_props[fake_chosen_count].value = value;
		fake_chosen_props[fake_chosen_count].size = size;
		fake_chosen_count++;
	}
}

void
fake_chosen_clear(void)
{
	fake_chosen_count = 0;
}

__attribute__((weak)) int
SecureDTGetProperty(const DTEntry entry, const char *name, void const **value, unsigned int *size)
{
	if (entry != (DTEntry)&board) {
		return kError;
	}
	for (unsigned i = 0; i < fake_chosen_count; i++) {
		if (strcmp(fake_chosen_props[i].name, name) == 0) {
			*value = fake_chosen_props[i].value;
			*size = fake_chosen_props[i].size;
			return kSuccess;
		}
	}
	if (strcmp(name, "darwin-board") != 0 || board == NULL) {
		return kError;
	}
	*value = board;
	*size = (unsigned int)strlen(board) + 1;
	return kSuccess;
}

/* "name=value" among the boot-args, the value as it is written; false: there is none */
static bool
boot_argument(const char *name, char *text, size_t room)
{
	const size_t n = strlen(name);

	for (const char *a = boot_args; *a != 0;) {
		const char *const end = strchr(a, ' ');
		const size_t length = end ? (size_t)(end - a) : strlen(a);

		if (length > n && strncmp(a, name, n) == 0 && a[n] == '=') {
			const size_t size = length - n - 1 < room - 1 ? length - n - 1 : room - 1;

			memcpy(text, a + n + 1, size);
			text[size] = 0;
			return true;
		}
		a += length;
		while (*a == ' ') {
			a++;
		}
	}
	return false;
}

/* a number (decimal or 0x hex), or a string */
bool
PE_parse_boot_argn(const char *name, void *value, int size)
{
	char text[64];

	if (!boot_argument(name, text, sizeof(text))) {
		return false;
	}
	if ((text[0] >= '0' && text[0] <= '9') || (text[0] == '-' && text[1] >= '0' && text[1] <= '9')) {
		uint64_t number = strtoull(text, NULL, 0);

		memcpy(value, &number, (size_t)size < sizeof(number) ? (size_t)size : sizeof(number));
	} else {
		strncpy(value, text, (size_t)size);
		((char *)value)[size - 1] = 0;
	}
	return true;
}

/* a string whatever it begins with, as the kernel's own takes it: "02:11:..." is not the number 2 */
bool
PE_parse_boot_arg_str(const char *name, char *value, int size)
{
	return boot_argument(name, value, (size_t)size);
}

/* sysctl: a table by name ("_hw_backlight.level") */
static struct sysctl_oid *oids[64];
static int oid_count;

void
fake_sysctl_register(struct sysctl_oid *oid)
{
	oids[oid_count++] = oid;
}

static struct sysctl_oid *
oid_named(const char *name)
{
	for (int i = 0; i < oid_count; i++) {
		const char *dot = strrchr(oids[i]->name, '.');

		if (dot != NULL && strcmp(dot + 1, name) == 0) {
			return oids[i];
		}
	}
	fprintf(stderr, "no sysctl %s\n", name);
	exit(2);
}

int
sysctl_io_number(struct sysctl_req *req, long long value, size_t size, void *pointer, int *changed)
{
	if (req->oldptr != NULL) {
		memcpy(req->oldptr, &value, size);      /* (little-endian host: the low bytes) */
		req->oldidx = size;
	}
	if (req->newptr != NULL) {
		memcpy(pointer, req->newptr, size);
		if (changed != NULL) {
			*changed = 1;
		}
	}
	return 0;
}

/* XNU's: the int at arg1 read out and, given a new value, written (with arg1 NULL, arg2 read out alone) */
int
sysctl_handle_int(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int value = arg1 != NULL ? *(int *)arg1 : arg2;

	(void)oidp;
	if (arg1 == NULL && req->newptr != NULL) {
		return EPERM;
	}
	return sysctl_io_number(req, value, sizeof(int), arg1, NULL);
}

/* what a program writes, taken in (XNU's SYSCTL_IN): no more than it gave */
int
fake_sysctl_in(struct sysctl_req *req, void *data, size_t size)
{
	if (req->newptr == NULL || size > req->newlen) {
		return EINVAL;
	}
	memcpy(data, req->newptr, size);
	return 0;
}

int
fake_sysctl_out(struct sysctl_req *req, const void *data, size_t size)
{
	if (req->oldptr != NULL && size <= req->oldlen) {
		memcpy(req->oldptr, data, size);
	}
	req->oldidx = size;
	return 0;
}

int
fake_sysctl_string SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg2;
	return fake_sysctl_out(req, arg1, strlen(arg1) + 1);
}

int
sysctl_handle_string(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	return fake_sysctl_string(oidp, arg1, arg2, req);
}

uint32_t
get(const char *name)
{
	struct sysctl_oid *oid = oid_named(name);
	uint32_t value = 0;
	struct sysctl_req req = { NULL, 0, &value, sizeof(value), 0 };

	if (oid->handler != NULL) {
		oid->handler(oid, oid->arg1, oid->arg2, &req);
	} else {
		value = *(volatile uint32_t *)oid->arg1;
	}
	return value;
}

const char *
get_string(const char *name)
{
	static char text[32 * 1024];
	struct sysctl_oid *oid = oid_named(name);
	struct sysctl_req req = { NULL, 0, text, sizeof(text), 0 };

	oid->handler(oid, oid->arg1, oid->arg2, &req);
	return text;
}

void
set(const char *name, uint32_t value)
{
	struct sysctl_oid *oid = oid_named(name);
	struct sysctl_req req = { &value, sizeof(value), NULL, 0, 0 };

	if (!(oid->flags & CTLFLAG_ANYBODY)) {
		fprintf(stderr, "sysctl %s is not writable by Darwin's processes\n", name);
		exit(2);
	}
	oid->handler(oid, oid->arg1, oid->arg2, &req);
}


uint64_t
get64(const char *name)
{
	return *(volatile uint64_t *)oid_named(name)->arg1;
}

int
try_as_root(const char *name, int32_t value)
{
	struct sysctl_oid *oid = oid_named(name);
	struct sysctl_req req = { &value, sizeof(value), NULL, 0, 0 };

	return oid->handler(oid, oid->arg1, oid->arg2, &req);
}

int
write_text(const char *name, const char *text)
{
	struct sysctl_oid *oid = oid_named(name);
	struct sysctl_req req = { text, strlen(text), NULL, 0, 0 };

	return oid->handler(oid, oid->arg1, oid->arg2, &req);
}

/* a sysctl root may write (no CTLFLAG_ANYBODY): a plain number */
void
set_as_root(const char *name, int32_t value)
{
	struct sysctl_oid *oid = oid_named(name);

	if (oid->handler != NULL) {
		struct sysctl_req req = { &value, sizeof(value), NULL, 0, 0 };

		oid->handler(oid, oid->arg1, oid->arg2, &req);
	} else {
		*(volatile int32_t *)oid->arg1 = value;
	}
}

/* ---- what the touch drivers say when nobody answers (board/drivers.c): a test that looks at it has its own ----------- */

__attribute__((weak)) void darwin_touch_absent(uint32_t feature __unused) { }

/* ---- the interrupt controller (<sys/board/irq.h>): four lines, raised by the test ------------------------------------------------- */

static struct {
	uint32_t intid;
	void (*handler)(void *context, uint32_t intid);
	void *context;
	bool masked;
	uint64_t count;
} spis[4];
static pthread_mutex_t spi_lock = PTHREAD_MUTEX_INITIALIZER;    /* (held while a handler runs: a detach waits for it) */
bool fake_spi_refuse;

static int
spi_find(uint32_t intid)
{
	for (unsigned i = 0; i < sizeof(spis) / sizeof(spis[0]); i++) {
		if (spis[i].intid == intid) {
			return (int)i;
		}
	}
	return -1;
}

__attribute__((weak)) kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	kern_return_t result = KERN_FAILURE;
	int slot;

	(void)edge;
	pthread_mutex_lock(&spi_lock);
	if (!fake_spi_refuse && intid >= 32 && spi_find(intid) < 0 && (slot = spi_find(0)) >= 0) {
		spis[slot].intid = intid;
		spis[slot].handler = handler;
		spis[slot].context = context;
		spis[slot].masked = false;
		spis[slot].count = 0;
		result = KERN_SUCCESS;
	}
	pthread_mutex_unlock(&spi_lock);
	return result;
}

__attribute__((weak)) void
gic_v3_spi_detach(uint32_t intid)
{
	int slot;

	pthread_mutex_lock(&spi_lock);
	if ((slot = spi_find(intid)) >= 0) {
		spis[slot].intid = 0;
	}
	pthread_mutex_unlock(&spi_lock);
}

static void
spi_mask(uint32_t intid, bool masked)
{
	const int slot = spi_find(intid);               /* (called by the handler too: without the lock) */

	if (slot >= 0) {
		spis[slot].masked = masked;
	}
}

__attribute__((weak)) void gic_v3_spi_mask(uint32_t intid) { spi_mask(intid, true); }
__attribute__((weak)) void gic_v3_spi_unmask(uint32_t intid) { spi_mask(intid, false); }

__attribute__((weak)) uint64_t
gic_v3_spi_count(uint32_t intid)
{
	const int slot = spi_find(intid);

	return slot < 0 ? 0 : spis[slot].count;
}

bool
fake_spi_raise(uint32_t intid)
{
	bool handled = false;
	int slot;

	pthread_mutex_lock(&spi_lock);
	if ((slot = spi_find(intid)) >= 0 && !spis[slot].masked) {
		spis[slot].count++;
		spis[slot].handler(spis[slot].context, intid);
		handled = true;
	}
	pthread_mutex_unlock(&spi_lock);
	return handled;
}
