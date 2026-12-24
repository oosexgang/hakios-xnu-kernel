/*
 * Darwin GSI: the phone's Mali through Arm's kbase, the Arcturus way (osfmk/gsi/gsi_gpu.h, GSI_GPU_KIND_KBASE).
 *
 * The GPU is Linux's: kbase has it, as it has it for the phone's own Vulkan and GL. darwin-gpud (gsi/gpud/kbase.cpp)
 * is the kernel's hands on it there: it puts memory into the GPU's address space -- kbase's own (ALLOC), pages of the
 * machine's (MAP) -- and runs the job chains it is given, each submission's after the one before. kbase chooses every
 * GPU address, so each comes back in the answer.
 *
 * The region gpud made is the GPU's for good and every process's: its first page is gpud's (struct gsi_gpu_kbase_page:
 * what the GPU is, as panfrost's GET_PARAM says it, and the last submission it has finished, which the kernel reads as
 * the phones' read their fence word); from `window` on it is the kernel's to give out, at the GPU's address
 * region_gpu + offset, with no call. Nothing caches it. The machine's own pages the processors do cache and the Mali
 * does not see in their caches (the page's coherent 0): what a core wrote is cleaned out before a job reads it, and
 * what the GPU wrote dropped before a core reads it (darwin_gpu_to_memory()).
 *
 * Calls are made under the caller's lock, one at a time -- but for gsi_mali_wait() and gsi_mali_done(), which take
 * none.
 *
 * Boot-arg gsi_mali_test=1: as the GPU is taken, the whole road without a program of the system's on it -- write-value
 * jobs into the region, into kbase's memory and into two pages of the kernel's (half of them written by a core
 * before), each word read back; then submissions timed.
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/board/input.h>
#include <sys/board/gpu.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <IOKit/IOReturn.h>

#include "../../../osfmk/gsi/gsi_gpu.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern void delay_for_interval(uint32_t interval, uint32_t scale_factor);

#define MALI_GONE       (-32)                   /* (Linux's EPIPE: gpud's channels are gone) */
#define RUNS_MAX        (GSI_GPU_STRUCT_MAX / sizeof(struct gsi_gpu_kbase_run))

static volatile struct gsi_gpu_kbase_page *mp;  /* gpud's page */
static bool mali_gone, mali_stopped;
static uint32_t mali_fence;                     /* the last submission's number */
static uint64_t mali_calls_failed, mali_maps, mali_runs_sent;
/* (the calls' time: for a channel to be free, then in it to gpud's answer; worst of each) */
static uint64_t mali_calls, mali_take_ticks, mali_take_worst, mali_in_ticks, mali_in_worst;
static uint64_t us_of(uint64_t ticks);
static struct gsi_gpu_kbase_run *runs;          /* the buffer being entered: its pages' runs not yet sent */
static struct {
	bool open, failed, read_only;
	uint64_t bytes;                         /* its size */
	uint64_t total;                         /* bytes of it come in so far */
	uint64_t sent;                          /* ... of those, sent to gpud */
	uint32_t runs;                          /* in runs[] */
	uint64_t name;
} building;

/* one call of gpud's: 0, or Linux's -errno; OUT (may be NULL) its first scalar out */
static int
mali_call(uint32_t selector, const uint64_t *a, uint32_t n, const void *data, uint32_t bytes, uint64_t *out)
{
	struct gsi_gpu_channel *ch;
	struct gsi_gpu_msg *m;
	int r;

	const uint64_t asked = mach_absolute_time();
	uint64_t took;

	if (mali_gone || (ch = gsi_gpu_take()) == NULL) {
		mali_gone = true;
		return MALI_GONE;
	}
	took = mach_absolute_time();
	m = gsi_gpu_message(ch);
	bzero(m, sizeof(*m));
	m->op = GSI_GPU_CALL;
	m->selector = selector;
	m->nscalars = (uint16_t)n;
	memcpy(m->a, a, n * sizeof(a[0]));
	m->bytes = bytes;
	if (bytes != 0) {
		memcpy(m + 1, data, bytes);
	}
	r = gsi_gpu_exchange(ch, NULL, NULL) == kIOReturnSuccess ? m->ret : MALI_GONE;
	if (r == 0 && out != NULL) {
		*out = m->nscalars >= 1 ? m->a[0] : 0;
	}
	gsi_gpu_give(ch);
	if (selector != GSI_GPU_KBASE_WAIT) {   /* (a wait's time is the GPU's) */
		const uint64_t now = mach_absolute_time();

		os_atomic_inc(&mali_calls, relaxed);
		os_atomic_add(&mali_take_ticks, took - asked, relaxed);
		os_atomic_add(&mali_in_ticks, now - took, relaxed);
		if (took - asked > mali_take_worst) {
			mali_take_worst = took - asked;
		}
		if (now - took > mali_in_worst) {
			mali_in_worst = now - took;
		}
	}
	if (r == MALI_GONE && !mali_gone) {
		mali_gone = true;
		printf("gsi-mali: darwin-gpud is gone: the GPU with it\n");
	}
	if (r != 0 && !(selector == GSI_GPU_KBASE_WAIT && r == -110)) { /* (Linux's ETIMEDOUT: a wait's answer) */
		mali_calls_failed++;
	}
	return r;
}

static bool
mali_ready(void)
{
	return mp != NULL && !mali_gone && !mali_stopped && mp->state == GSI_GPU_KBASE_READY;
}

const volatile struct gsi_gpu_kbase_page *
gsi_mali_page(void)
{
	return mp;
}

void *
gsi_mali_region(uint64_t offset, uint64_t bytes)
{
	if (mp == NULL || bytes == 0 || ((offset | bytes) & PAGE_MASK) != 0 || offset > mp->region_bytes ||
	    bytes > mp->region_bytes - offset) {
		return NULL;
	}
	return (void *)ml_io_map((vm_offset_t)(GSI_GPU_REGION_PHYS + offset), (vm_size_t)bytes);
}

int
gsi_mali_alloc(uint64_t bytes, uint32_t kind, uint64_t initial, uint64_t *gpu)
{
	uint64_t a[3] = { bytes, kind, initial };

	*gpu = 0;
	return mali_ready() ? mali_call(GSI_GPU_KBASE_ALLOC, a, 3, NULL, 0, gpu) : MALI_GONE;
}

int
gsi_mali_write(uint64_t gpu, uint64_t offset, const void *data, uint32_t bytes)
{
	int r = 0;

	for (uint32_t done = 0; done < bytes && r == 0;) {
		const uint32_t n = MIN(bytes - done, (uint32_t)GSI_GPU_STRUCT_MAX);
		uint64_t a[2] = { gpu, offset + done };

		r = mali_ready() ? mali_call(GSI_GPU_KBASE_WRITE, a, 2, (const uint8_t *)data + done, n, NULL) : MALI_GONE;
		done += n;
	}
	return r;
}

int
gsi_mali_free(uint64_t gpu, uint32_t after)
{
	uint64_t a[2] = { gpu, after };

	return mali_ready() ? mali_call(GSI_GPU_KBASE_FREE, a, 2, NULL, 0, NULL) : MALI_GONE;
}

/* the runs gathered so far to gpud: the buffer's pages from building.sent on */
static int
mali_send_runs(bool last, uint64_t *gpu)
{
	uint64_t a[4] = {
		building.bytes, building.sent, (building.read_only ? GSI_GPU_KBASE_READ_ONLY : 0) | (last ? GSI_GPU_KBASE_LAST : 0),
		building.name,
	};
	uint64_t bytes = 0;
	int r;

	for (uint32_t i = 0; i < building.runs; i++) {
		bytes += runs[i].bytes;
	}
	r = mali_call(GSI_GPU_KBASE_MAP, a, 4, runs, building.runs * (uint32_t)sizeof(runs[0]), gpu);
	mali_runs_sent += building.runs;
	building.sent += bytes;
	building.runs = 0;
	return r;
}

int
gsi_mali_map_begin(uint64_t bytes, bool read_only)
{
	if (!mali_ready() || runs == NULL) {
		return MALI_GONE;
	}
	if (bytes == 0 || (bytes & 4095) != 0) {
		return -EINVAL;
	}
	bzero(&building, sizeof(building));
	building.open = true;
	building.read_only = read_only;
	building.bytes = bytes;
	building.name = ++mali_maps;
	return 0;
}

int
gsi_mali_map_run(uint64_t phys, uint64_t bytes)
{
	struct gsi_gpu_kbase_run *last;
	int r;

	if (!building.open || building.failed) {
		return -EINVAL;
	}
	if (((phys | bytes) & 4095) != 0 || bytes == 0 || bytes > building.bytes - building.total) {
		building.failed = true;
		return -EINVAL;
	}
	last = building.runs != 0 ? &runs[building.runs - 1] : NULL;
	if (last != NULL && last->phys + last->bytes == phys) {
		last->bytes += bytes;
	} else {
		if (building.runs == RUNS_MAX && (r = mali_send_runs(false, NULL)) != 0) {
			building.failed = true;
			return r;
		}
		runs[building.runs].phys = phys;
		runs[building.runs].bytes = bytes;
		building.runs++;
	}
	building.total += bytes;
	return 0;
}

int
gsi_mali_map_end(uint64_t *gpu)
{
	int r;

	*gpu = 0;
	if (!building.open) {
		return -EINVAL;
	}
	building.open = false;
	if (building.failed || building.total != building.bytes) {
		return -EINVAL;
	}
	r = mali_send_runs(true, gpu);
	if (r != 0) {
		printf("gsi-mali: a buffer of %llu KB of the machine's pages not entered: %d\n", building.bytes >> 10, r);
	}
	return r;
}

uint32_t
gsi_mali_submit(const struct gsi_gpu_kbase_chain *chains, uint32_t count)
{
	uint64_t a[2];
	int r;

	if (count == 0 || count > GSI_GPU_KBASE_CHAINS || !mali_ready()) {
		return 0;
	}
	if (++mali_fence == 0) {
		mali_fence = 1;
	}
	a[0] = mali_fence;
	a[1] = count;
	r = mali_call(GSI_GPU_KBASE_SUBMIT, a, 2, chains, count * (uint32_t)sizeof(chains[0]), NULL);
	if (r == MALI_GONE) {
		mali_fence--;
		return 0;
	}
	/* (one kbase did not take is retired in its turn without having run: gpud said why) */
	return mali_fence;
}

/* until submission NUMBER is done, MS milliseconds at most, the thread asleep in gpud's channel: whether it is */
bool
gsi_mali_wait(uint32_t number, uint32_t ms)
{
	uint64_t a[2] = { number, ms };

	if (gsi_mali_done(number) || !mali_ready()) {
		return gsi_mali_done(number);
	}
	(void)mali_call(GSI_GPU_KBASE_WAIT, a, 2, NULL, 0, NULL);
	return gsi_mali_done(number);
}

bool
gsi_mali_done(uint32_t number)
{
	return mali_gone || mp == NULL || (int32_t)(mp->retired - number) >= 0;
}

uint32_t
gsi_mali_fault(uint32_t number)
{
	if (mp == NULL || mp->version < 3) {
		return 0;
	}
	const uint32_t count = mp->fault_count;
	const uint32_t kept = count < GSI_GPU_KBASE_FAULTS ? count : GSI_GPU_KBASE_FAULTS;

	for (uint32_t i = 1; i <= kept; i++) {
		const uint32_t at = (count - i) % GSI_GPU_KBASE_FAULTS;

		if (mp->fault_number[at] == number) {
			return mp->fault_event[at];
		}
	}
	return 0;
}

uint32_t
gsi_mali_last(void)
{
	return mali_fence;
}

/* ---- gsi_mali_test=1 ---- */

/* a chain of COUNT write-value jobs at JOBS (at the GPU's JOBS_GPU), job i writing WORD + i at TARGET + 4 i */
static void
write_values(volatile uint32_t *jobs, uint64_t jobs_gpu, uint64_t target, uint32_t word, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		volatile uint32_t *j = jobs + 16 * i;
		const uint64_t next = i + 1 < count ? jobs_gpu + 64 * (uint64_t)(i + 1) : 0;
		const uint64_t at = target + 4 * (uint64_t)i;

		for (int k = 0; k < 16; k++) {
			j[k] = 0;
		}
		j[4] = 1u | 2u << 1 | (i + 1) << 16;    /* a 64-bit descriptor, type 2 (write value), index i + 1 */
		j[6] = (uint32_t)next;
		j[7] = (uint32_t)(next >> 32);
		j[8] = (uint32_t)at;
		j[9] = (uint32_t)(at >> 32);
		j[10] = 6;                              /* immediate, 32 bits */
		j[12] = word + i;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static uint64_t
us_of(uint64_t ticks)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(ticks, &ns);
	return ns / 1000;
}

static bool
test_wait(uint32_t which, uint32_t ms)
{
	for (uint32_t i = 0; i < ms * 10; i++) {
		if (gsi_mali_done(which)) {
			return true;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return gsi_mali_done(which);
}

/*
 * the chain at JC given and waited for: true if it was done, and no chain faulted. With WATCH, its COUNT words read over
 * and over by this core while the GPU works (into SEEN), as a reader polling memory the GPU writes does: lines of them
 * stay in its cache, from before the GPU wrote, unless dropped after.
 */
static bool
test_run(uint64_t jc, const volatile uint32_t *watch, uint32_t count, uint32_t *seen)
{
	struct gsi_gpu_kbase_chain c = { .jc = jc };
	const uint32_t faults = mp->faults;
	const uint32_t which = gsi_mali_submit(&c, 1);
	const uint64_t began = mach_absolute_time();

	if (which != 0 && watch != NULL) {
		while (!gsi_mali_done(which) && us_of(mach_absolute_time() - began) < 2000000) {
			for (uint32_t i = 0; i < count; i++) {
				*seen |= watch[i];
			}
		}
	}
	return which != 0 && test_wait(which, 2000) && mp->faults == faults;
}

static uint32_t
test_right(const volatile uint32_t *w, uint32_t word, uint32_t count)
{
	uint32_t right = 0;

	for (uint32_t i = 0; i < count; i++) {
		right += w[i] == word + i;
	}
	return right;
}

static void
selftest(void)
{
	volatile uint32_t *area = gsi_mali_region(mp->window, 1 << 20);
	const uint64_t area_gpu = mp->region_gpu + mp->window;
	vm_offset_t pages = 0;
	uint64_t began, each_max = 0, priv = 0, heap = 0, code = 0, mapped = 0;
	uint32_t right, which = 0, seen = 0;
	bool done, passed;
	int r;

	if (area == NULL) {
		printf("gsi-mali: test: the region's window not mapped\n");
		return;
	}
	/* the region: written by the GPU, read where every core reads it */
	began = mach_absolute_time();
	write_values(area, area_gpu, area_gpu + 0x10000, 0xc0de0000, 64);
	done = test_run(area_gpu, NULL, 0, NULL);
	right = test_right(area + 0x4000, 0xc0de0000, 64);
	printf("gsi-mali: test: %s after %llu us; %u of 64 words written by the GPU into the region are right\n",
	    done ? "done" : "NOT DONE", us_of(mach_absolute_time() - began), right);
	passed = done && right == 64;

	/* kbase's own memory: made, written (code by gpud, the rest by the GPU), let go */
	r = gsi_mali_alloc(1 << 20, GSI_GPU_KBASE_MEM_PRIVATE, 0, &priv);
	if (r == 0) {
		r = gsi_mali_alloc(64 << 20, GSI_GPU_KBASE_MEM_HEAP, 2 << 20, &heap);
	}
	if (r == 0) {
		r = gsi_mali_alloc(1 << 16, GSI_GPU_KBASE_MEM_CODE, 0, &code);
	}
	if (r == 0) {
		static const uint8_t nothing[256];

		r = gsi_mali_write(code, 0, nothing, sizeof(nothing));
	}
	if (r == 0) {
		write_values(area, area_gpu, priv + 4096, 0xbeef0000, 16);
		done = test_run(area_gpu, NULL, 0, NULL);
	}
	printf("gsi-mali: test: kbase's memory (private %#llx, heap %#llx, code %#llx): %s (%d)\n", priv, heap, code,
	    r == 0 && done ? "made and written" : "NOT", r);
	passed = passed && r == 0 && done;
	if (priv != 0) {
		(void)gsi_mali_free(priv, gsi_mali_last());
	}
	if (heap != 0) {
		(void)gsi_mali_free(heap, gsi_mali_last());
	}
	if (code != 0) {
		(void)gsi_mali_free(code, 0);
	}

	/*
	 * two pages of the kernel's as the GPU's (the machine's memory, which the processors cache and the GPU does not see
	 * in their caches): the first half of the words written by a core before (cleaned out of the caches before the
	 * submission), the other half read by it over and over while the GPU writes (dropped from them after)
	 */
	if (kmem_alloc(kernel_map, &pages, 2 * PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		printf("gsi-mali: test: no pages of the kernel's\n");
		return;
	}
	volatile uint32_t *t = (volatile uint32_t *)pages;
	r = gsi_mali_map_begin(2 * PAGE_SIZE, false);
	for (uint32_t i = 0; i < 2 && r == 0; i++) {
		r = gsi_mali_map_run(kvtophys(pages + i * PAGE_SIZE), PAGE_SIZE);
	}
	if (r == 0) {
		r = gsi_mali_map_end(&mapped);
	}
	if (r == 0) {
		/* (written after the pages were entered: kbase cleans the caches of pages it takes, which would hide it) */
		for (uint32_t i = 0; i < 64; i++) {
			t[i] = 0x55550000 | i;
		}
		darwin_gpu_to_memory((void *)pages, 64 * 4);
		began = mach_absolute_time();
		write_values(area, area_gpu, mapped, 0xfeed0000, 128);
		done = test_run(area_gpu, t + 64, 64, &seen);
		darwin_gpu_to_memory((void *)pages, 2 * PAGE_SIZE);
		right = test_right(t, 0xfeed0000, 128);
		printf("gsi-mali: test: %s after %llu us; %u of 128 words written by the GPU into two pages of the kernel's are "
		    "right (word 0 %#x, word 64 %#x; the half written before %#x, the other read as %#x)\n",
		    done ? "done" : "NOT DONE", us_of(mach_absolute_time() - began), right, t[0], t[64], 0x55550000u, seen);
		passed = passed && done && right == 128;
		(void)gsi_mali_free(mapped, gsi_mali_last());
	} else {
		printf("gsi-mali: test: two pages of the kernel's not entered: %d\n", r);
		passed = false;
	}

	/*
	 * the road's time: a chain given and waited for, 200 times; then 500 at once, each its own. (The GPU writes a job's
	 * end into its header, so a job is written again for each run, as a driver writes its descriptors anew.)
	 */
	began = mach_absolute_time();
	done = true;
	for (uint32_t i = 0; i < 200 && done; i++) {
		uint64_t t0 = mach_absolute_time();

		write_values(area, area_gpu, area_gpu + 0x10000, i, 1);
		done = test_run(area_gpu, NULL, 0, NULL);
		t0 = mach_absolute_time() - t0;
		each_max = t0 > each_max ? t0 : each_max;
	}
	right = test_right(area + 0x4000, 199, 1);
	printf("gsi-mali: test: 200 submissions, each waited for: %s, %llu us each, at worst %llu us\n",
	    !done ? "ONE NOT DONE" : right ? "all done" : "the last's word NOT written",
	    us_of(mach_absolute_time() - began) / 200, us_of(each_max));
	passed = passed && done && right == 1;
	for (uint32_t i = 0; i < 500; i++) {
		write_values(area + 16 * i, area_gpu + 64 * (uint64_t)i, area_gpu + 0x10000 + 4 * (uint64_t)i, 0xa0000000 + i, 1);
	}
	began = mach_absolute_time();
	for (uint32_t i = 0; i < 500; i++) {
		struct gsi_gpu_kbase_chain c = { .jc = area_gpu + 64 * (uint64_t)i };

		which = gsi_mali_submit(&c, 1);
		if (which == 0) {
			break;
		}
	}
	done = which != 0 && test_wait(which, 5000);
	right = test_right(area + 0x4000, 0xa0000000, 500);
	printf("gsi-mali: test: 500 submissions at once: %s after %llu us, %u of 500 words right\n",
	    done ? "all done" : "NOT ALL DONE", us_of(mach_absolute_time() - began), right);
	passed = passed && done && right == 500;
	/* (the pages go once the GPU is done with them: gpud lets their mapping go at the last submission's end) */
	(void)test_wait(gsi_mali_last(), 2000);
	kmem_free(kernel_map, pages, 2 * PAGE_SIZE);
	for (uint32_t i = 0; i < (1 << 20) / 4; i++) {
		area[i] = 0;
	}
	printf("gsi-mali: test %s (%u faults, %llu calls failed)\n", passed ? "passed" : "FAILED", mp->faults,
	    mali_calls_failed);
}

extern int GsiMaliReport(char *out, size_t room);       /* (gsi/iokit/GsiMali.cpp: DarwinMali's own) */

static int
sysctl_gsi_mali SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[2048];
	int n;

	if (mp == NULL) {
		n = snprintf(text, sizeof(text), "%s", gsi_gpu_kind() == GSI_GPU_KIND_KBASE ? "kbase's page not readable" :
		    "not kbase's: another GPU, or none");
	} else {
		n = snprintf(text, sizeof(text), "gpud %u: %s, state %u; submissions %u, given %u, finished %u; %u faults; "
		    "GPU busy %llu ms on %u; %llu allocations (%llu MB), %llu mappings (%llu MB); region %llu MB at %#llx; "
		    "%llu calls failed, %llu buffers entered, %llu runs", mp->pid, (const char *)mp->name, mp->state,
		    mali_fence, mp->submitted, mp->retired, mp->faults, mp->gpu_nanoseconds / 1000000, mp->timed,
		    mp->allocated, mp->allocated_bytes >> 20, mp->mapped, mp->mapped_bytes >> 20, mp->region_bytes >> 20,
		    mp->region_gpu, mali_calls_failed, mali_maps, mali_runs_sent);
		if (n > 0 && n < (int)sizeof(text) - 32 && mali_calls != 0) {
			n += snprintf(text + n, sizeof(text) - (size_t)n, "; %llu calls (but waits): %llu us each for a channel, at "
			    "worst %llu; %llu us each in it, at worst %llu", mali_calls, us_of(mali_take_ticks) / mali_calls,
			    us_of(mali_take_worst), us_of(mali_in_ticks) / mali_calls, us_of(mali_in_worst));
		}
		if (n > 0 && n < (int)sizeof(text) - 32) {
			n += snprintf(text + n, sizeof(text) - (size_t)n, "; DarwinMali: ");
			n += GsiMaliReport(text + n, sizeof(text) - (size_t)n);
		}
	}
	return SYSCTL_OUT(req, text, (size_t)MIN(n, (int)sizeof(text) - 1) + 1);
}
SYSCTL_DECL(_kern_darwin);
SYSCTL_PROC(_kern_darwin, OID_AUTO, gsi_mali, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_gsi_mali, "A",
    "the phone's Mali through darwin-gpud and kbase: its numbers");

/*
 * Where gpud said its GPU is kbase's (osfmk/gsi/gsi_gpu.c, gsi_gpu_kind()): its page read, and with gsi_mali_test=1 the
 * test run. True: so.
 */
bool
darwin_gsi_mali_start(void)
{
	static bool once, started;
	uint32_t test = 0;

	if (once) {
		return started;
	}
	once = true;
	if (gsi_gpu_kind() != GSI_GPU_KIND_KBASE || gsi_gpu_region_size() < GSI_GPU_KBASE_PAGE) {
		return false;
	}
	_Static_assert(sizeof(struct gsi_gpu_kbase_page) <= GSI_GPU_KBASE_PAGE, "the page");
	mp = (volatile struct gsi_gpu_kbase_page *)ml_io_map((vm_offset_t)GSI_GPU_REGION_PHYS, (vm_size_t)GSI_GPU_KBASE_PAGE);
	runs = kalloc_data(GSI_GPU_STRUCT_MAX, Z_WAITOK | Z_ZERO);
	if (mp == NULL || runs == NULL || mp->magic != GSI_GPU_KBASE_MAGIC || mp->version != GSI_GPU_KBASE_VERSION ||
	    mp->state != GSI_GPU_KBASE_READY || mp->region_bytes != gsi_gpu_region_size() || mp->window < GSI_GPU_KBASE_PAGE) {
		printf("gsi-mali: no page of gpud's version %u (magic %#llx, version %u, state %u): no GPU\n", GSI_GPU_KBASE_VERSION,
		    mp != NULL ? mp->magic : 0, mp != NULL ? mp->version : 0, mp != NULL ? mp->state : 0);
		mp = NULL;
		return false;
	}
	mali_fence = mp->submitted;
	printf("gsi-mali: darwin-gpud %u has the GPU for the kernel: %s (GPU_ID %#llx, cores %#llx, kbase %u.%u)\n", mp->pid,
	    (const char *)mp->name, mp->param[0] << 16 | mp->param[1], mp->param[2], mp->kbase_major, mp->kbase_minor);
	printf("gsi-mali: the region %llu MB at the GPU's %#llx, the kernel's from %#llx; the display's memory %s; %s\n",
	    mp->region_bytes >> 20, mp->region_gpu, mp->window, mp->scanout_gpu != 0 ? "the GPU's" : "not the GPU's",
	    mp->coherent ? "coherent" : "not coherent: the caches are cleaned for it");
	started = true;
	(void)PE_parse_boot_argn("gsi_mali_test", &test, sizeof(test));
	if (test != 0) {
		selftest();     /* (no program has the GPU yet) */
	}
	return true;
}
