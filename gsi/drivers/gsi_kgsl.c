/*
 * Darwin GSI: the phone's Adreno through Linux's kgsl, for Arcturus Engine (osfmk/gsi/gsi_gpu.h, GSI_GPU_KIND_KGSL).
 *
 * The GPU is Linux's: kgsl has it, as it has it for the phone's own Vulkan and GL. darwin-gpud (gsi/gpud/kgsl.cpp)
 * is the kernel's hands on it there: what DarwinGPU (iokit/Kernel/BoardGPU.cpp) would have bsd/dev/board/adreno.c do
 * to the GPU itself on a phone of Darwin's own -- enter a buffer of the machine's pages into the GPU's address space at
 * the address the kernel gave it, take it out, run command buffers -- this file asks gpud on the GPU's channels, and
 * gpud does it with kgsl's requests, as Mesa's Turnip does on Android. The buffers' addresses are still the kernel's to
 * give (adreno.c's allocator), out of the range gpud holds for them; gpud makes that range of its own address space
 * the machine's pages (no copy) and gives kgsl that memory to use at the same addresses on the GPU.
 *
 * What the kernel waits on is read, not asked: gpud's page (the GPU's region, one page) says the last submission
 * kgsl has finished, which darwin_gpu_done() compares as the phones compare their fence word. Calls are made under
 * DarwinGPU's lock, one at a time, as adreno.c's are.
 *
 * Boot-arg gsi_kgsl_test=1: before DarwinGPU starts, two pages of the kernel's as the GPU's, a word written by the GPU
 * into one of them and read back, submissions timed -- the whole road, without a program of the system's on it.
 */
#include <kern/kalloc.h>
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
extern uint64_t gsi_display_memory(uint64_t *phys);    /* (osfmk/gsi/gsi_console.c) */

#define KGSL_GONE       (-32)                   /* (Linux's EPIPE: gpud's channels are gone) */
#define RUNS_MAX        (GSI_GPU_STRUCT_MAX / sizeof(struct gsi_gpu_kgsl_run))

static volatile struct gsi_gpu_kgsl_page *kp;   /* gpud's page */
static bool kgsl_gone, kgsl_stopped;
static uint32_t kgsl_fence;                     /* the last submission's number */
static uint64_t kgsl_buffers_refused, kgsl_calls_failed, kgsl_runs_sent, kgsl_maps_sent;
static struct gsi_gpu_kgsl_run *runs;           /* the buffer being entered: its pages' runs not yet sent */
static struct gsi_gpu_kgsl_ib ibs[GSI_GPU_KGSL_IBS];
static struct {                                 /* the last submissions' first command buffers, by their numbers */
	uint64_t address;
	uint32_t fence, words;
} given[64];
static struct {
	bool open, failed, read_only;
	uint64_t start;                         /* its address */
	uint64_t total;                         /* bytes of it come in so far */
	uint64_t sent;                          /* ... of those, sent to gpud */
	uint32_t runs;                          /* in runs[] */
} building;

/* one call of gpud's: 0, or Linux's -errno */
static int
kgsl_call(uint32_t selector, const uint64_t *a, uint32_t n, const void *data, uint32_t bytes)
{
	struct gsi_gpu_channel *ch;
	struct gsi_gpu_msg *m;
	int r;

	if (kgsl_gone || (ch = gsi_gpu_take()) == NULL) {
		kgsl_gone = true;
		return KGSL_GONE;
	}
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
	r = gsi_gpu_exchange(ch, NULL, NULL) == kIOReturnSuccess ? m->ret : KGSL_GONE;
	gsi_gpu_give(ch);
	if (r == KGSL_GONE && !kgsl_gone) {
		kgsl_gone = true;
		printf("gsi-kgsl: darwin-gpud is gone: the GPU with it\n");
	}
	if (r != 0) {
		kgsl_calls_failed++;
	}
	return r;
}

static bool
kgsl_ready(void)
{
	return kp != NULL && !kgsl_gone && !kgsl_stopped && kp->state == GSI_GPU_KGSL_READY;
}

/* msm's GET_PARAM, as kgsl says the GPU is (VA_START and VA_SIZE: adreno.c's) */
static bool
kgsl_parameter(uint32_t which, uint64_t *value)
{
	switch (which) {
	case 0x01:                              /* GPU_ID: none, the chip ID says it */
	case 0x08:                              /* PP_PGTABLE */
	case 0x0a:                              /* SUSPENDS */
	case 0x11:                              /* RAYTRACING */
		*value = 0;
		return true;
	case 0x02:                              /* GMEM_SIZE */
		*value = kp->gmem_bytes;
		return true;
	case 0x03:                              /* CHIP_ID */
		*value = kp->chip_id;
		return true;
	case 0x04:                              /* MAX_FREQ */
		*value = kp->max_hz;
		return true;
	case 0x05:                              /* TIMESTAMP */
		*value = mach_absolute_time();
		return true;
	case 0x06:                              /* GMEM_BASE */
		*value = kp->gmem_base;
		return true;
	case 0x07:                              /* PRIORITIES */
		*value = 1;
		return true;
	case 0x09:                              /* FAULTS */
		*value = kp->faults;
		return true;
	case 0x10:                              /* HIGHEST_BANK_BIT */
		*value = kp->highest_bank_bit;
		return true;
	case 0x12:                              /* UBWC_SWIZZLE */
		*value = kp->ubwc_swizzle;
		return true;
	case 0x13:                              /* MACROTILE_MODE */
		*value = kp->macrotile_mode;
		return true;
	default:
		return false;
	}
}

/* the runs gathered so far to gpud: the buffer's pages from building.sent on */
static bool
kgsl_send_runs(bool last)
{
	uint64_t a[4] = {
		building.start, building.total, building.sent,
		(building.read_only ? GSI_GPU_KGSL_READ_ONLY : 0) | (last ? GSI_GPU_KGSL_LAST : 0),
	};
	uint64_t bytes = 0;
	int r;

	for (uint32_t i = 0; i < building.runs; i++) {
		bytes += runs[i].bytes;
	}
	r = kgsl_call(GSI_GPU_KGSL_MAP, a, 4, runs, building.runs * (uint32_t)sizeof(runs[0]));
	kgsl_runs_sent += building.runs;
	kgsl_maps_sent++;
	building.sent += bytes;
	building.runs = 0;
	if (r != 0) {
		printf("gsi-kgsl: the buffer at %#llx (%llu KB so far) not entered: %d\n", building.start, building.total >> 10, r);
	}
	return r == 0;
}

/* a 4K page of the machine's at a GPU address: the buffer's next (BoardGPU.cpp gives them in order) */
static bool
kgsl_map(uint64_t address, uint64_t phys, bool read_only)
{
	struct gsi_gpu_kgsl_run *last;

	if (!building.open) {
		bzero(&building, sizeof(building));
		building.open = true;
		building.start = address;
		building.read_only = read_only;
	}
	if (building.failed) {
		return false;
	}
	if (address != building.start + building.total || ((address | phys) & 4095) != 0) {
		printf("gsi-kgsl: a page out of order: %#llx after %#llx + %#llx\n", address, building.start, building.total);
		building.failed = true;
		return false;
	}
	last = building.runs != 0 ? &runs[building.runs - 1] : NULL;
	if (last != NULL && last->phys + last->bytes == phys) {
		last->bytes += 4096;
	} else {
		if (building.runs == RUNS_MAX && !kgsl_send_runs(false)) {
			building.failed = true;
			return false;
		}
		runs[building.runs].phys = phys;
		runs[building.runs].bytes = 4096;
		building.runs++;
	}
	building.total += 4096;
	return true;
}

/* the buffer whose pages have come in: entered, or not */
static bool
kgsl_mapped(void)
{
	bool ok;

	if (!building.open) {
		return false;
	}
	ok = !building.failed && kgsl_send_runs(true);
	building.open = false;
	if (!ok) {
		kgsl_buffers_refused++;
	}
	return ok;
}

/* out of the GPU's address space: kgsl lets go of the pages at once (the caller has waited for what used them) */
static bool
kgsl_unmap(uint64_t address, uint64_t size)
{
	uint64_t a[2] = { address, size };
	int r;

	building.open = false;                  /* (a buffer given up on before it was entered) */
	r = kgsl_call(GSI_GPU_KGSL_UNMAP, a, 2, NULL, 0);
	if (r != 0 && r != KGSL_GONE) {
		printf("gsi-kgsl: the buffer at %#llx (%llu KB) not let go: %d\n", address, size >> 10, r);
	}
	/* (either way kgsl no longer has it: gone with gpud, or never had it) */
	return true;
}

/* command buffers to run in order: the submission's number; 0, gpud has gone */
static uint32_t
kgsl_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	uint64_t a[2];
	int r;

	if (count > GSI_GPU_KGSL_IBS || !kgsl_ready()) {
		return 0;
	}
	if (++kgsl_fence == 0) {
		kgsl_fence = 1;
	}
	for (uint32_t i = 0; i < count; i++) {
		ibs[i].address = addresses[i];
		ibs[i].words = words[i];
		ibs[i].reserved = 0;
	}
	given[kgsl_fence % 64].fence = kgsl_fence;
	given[kgsl_fence % 64].address = addresses[0];
	given[kgsl_fence % 64].words = words[0];
	a[0] = kgsl_fence;
	a[1] = count;
	r = kgsl_call(GSI_GPU_KGSL_SUBMIT, a, 2, ibs, count * (uint32_t)sizeof(ibs[0]));
	if (r == KGSL_GONE) {
		kgsl_fence--;
		return 0;
	}
	/* (one kgsl did not take is retired in its turn without having run, as a hang loses one: gpud said why) */
	return kgsl_fence;
}

static bool
kgsl_done(uint32_t fence)
{
	return (int32_t)(kp->retired - fence) >= 0 || kgsl_gone;
}

static uint32_t
kgsl_last(void)
{
	return kgsl_fence;
}

static void
kgsl_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	/* the page's are since gpud started: what has been told already is taken off */
	static uint64_t told_ticks;
	static uint32_t told_timed, told_by[7];
	uint64_t ticks = kp->gpu_ticks;
	uint32_t timed = kp->timed;

	*microseconds = (ticks - told_ticks) * 10 / 192;
	*submissions = timed - told_timed;
	told_ticks = ticks;
	told_timed = timed;
	for (int i = 0; i < 7; i++) {
		uint32_t n = kp->timed_by[i];

		by[i] = n - told_by[i];
		told_by[i] = n;
	}
}

static void
kgsl_report(const char *why)
{
	printf("gsi-kgsl: %s: submission %u is the last, the GPU has finished %u, gpud has given kgsl %u; %u faults, %u "
	    "contexts; %llu calls failed, %llu buffers refused\n", why, kgsl_fence, kp->retired, kp->submitted, kp->faults,
	    kp->contexts, kgsl_calls_failed, kgsl_buffers_refused);
}

/* what a GPU that does not answer is in: the submission after the last one done (they are done in order) */
static bool
kgsl_oldest(uint64_t *address, uint32_t *words)
{
	const uint32_t fence = kp->retired + 1;

	if (kgsl_done(kgsl_fence) || given[fence % 64].fence != fence) {
		return false;
	}
	*address = given[fence % 64].address;
	*words = given[fence % 64].words;
	return true;
}

/* kgsl recovers a GPU that hangs by itself, and gpud makes a new context: nothing to do but see it is up */
static bool
kgsl_recover(void)
{
	return kgsl_ready();
}

static void
kgsl_stop(void)
{
	uint64_t none = 0;

	if (!kgsl_ready()) {
		return;
	}
	(void)kgsl_call(GSI_GPU_KGSL_STOP, &none, 0, NULL, 0);
	kgsl_stopped = true;
	printf("gsi-kgsl: the run is about to end: gpud %s\n",
	    kp->state == GSI_GPU_KGSL_STOPPED ? "has let go of everything" : "HAS NOT SAID IT LET GO");
}

/* memory of the display's (osfmk/gsi/gsi_boot.h's struct gsi_display), which gpud gave kgsl for good: where kgsl put it */
static uint64_t
kgsl_fixed(uint64_t phys, uint64_t size)
{
	uint64_t base = 0;
	const uint64_t bytes = gsi_display_memory(&base);

	if (kp == NULL || kp->scanout_gpu == 0 || bytes == 0 || kp->scanout_bytes < bytes || phys < base || size == 0 ||
	    phys - base > bytes || size > bytes - (phys - base)) {
		return 0;
	}
	return kp->scanout_gpu + (phys - base);
}

/*
 * Whether the display's memory is the GPU's (gpud gave it kgsl): the window server's frames may be made there. Asked as
 * the display's driver starts, which may be before DarwinGPU does (darwin_gsi_kgsl_start()): gpud's page read here
 * then.
 */
bool darwin_gsi_kgsl_scanout(void);
bool
darwin_gsi_kgsl_scanout(void)
{
	static volatile struct gsi_gpu_kgsl_page *page;
	uint64_t base = 0;
	const uint64_t bytes = gsi_display_memory(&base);

	if (page == NULL && kp != NULL) {
		page = kp;
	}
	if (page == NULL) {
		darwin_gsi_gpu_init();  /* (the display's driver may be first: the device tree's /gsi-gpu read) */
	}
	if (page == NULL && gsi_gpu_kind() == GSI_GPU_KIND_KGSL && gsi_gpu_region_size() >= sizeof(struct gsi_gpu_kgsl_page)) {
		page = (volatile struct gsi_gpu_kgsl_page *)ml_io_map((vm_offset_t)GSI_GPU_REGION_PHYS, (vm_size_t)gsi_gpu_region_size());
	}
	return page != NULL && page->magic == GSI_GPU_KGSL_MAGIC && page->version == GSI_GPU_KGSL_VERSION &&
	       page->state == GSI_GPU_KGSL_READY && page->scanout_gpu != 0 && bytes != 0 && page->scanout_bytes >= bytes;
}

/*
 * Whether the GPU sees this processor's caches: false where kgsl gave the machine's memory no I/O coherence (the A610,
 * the A680; gpud's DARWIN_KGSL_UNCOHERENT on any), and DarwinGPU cleans them for it (BoardGPU.cpp, gpuCleaned()).
 * Asked once DarwinGPU has started: kp is then gpud's page, or there is no GPU of kgsl's.
 */
bool darwin_gsi_kgsl_cleaned(void);
bool
darwin_gsi_kgsl_cleaned(void)
{
	return kp != NULL && kp->cleaned != 0;
}

static const struct darwin_gpu_far kgsl_far = {
	.ready = kgsl_ready,
	.parameter = kgsl_parameter,
	.map = kgsl_map,
	.mapped = kgsl_mapped,
	.unmap = kgsl_unmap,
	.submit = kgsl_submit,
	.done = kgsl_done,
	.last = kgsl_last,
	.worked = kgsl_worked,
	.report = kgsl_report,
	.recover = kgsl_recover,
	.stop = kgsl_stop,
	.fixed = kgsl_fixed,
	.oldest = kgsl_oldest,
};

/* ---- gsi_kgsl_test=1 ---- */

static uint32_t
odd_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

static uint32_t
pkt7(uint32_t command, uint32_t words)
{
	return 7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23;
}

/* a page of the kernel's as a buffer of the GPU's: its address there, 0 if it is not */
static uint64_t
test_buffer(vm_offset_t *memory, bool read_only)
{
	uint64_t address;
	bool ok = true;

	if (kmem_alloc(kernel_map, memory, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return 0;
	}
	address = darwin_gpu_address(PAGE_SIZE);
	for (uint64_t offset = 0; address != 0 && offset < PAGE_SIZE && ok; offset += 4096) {
		ok = darwin_gpu_map(address + offset, kvtophys(*memory + offset), read_only);
	}
	if (address != 0 && !(darwin_gpu_mapped() && ok)) {
		darwin_gpu_unmap(address, PAGE_SIZE);
		darwin_gpu_address_free(address, PAGE_SIZE);
		address = 0;
	}
	if (address == 0) {
		kmem_free(kernel_map, *memory, PAGE_SIZE);
	}
	return address;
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
		if (darwin_gpu_done(which)) {
			return true;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	return darwin_gpu_done(which);
}

static void
selftest(void)
{
	vm_offset_t target = 0, commands = 0;
	uint64_t ta, ca, began, each_max = 0, nop;
	uint32_t *w, words, which, right = 0, nop_words = 1;
	bool done;

	ta = test_buffer(&target, false);
	ca = ta != 0 ? test_buffer(&commands, true) : 0;
	if (ta == 0 || ca == 0) {
		printf("gsi-kgsl: test: the buffers were not entered\n");
		if (ta != 0) {
			darwin_gpu_unmap(ta, PAGE_SIZE);
			darwin_gpu_address_free(ta, PAGE_SIZE);
			kmem_free(kernel_map, target, PAGE_SIZE);
		}
		return;
	}
	w = (uint32_t *)commands;
	for (uint32_t i = 0; i < 64; i++) {
		*w++ = pkt7(0x3d, 3);           /* CP_MEM_WRITE */
		*w++ = (uint32_t)(ta + 4 * i);
		*w++ = (uint32_t)((ta + 4 * i) >> 32);
		*w++ = 0xc0de0000 | i;
	}
	nop = ca + (uint64_t)((vm_offset_t)w - commands);
	*w++ = pkt7(0x10, 0);                   /* CP_NOP */
	words = (uint32_t)((vm_offset_t)w - commands) / 4;
	darwin_gpu_to_memory((void *)commands, PAGE_SIZE);
	darwin_gpu_to_memory((void *)target, PAGE_SIZE);
	began = mach_absolute_time();
	which = darwin_gpu_submit(&ca, &words, 1);
	done = which != 0 && test_wait(which, 2000);
	darwin_gpu_to_memory((void *)target, PAGE_SIZE);
	for (uint32_t i = 0; i < 64; i++) {
		right += ((volatile uint32_t *)target)[i] == (0xc0de0000 | i);
	}
	printf("gsi-kgsl: test: submission %u %s after %llu us; %u of 64 words written by the GPU are right (word 0 %#x, "
	    "word 63 %#x)\n", which, done ? "done" : "NOT DONE", us_of(mach_absolute_time() - began),
	    right, ((volatile uint32_t *)target)[0], ((volatile uint32_t *)target)[63]);
	if (done) {
		began = mach_absolute_time();
		for (int i = 0; i < 200 && done; i++) {
			uint64_t t = mach_absolute_time();

			which = darwin_gpu_submit(&nop, &nop_words, 1);
			done = which != 0 && test_wait(which, 1000);
			t = mach_absolute_time() - t;
			each_max = t > each_max ? t : each_max;
		}
		printf("gsi-kgsl: test: 200 submissions, each waited for: %s, %llu us each, at worst %llu us\n",
		    done ? "all done" : "ONE NOT DONE", us_of(mach_absolute_time() - began) / 200, us_of(each_max));
		began = mach_absolute_time();
		for (int i = 0; i < 500 && which != 0; i++) {
			which = darwin_gpu_submit(&nop, &nop_words, 1);
		}
		done = which != 0 && test_wait(which, 5000);
		printf("gsi-kgsl: test: 500 submissions at once: %s after %llu us\n", done ? "all done" : "NOT ALL DONE",
		    us_of(mach_absolute_time() - began));
	}
	darwin_gpu_unmap(ta, PAGE_SIZE);
	darwin_gpu_address_free(ta, PAGE_SIZE);
	darwin_gpu_unmap(ca, PAGE_SIZE);
	darwin_gpu_address_free(ca, PAGE_SIZE);
	kmem_free(kernel_map, target, PAGE_SIZE);
	kmem_free(kernel_map, commands, PAGE_SIZE);
	printf("gsi-kgsl: test %s\n", right == 64 && done ? "passed" : "FAILED");
}

static int
sysctl_gsi_kgsl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[512];
	int n;

	if (kp == NULL) {
		n = snprintf(text, sizeof(text), "%s", gsi_gpu_kind() == GSI_GPU_KIND_KGSL ? "kgsl's page not readable" :
		    "not kgsl's: reims-vgpu's GPU, or none");
	} else {
		n = snprintf(text, sizeof(text), "gpud %u: %s, chip %#llx, state %u; submissions %u, given %u, finished %u; "
		    "%llu buffers, %llu MB, %llu mappings of gpud's; %u faults, %u contexts; %llu calls failed, %llu buffers "
		    "refused; %llu runs in %llu messages", kp->pid, (const char *)kp->name, kp->chip_id, kp->state,
		    kgsl_fence, kp->submitted, kp->retired, kp->buffers, kp->buffer_bytes >> 20, kp->mappings, kp->faults,
		    kp->contexts, kgsl_calls_failed, kgsl_buffers_refused, kgsl_runs_sent, kgsl_maps_sent);
	}
	return SYSCTL_OUT(req, text, (size_t)MIN(n, (int)sizeof(text) - 1) + 1);
}
SYSCTL_DECL(_kern_darwin);
SYSCTL_PROC(_kern_darwin, OID_AUTO, gsi_kgsl, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, sysctl_gsi_kgsl, "A",
    "the phone's Adreno through darwin-gpud and kgsl: its numbers");

/*
 * Where gpud said its GPU is kgsl's (osfmk/gsi/gsi_gpu.c, gsi_gpu_kind()): its page read, and the GPU elsewhere for
 * adreno.c, which starts DarwinGPU. True: so, and Metal's plug-in is to be Arcturus Engine's.
 */
bool
darwin_gsi_kgsl_start(void)
{
	static bool once, started;
	uint32_t test = 0;

	if (once) {
		return started;
	}
	once = true;
	if (gsi_gpu_kind() != GSI_GPU_KIND_KGSL || gsi_gpu_region_size() < sizeof(struct gsi_gpu_kgsl_page)) {
		return false;
	}
	_Static_assert(sizeof(struct gsi_gpu_kgsl_page) <= 4096, "the page");
	kp = (volatile struct gsi_gpu_kgsl_page *)ml_io_map((vm_offset_t)GSI_GPU_REGION_PHYS, (vm_size_t)gsi_gpu_region_size());
	runs = kalloc_data(GSI_GPU_STRUCT_MAX, Z_WAITOK | Z_ZERO);
	if (kp == NULL || runs == NULL || kp->magic != GSI_GPU_KGSL_MAGIC || kp->version != GSI_GPU_KGSL_VERSION ||
	    kp->state != GSI_GPU_KGSL_READY) {
		printf("gsi-kgsl: no page of gpud's version %u (magic %#llx, version %u, state %u): no GPU\n", GSI_GPU_KGSL_VERSION,
		    kp != NULL ? kp->magic : 0, kp != NULL ? kp->version : 0, kp != NULL ? kp->state : 0);
		kp = NULL;
		return false;
	}
	printf("gsi-kgsl: darwin-gpud %u has the GPU for the kernel: %s, chip %#llx, %llu KB of GMEM (the UCHE's at %#llx), up "
	    "to %llu MHz, UBWC mode %u (swizzle %#x, macrotile %u), highest bank bit %u; the GPU's addresses %#llx..%#llx are "
	    "the kernel's to give; %s\n", kp->pid, (const char *)kp->name, kp->chip_id, kp->gmem_bytes >> 10, kp->gmem_base,
	    kp->max_hz / 1000000, kp->ubwc_mode, kp->ubwc_swizzle, kp->macrotile_mode, kp->highest_bank_bit, kp->va_start,
	    kp->va_start + kp->va_size - 1, kp->cleaned ? "it does not see the processors' caches: they are cleaned for it" :
	    "it sees the processors' caches");
	started = true;
	(void)PE_parse_boot_argn("gsi_kgsl_test", &test, sizeof(test));
	darwin_gpu_elsewhere(&kgsl_far, kp->va_start, kp->va_size);
	if (test != 0) {
		selftest();     /* (no program has the GPU yet: the accelerator is not published) */
	}
	return true;
}
