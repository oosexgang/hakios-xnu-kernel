/*
 * Darwin arch/um: darwin-gpud's other GPU -- the phone's Adreno through Linux's kgsl, for Arcturus Engine
 * (osfmk/um/um_gpu.h, UMG_KIND_KGSL; the kernel's side is bsd/dev/um/um_kgsl.c).
 *
 * What the kernel's DarwinGPU (iokit/Kernel/BoardGPU.cpp) would have bsd/dev/board/adreno.c do to the GPU itself on a
 * phone of Darwin's own, it asks this on the GPU's channels, and this does it with kgsl's requests, as Mesa's Turnip
 * does on Android (and as darwin-quest2's q2gpud does on the Meta Quest 2, which this is that program's way, here):
 *
 *   - a buffer of the machine's pages at the GPU address the kernel gave it: that address is a part of this program's
 *     address space too, a range held for the purpose (VA_START, VA_SIZE); the machine's pages, which this program
 *     has mapped whole (RAM-FD), are mapped there a second time (mremap of an old size of 0: the same pages, no copy),
 *     and kgsl takes that memory as its user's (KGSL_USER_MEM_TYPE_ADDR) at the same address on the GPU
 *     (KGSL_MEMFLAGS_USE_CPU_MAP), I/O-coherent where kgsl gives that (its reads see what a core has in its cache);
 *     where it does not (the A610, the A680), the kernel cleans the cores' caches for the GPU (umg_kgsl_page's
 *     cleaned, import());
 *   - a submission: the kernel's command buffers, with one of ours before them (the GPU's clock read into a page of
 *     ours, the depth and colour caches invalidated, as the phones' ring does) and one after (the clock again, when
 *     the GPU is idle), as one kgsl command on a context of ours; a thread waits for each to be retired and says so on
 *     the region's page (retired), with how long the GPU worked on it.
 *
 * kgsl takes memory of a user's address only where no descriptor of the process is the file behind it: it looks for
 * one (kgsl_setup_dmabuf_useraddr: iterate_fd), takes it for a dma-buf and refuses the buffer (EINVAL) when it is not
 * one. The machine's memory is a memfd, so every descriptor of it is closed here -- once kgsl has run a command buffer
 * of ours on memory of the same kind, a memfd of our own mapped and remapped so (the start's own test), and not
 * before: until then reims-vgpu's device, which needs the descriptor, is still the way (gpud.cpp's main()).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <map>
#include <vector>

#define __user
#include "msm_kgsl.h"
#include "um_gpu.h"

/* Mesa's table of Adreno chips, and how far Arcturus Engine has gone with each (arch/um/gpud/arcturus-engine/) */
#include "arcturus-engine/chip.hpp"

using arcturus::engine::ChipRow;
using arcturus::engine::ChipSupport;
using arcturus::engine::chipRow;
using arcturus::engine::chipSupport;
using arcturus::engine::chipSupportName;

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE     0x100000
#endif
#ifndef MREMAP_FIXED
#define MREMAP_MAYMOVE          1
#define MREMAP_FIXED            2
#endif

namespace {

constexpr uint64_t VA_START = 0x100000000ull;   /* kgsl's shared virtual memory starts at 4 GB (KGSL_IOMMU_SVM_BASE64) */
constexpr uint64_t VA_SIZE = 0x100000000ull;    /* 4 GB of it for the kernel's buffers */
constexpr uint64_t PAGE = 4096;
constexpr uint64_t REGION_BYTES = 16384;        /* the region: one page of the kernel's */

/* the GPU's commands (a6xx: Mesa's adreno_pm4.xml) */
constexpr uint32_t CP_NOP = 0x10;
constexpr uint32_t CP_WAIT_FOR_IDLE = 0x26;
constexpr uint32_t CP_MEM_WRITE = 0x3d;
constexpr uint32_t CP_REG_TO_MEM = 0x3e;
constexpr uint32_t CP_EVENT_WRITE = 0x46;
constexpr uint32_t CP_ALWAYS_ON_COUNTER = 0x0980;       /* 19.2 MHz, 64 bits */
constexpr uint32_t EVENT_INVALIDATE_DEPTH = 0x18;       /* PC_CCU_INVALIDATE_DEPTH */
constexpr uint32_t EVENT_INVALIDATE_COLOR = 0x19;       /* PC_CCU_INVALIDATE_COLOR */

/* our page of submissions' bookends: slot n % SLOTS for submission n, each 128 bytes */
constexpr unsigned SLOTS = 64;
constexpr unsigned SLOT_BYTES = 128;
constexpr unsigned SLOT_BEFORE = 0;             /* 8 words */
constexpr unsigned SLOT_AFTER = 32;             /* 5 words */
constexpr unsigned SLOT_TIMES = 64;             /* the clock at the start and at the end */
constexpr unsigned BEFORE_WORDS = 8;
constexpr unsigned AFTER_WORDS = 5;
constexpr unsigned MAX_IBS = UMG_KGSL_IBS + 2;  /* the kernel's and our two */

/*
 * The chips Arcturus Engine drives, by the table of Mesa's (arcturus-engine/chip.hpp): the A635 family, which the
 * engine of this tree is written for. DARWIN_GPU_ANY_CHIP=1 takes any other all the same, to see what it does with the
 * A635's values: the rest of the A6XX generation (experimental) has the same registers. An experimental chip's GPU that
 * hangs kHangsForMark times in a run has gpud write DARWIN_ARCTURUS_MARK (start.sh: $LOG/arcturus-hangs), and the next
 * starts are reims-vgpu's until it goes.
 */
constexpr unsigned kHangsForMark = 3;
ChipSupport support;
unsigned hangs;

int kgsl = -1;
unsigned context;
uint8_t *ram;                           /* the machine's memory, mapped whole */
uint64_t ram_phys, ram_bytes;
volatile umg_kgsl_page *page;           /* the region */
volatile int quit;

/*
 * The GPU does not see the cores' caches: kgsl took the machine's memory without I/O coherence (import()), and the
 * kernel cleans them for it (umg_kgsl_page's cleaned). DARWIN_KGSL_UNCOHERENT=1 has kgsl map the memory so on a chip
 * that has coherence too (write-combined for the GPU, which kgsl gives none: kgsl_memdesc_init()), the way to try the
 * A610's memory on a phone that has another Adreno.
 */
bool cleaned;
bool as_uncoherent;

/* [at, at + bytes) out of this processor's caches to memory, and dropped from them (EL0's DC CIVAC: Linux's SCTLR_EL1.UCI) */
void
to_memory(const void *at, uint64_t bytes)
{
	for (uintptr_t line = (uintptr_t)at & ~(uintptr_t)63; line < (uintptr_t)at + bytes; line += 64)
		__asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

uint64_t bookends_gpu;                  /* the page of bookends, on the GPU */
uint8_t *bookends;                      /* ... and here (uncached) */

struct {
	uint64_t chip_id, gmem_bytes, gmem_base, max_hz;
	uint32_t highest_bank_bit, ubwc_mode, mmu, gpu_id, speed_bin;
	uint16_t ubwc_swizzle, macrotile_mode;
} gpu;

void
say(const char *fmt, ...)
{
	va_list ap;
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	fprintf(stderr, "darwin-gpud %5ld.%03ld: kgsl: ", (long)t.tv_sec, t.tv_nsec / 1000000);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/*
 * A hang of the GPU kgsl gave up on (its context gone, what was pending lost): on an experimental chip, the third in a
 * run has DARWIN_ARCTURUS_MARK written -- its chip and the count -- for start.sh to start reims-vgpu's device from the
 * next run on. (With the lock.)
 */
void
hang_seen()
{
	hangs++;
	if (support != ChipSupport::kExperimental || hangs != kHangsForMark)
		return;
	const char *mark = getenv("DARWIN_ARCTURUS_MARK");
	FILE *f = mark != nullptr ? fopen(mark, "we") : nullptr;

	if (f == nullptr) {
		say("%u hangs of the GPU on an experimental chip, and no mark made (%s)", hangs,
		    mark != nullptr ? strerror(errno) : "DARWIN_ARCTURUS_MARK not set");
		return;
	}
	fprintf(f, "chip %#" PRIx64 ": %u hangs of the GPU in a run\n", gpu.chip_id, hangs);
	fclose(f);
	say("%u hangs of the GPU on an experimental chip: %s made, the next starts are reims-vgpu's until it goes", hangs,
	    mark);
}

uint64_t
now_us()
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

int
kioctl(unsigned long request, void *arg)
{
	int r;

	do {
		r = ioctl(kgsl, request, arg);
	} while (r == -1 && errno == EINTR);
	return r == -1 ? -errno : 0;
}

uint32_t
odd_parity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

uint32_t
pkt7(uint32_t command, uint32_t words)
{
	return 7u << 28 | words | odd_parity(words) << 15 | command << 16 | odd_parity(command) << 23;
}

/* the clock to memory: 4 words */
uint32_t *
clock_to(uint32_t *w, uint64_t address)
{
	*w++ = pkt7(CP_REG_TO_MEM, 3);
	*w++ = CP_ALWAYS_ON_COUNTER | 2u << 18 | 1u << 30;     /* two words, a 64-bit register */
	*w++ = (uint32_t)address;
	*w++ = (uint32_t)(address >> 32);
	return w;
}

/* ---- kgsl ---------------------------------------------------------------------------------------------------- */

int
property(unsigned int type, void *value, size_t size)
{
	struct kgsl_device_getproperty p;

	memset(&p, 0, sizeof(p));
	p.type = type;
	p.value = value;
	p.sizebytes = size;
	return kioctl(IOCTL_KGSL_DEVICE_GETPROPERTY, &p);
}

int
open_gpu()
{
	struct kgsl_devinfo info;
	uint32_t v;

	memset(&info, 0, sizeof(info));
	kgsl = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC);
	if (kgsl < 0) {
		say("/dev/kgsl-3d0: %s", strerror(errno));
		return -errno;
	}
	if (property(KGSL_PROP_DEVICE_INFO, &info, sizeof(info))) {
		say("no device info: %s", strerror(errno));
		return -EIO;
	}
	gpu.chip_id = info.chip_id;
	gpu.gpu_id = info.gpu_id;
	gpu.gmem_bytes = info.gmem_sizebytes;
	gpu.mmu = info.mmu_enabled;
	/*
	 * Where the UCHE, and so a texture descriptor, sees GMEM (a framebuffer fetch's bin): kgsl's UCHE_GMEM_VADDR, as
	 * turnip asks (tu_knl_kgsl.cc) -- 0 on the A650 family the A635 is of, past the GMEM rounded up to a megabyte on the
	 * A630 and the others (adreno.c); not the device info's gmem_gpubaseaddr
	 */
	{
		uint64_t base = 0;

		if (property(KGSL_PROP_UCHE_GMEM_VADDR, &base, sizeof(base)))
			say("no UCHE_GMEM_VADDR: GMEM taken to be at 0 for the UCHE (the device info says %#" PRIx64 ")",
			    (uint64_t)info.gmem_gpubaseaddr);
		gpu.gmem_base = base;
	}
	if (!property(KGSL_PROP_HIGHEST_BANK_BIT, &v, sizeof(v)))
		gpu.highest_bank_bit = v;
	if (!property(KGSL_PROP_UBWC_MODE, &v, sizeof(v)))
		gpu.ubwc_mode = v;
	if (!property(KGSL_PROP_SPEED_BIN, &v, sizeof(v)))
		gpu.speed_bin = v;
	/* msm's chip id: the speed bin in bits 47..32 (what names the part in Mesa's table where it has a row for it) */
	gpu.chip_id |= (uint64_t)(gpu.speed_bin & 0xffff) << 32;
	/*
	 * UBWC_SWIZZLE and MACROTILE_MODE as turnip has them on kgsl (tu_knl_kgsl.cc: by the UBWC version kgsl names;
	 * the 663 and the 680 have 8 channels whatever it says, and the 663 swizzles only level 3)
	 */
	gpu.ubwc_swizzle = gpu.ubwc_mode <= 1 ? 0x7 : 0x6;
	gpu.macrotile_mode = gpu.ubwc_mode >= 4 ? 1 : 0;
	if ((uint32_t)gpu.chip_id == 0x06060300 || (uint32_t)gpu.chip_id >> 16 == 0x0608)
		gpu.macrotile_mode = 1;
	if ((uint32_t)gpu.chip_id == 0x06060300)
		gpu.ubwc_swizzle = 0x4;
	if (FILE *f = fopen("/sys/class/kgsl/kgsl-3d0/max_gpuclk", "re")) {
		unsigned long long hz;

		if (fscanf(f, "%llu", &hz) == 1)
			gpu.max_hz = hz;
		fclose(f);
	}
	say("chip %#" PRIx64 ", GPU id %u, %" PRIu64 " KB of GMEM (the UCHE's at %#" PRIx64 "), MMU %u, highest bank bit %u, "
	    "UBWC mode %u (swizzle %#x, macrotile %u), up to %" PRIu64 " MHz", gpu.chip_id, gpu.gpu_id, gpu.gmem_bytes >> 10,
	    gpu.gmem_base, gpu.mmu, gpu.highest_bank_bit, gpu.ubwc_mode, gpu.ubwc_swizzle, gpu.macrotile_mode,
	    gpu.max_hz / 1000000);
	return 0;
}

int
make_context()
{
	struct kgsl_drawctxt_create c;
	int r;

	memset(&c, 0, sizeof(c));
	c.flags = KGSL_CONTEXT_PREAMBLE | KGSL_CONTEXT_NO_GMEM_ALLOC | KGSL_CONTEXT_SAVE_GMEM | KGSL_CONTEXT_PER_CONTEXT_TS |
		  KGSL_CONTEXT_TYPE_GL << KGSL_CONTEXT_TYPE_SHIFT | KGSL_CONTEXT_PRIORITY_MED << KGSL_CONTEXT_PRIORITY_SHIFT;
	r = kioctl(IOCTL_KGSL_DRAWCTXT_CREATE, &c);
	if (r) {
		say("no context: %s", strerror(-r));
		return r;
	}
	context = c.drawctxt_id;
	if (page)
		page->contexts++;
	return 0;
}

void
drop_context()
{
	struct kgsl_drawctxt_destroy d;

	memset(&d, 0, sizeof(d));
	d.drawctxt_id = context;
	if (context)
		kioctl(IOCTL_KGSL_DRAWCTXT_DESTROY, &d);
	context = 0;
}

int
object_address(unsigned int id, uint64_t *address)
{
	struct kgsl_gpuobj_info i;
	int r;

	memset(&i, 0, sizeof(i));
	i.id = id;
	r = kioctl(IOCTL_KGSL_GPUOBJ_INFO, &i);
	if (!r)
		*address = i.gpuaddr;
	return r;
}

void
free_object(unsigned int id)
{
	struct kgsl_gpuobj_free f;

	memset(&f, 0, sizeof(f));
	f.id = id;
	kioctl(IOCTL_KGSL_GPUOBJ_FREE, &f);
}

/* our page of bookends: kgsl's own memory, uncached, at an address kgsl gives */
int
make_bookends()
{
	struct kgsl_gpuobj_alloc a;
	int r;

	memset(&a, 0, sizeof(a));
	a.size = SLOTS * SLOT_BYTES;
	a.flags = (uint64_t)KGSL_CACHEMODE_UNCACHED << KGSL_CACHEMODE_SHIFT;
	r = kioctl(IOCTL_KGSL_GPUOBJ_ALLOC, &a);
	if (r) {
		say("no memory for our commands: %s", strerror(-r));
		return r;
	}
	bookends = (uint8_t *)mmap(nullptr, a.mmapsize, PROT_READ | PROT_WRITE, MAP_SHARED, kgsl, (off_t)a.id << 12);
	if (bookends == MAP_FAILED) {
		say("our commands' memory not mapped: %s", strerror(errno));
		return -errno;
	}
	r = object_address(a.id, &bookends_gpu);
	if (r)
		return r;
	for (unsigned int i = 0; i < SLOTS; i++) {
		uint8_t *s = bookends + i * SLOT_BYTES;
		uint64_t times = bookends_gpu + i * SLOT_BYTES + SLOT_TIMES;
		uint32_t *w = (uint32_t *)(s + SLOT_BEFORE);

		w = clock_to(w, times);
		*w++ = pkt7(CP_EVENT_WRITE, 1);
		*w++ = EVENT_INVALIDATE_DEPTH;
		*w++ = pkt7(CP_EVENT_WRITE, 1);
		*w++ = EVENT_INVALIDATE_COLOR;
		w = (uint32_t *)(s + SLOT_AFTER);
		*w++ = pkt7(CP_WAIT_FOR_IDLE, 0);               /* the time is the pipeline's, not the command processor's */
		clock_to(w, times + 8);
	}
	return 0;
}

/* memory of ours at address (pages in it, the machine's or our own) as the GPU's at the same address: its id */
int
import(uint64_t address, uint64_t size, bool read_only, unsigned int *id)
{
	struct kgsl_gpuobj_import_useraddr u;
	struct kgsl_gpuobj_import i;
	uint64_t at = 0;
	int r;

	memset(&u, 0, sizeof(u));
	memset(&i, 0, sizeof(i));
	u.virtaddr = address;
	i.priv = (uintptr_t)&u;
	i.priv_len = size;              /* (kgsl's length of the memory, as Turnip gives it: _gpuobj_map_useraddr) */
	i.flags = KGSL_MEMFLAGS_USE_CPU_MAP | (read_only ? KGSL_MEMFLAGS_GPUREADONLY : 0) | KGSL_MEMFLAGS_IOCOHERENT |
		  (uint64_t)(as_uncoherent ? KGSL_CACHEMODE_WRITECOMBINE : KGSL_CACHEMODE_WRITEBACK) << KGSL_CACHEMODE_SHIFT;
	i.type = KGSL_USER_MEM_TYPE_ADDR;
	r = kioctl(IOCTL_KGSL_GPUOBJ_IMPORT, &i);
	if (r)
		return r;
	/*
	 * kgsl takes the flag away where the GPU does not snoop the cores' caches (kgsl_memdesc_init(): no
	 * KGSL_MMU_IO_COHERENT, a chip without ADRENO_IOCOHERENT in its adreno-gpulist.h -- the A610 of the Snapdragon 662
	 * to 685 and the A680 among the A6XX; the A615 to A650 have it -- or a cache mode of write-combining, as_uncoherent's).
	 * The GPU then reads memory, not what a core has yet to write back, and its writes go round the cores' caches: the
	 * start's test cleans them for its own words, and the kernel for its (umg_kgsl_page's cleaned).
	 */
	if (!(i.flags & KGSL_MEMFLAGS_IOCOHERENT) && !cleaned) {
		cleaned = true;
		say("kgsl took the machine's memory without I/O coherence (flags %#llx%s): the GPU does not see the cores' "
		    "caches, and the kernel cleans them for it", (unsigned long long)i.flags,
		    as_uncoherent ? ", DARWIN_KGSL_UNCOHERENT's write-combining" : "");
	}
	r = object_address(i.id, &at);
	if (!r && at != address) {
		say("kgsl put the buffer at %#" PRIx64 " on the GPU, not at %#" PRIx64, at, address);
		r = -EADDRNOTAVAIL;
	}
	if (r) {
		free_object(i.id);
		return r;
	}
	*id = i.id;
	return 0;
}

/* size bytes at address, of the range held for the kernel's buffers: anonymous again, nothing in them */
int
fresh(uint64_t address, uint64_t size)
{
	void *p = mmap((void *)(uintptr_t)address, size, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);

	return p == MAP_FAILED ? -errno : 0;
}

int
hold_addresses()
{
	void *p = mmap((void *)(uintptr_t)VA_START, VA_SIZE, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0);

	if (p == MAP_FAILED || p != (void *)(uintptr_t)VA_START) {
		say("the GPU's addresses %#" PRIx64 "..%#" PRIx64 " are not ours to hold: %s", VA_START, VA_START + VA_SIZE - 1,
		    p == MAP_FAILED ? strerror(errno) : "somewhere else");
		if (p != MAP_FAILED)
			munmap(p, VA_SIZE);
		return -EADDRINUSE;
	}
	return 0;
}

/* bytes of shared memory at from (a mapping of a file's) at to as well: the same pages */
int
alias(const void *from, uint64_t to, uint64_t bytes)
{
	void *p = (void *)syscall(SYS_mremap, from, 0, bytes, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)(uintptr_t)to);

	return p == MAP_FAILED ? -errno : p == (void *)(uintptr_t)to ? 0 : -EFAULT;
}

/* ---- submissions and their retirement ------------------------------------------------------------------------ */

pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t moved = PTHREAD_COND_INITIALIZER;
struct pending {
	uint32_t fence;                 /* the kernel's number */
	uint32_t timestamp;             /* kgsl's; 0: not given to the GPU (it failed): retired as soon as its turn comes */
	uint64_t submitted_us;
} pending[SLOTS];
unsigned pending_head, pending_count;      /* the oldest, and how many */
uint64_t ticks_all, retire_us_all, retire_max_us;
uint32_t timed_all, by_all[7];

bool
timestamp_done(uint32_t retired, uint32_t ts)
{
	return (int32_t)(retired - ts) >= 0;
}

/* (with the lock) the oldest pending retired: its times added up, the page told */
void
retire_oldest()
{
	struct pending *p = &pending[pending_head % SLOTS];
	volatile uint64_t *times = (volatile uint64_t *)(bookends + (p->fence % SLOTS) * SLOT_BYTES + SLOT_TIMES);
	uint64_t begin = times[0], end = times[1], us = now_us() - p->submitted_us;

	if (p->timestamp && end > begin && end - begin < 19200000ull * 60) {
		uint64_t t = end - begin, gpu_us = t * 10 / 192;
		unsigned b = gpu_us < 100 ? 0 : gpu_us < 250 ? 1 : gpu_us < 500 ? 2 : gpu_us < 1000 ? 3 : gpu_us < 2000 ? 4 :
			     gpu_us < 4000 ? 5 : 6;

		ticks_all += t;
		timed_all++;
		by_all[b]++;
		if (page) {
			page->gpu_ticks = ticks_all;
			page->timed_by[b] = by_all[b];
			__atomic_store_n(&page->timed, timed_all, __ATOMIC_RELEASE);
		}
	}
	retire_us_all += us;
	if (us > retire_max_us)
		retire_max_us = us;
	if (page)
		__atomic_store_n(&page->retired, p->fence, __ATOMIC_RELEASE);
	times[0] = times[1] = 0;
	pending_head++;
	pending_count--;
	pthread_cond_broadcast(&moved);
}

void *
retirer(void *)
{
	pthread_mutex_lock(&lock);
	while (!quit) {
		struct kgsl_device_waittimestamp_ctxtid w;
		struct kgsl_cmdstream_readtimestamp_ctxtid rd;
		uint32_t ts;
		int r;

		if (!pending_count) {
			pthread_cond_wait(&moved, &lock);
			continue;
		}
		if (!pending[pending_head % SLOTS].timestamp) {
			retire_oldest();
			continue;
		}
		ts = pending[pending_head % SLOTS].timestamp;
		memset(&w, 0, sizeof(w));
		w.context_id = context;
		w.timestamp = ts;
		w.timeout = 100;
		pthread_mutex_unlock(&lock);
		r = kioctl(IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID, &w);
		memset(&rd, 0, sizeof(rd));
		rd.context_id = w.context_id;
		rd.type = KGSL_TIMESTAMP_RETIRED;
		pthread_mutex_lock(&lock);
		if (kioctl(IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID, &rd) == 0)
			while (pending_count && pending[pending_head % SLOTS].timestamp &&
			       timestamp_done(rd.timestamp, pending[pending_head % SLOTS].timestamp))
				retire_oldest();
		if (r && r != -ETIMEDOUT && r != -EAGAIN && pending_count && pending[pending_head % SLOTS].timestamp == ts) {
			/*
			 * kgsl will not wait for it: the context is gone (a fault it gave up on: -EDEADLK) or the timestamp
			 * is not one it knows. What was pending is lost, as a hang loses a submission on the phones; the next
			 * submission makes a context anew.
			 */
			say("waiting for submission %u (kgsl %u): %s; %u submissions lost", pending[pending_head % SLOTS].fence, ts,
			    strerror(-r), pending_count);
			hang_seen();
			while (pending_count) {
				if (page)
					page->faults++;
				pending[pending_head % SLOTS].timestamp = 0;
				retire_oldest();
			}
			drop_context();
		}
	}
	pthread_mutex_unlock(&lock);
	return nullptr;
}

/*
 * The kernel's command buffers as submission fence, with ours around them. (With the lock.) 0, or -errno: then the
 * submission is retired at its turn without having run.
 */
int
submit(uint32_t fence, const umg_kgsl_ib *ibs, unsigned int count)
{
	struct kgsl_command_object cmds[MAX_IBS];
	struct kgsl_gpu_command c;
	unsigned int n = 0, slot = fence % SLOTS;
	int r = 0;

	memset(&c, 0, sizeof(c));
	while (pending_count >= SLOTS - 1 && !quit)     /* the slot of our bookends is still in use */
		pthread_cond_wait(&moved, &lock);
	if (count > MAX_IBS - 2)
		r = -E2BIG;
	if (!r && !context)
		r = make_context();
	if (!r) {
		memset(cmds, 0, sizeof(cmds));
		cmds[n].gpuaddr = bookends_gpu + slot * SLOT_BYTES + SLOT_BEFORE;
		cmds[n].size = BEFORE_WORDS * 4;
		cmds[n++].flags = KGSL_CMDLIST_IB;
		for (unsigned int i = 0; i < count; i++) {
			cmds[n].gpuaddr = ibs[i].address;
			cmds[n].size = (uint64_t)ibs[i].words * 4;
			cmds[n++].flags = KGSL_CMDLIST_IB;
		}
		cmds[n].gpuaddr = bookends_gpu + slot * SLOT_BYTES + SLOT_AFTER;
		cmds[n].size = AFTER_WORDS * 4;
		cmds[n++].flags = KGSL_CMDLIST_IB;
		for (int attempt = 0; attempt < 2; attempt++) {
			memset(&c, 0, sizeof(c));
			c.cmdlist = (uintptr_t)cmds;
			c.cmdsize = sizeof(cmds[0]);
			c.numcmds = n;
			c.context_id = context;
			r = kioctl(IOCTL_KGSL_GPU_COMMAND, &c);
			if (r != -EDEADLK && r != -EINVAL)
				break;
			/* the context was given up after a fault: a new one */
			say("submission %u: %s: a new context", fence, strerror(-r));
			drop_context();
			if (make_context())
				break;
		}
	}
	pending[(pending_head + pending_count) % SLOTS] = { fence, r ? 0u : c.timestamp, now_us() };
	pending_count++;
	if (page)
		__atomic_store_n(&page->submitted, fence, __ATOMIC_RELEASE);
	pthread_cond_broadcast(&moved);
	if (r)
		say("submission %u not run: %s", fence, strerror(-r));
	return r;
}

/* (with the lock) until nothing is pending, or ms */
int
drain(unsigned int ms)
{
	uint64_t until = now_us() + ms * 1000ull;

	while (pending_count && now_us() < until) {
		struct timespec t;

		clock_gettime(CLOCK_REALTIME, &t);
		t.tv_nsec += 10000000;
		if (t.tv_nsec >= 1000000000) {
			t.tv_sec++;
			t.tv_nsec -= 1000000000;
		}
		pthread_cond_timedwait(&moved, &lock, &t);
	}
	return pending_count ? -ETIMEDOUT : 0;
}

/* ---- the kernel's buffers ------------------------------------------------------------------------------------ */

struct buffer {
	uint64_t size;
	unsigned int id;                /* kgsl's; 0: pages mapped, not yet taken (MAP without LAST so far) */
	uint32_t runs;                  /* the mappings it was made of */
};
std::map<uint64_t, buffer> buffers;     /* by address (with the lock) */
uint64_t buffer_bytes, mappings;

bool
in_range(uint64_t address, uint64_t size)
{
	return address >= VA_START && size && size <= VA_SIZE && address - VA_START <= VA_SIZE - size &&
	       !((address | size) & (PAGE - 1));
}

void
tell_page()
{
	uint64_t taken = 0;

	for (auto &b : buffers)
		taken += b.second.id != 0;
	page->buffers = taken;
	page->buffer_bytes = buffer_bytes;
	page->mappings = mappings;
}

/* (with the lock) a buffer's pages, runs of the machine's, from offset on; and with last, the buffer taken by kgsl */
int
do_map(uint64_t address, uint64_t size, uint64_t offset, uint32_t flags, const umg_kgsl_run *runs, uint32_t n)
{
	buffer &b = buffers[address];
	uint64_t at = offset;
	int r = 0;

	if (b.id != 0)
		return -EEXIST;
	for (uint32_t i = 0; i < n && !r; i++) {
		const umg_kgsl_run &run = runs[i];

		if (run.phys < ram_phys || run.bytes == 0 || run.bytes > ram_bytes || run.phys - ram_phys > ram_bytes - run.bytes ||
		    ((run.phys | run.bytes) & (PAGE - 1)) || !in_range(address + at, run.bytes)) {
			r = -ERANGE;
			break;
		}
		r = alias(ram + (run.phys - ram_phys), address + at, run.bytes);
		at += run.bytes;
		b.runs++;
		mappings++;
	}
	if (!r && (flags & UMG_KGSL_LAST)) {
		if (!in_range(address, size) || at != size)
			r = -EINVAL;
		else
			r = import(address, size, flags & UMG_KGSL_READ_ONLY, &b.id);
		if (!r) {
			b.size = size;
			buffer_bytes += size;
		}
	}
	return r;
}

/* (with the lock) out of kgsl, and the addresses anonymous again */
int
do_unmap(uint64_t address, uint64_t size)
{
	auto it = buffers.find(address);

	if (!in_range(address, size))
		return -ERANGE;
	if (it != buffers.end()) {
		if (it->second.id != 0) {
			free_object(it->second.id);
			buffer_bytes -= it->second.size;
			if (it->second.size > size)
				size = it->second.size;
		}
		mappings -= it->second.runs;
		buffers.erase(it);
	}
	return fresh(address, size);
}

void
free_all()
{
	for (auto &b : buffers)
		if (b.second.id != 0)
			free_object(b.second.id);
	buffers.clear();
	buffer_bytes = mappings = 0;
	fresh(VA_START, VA_SIZE);
}

/* ---- the kernel's calls -------------------------------------------------------------------------------------- */

struct channel_buffer {
	umg_msg m;
	uint8_t data[UMG_STRUCT_MAX];
};

int
serve_call(const umg_msg &m, const uint8_t *data)
{
	int e;

	pthread_mutex_lock(&lock);
	switch (m.selector) {
	case UMG_KGSL_MAP:
		e = m.nscalars < 4 || m.bytes % sizeof(umg_kgsl_run) ? -EINVAL :
		    do_map(m.a[0], m.a[1], m.a[2], (uint32_t)m.a[3], (const umg_kgsl_run *)data,
			   m.bytes / (uint32_t)sizeof(umg_kgsl_run));
		break;
	case UMG_KGSL_UNMAP:
		e = m.nscalars < 2 ? -EINVAL : do_unmap(m.a[0], m.a[1]);
		break;
	case UMG_KGSL_SUBMIT:
		e = m.nscalars < 2 || m.a[1] > UMG_KGSL_IBS || m.bytes != m.a[1] * sizeof(umg_kgsl_ib) ? -EINVAL :
		    submit((uint32_t)m.a[0], (const umg_kgsl_ib *)data, (unsigned)m.a[1]);
		break;
	case UMG_KGSL_STOP:
		if (drain(1000))
			say("the kernel is going: %u submissions still pending", pending_count);
		free_all();
		__atomic_store_n(&page->state, (uint32_t)UMG_KGSL_STOPPED, __ATOMIC_RELEASE);
		say("the kernel is going: everything of its let go");
		e = 0;
		break;
	default:
		e = -ENOSYS;
	}
	if (e && m.selector != UMG_KGSL_SUBMIT)
		say("call %#x at %#llx: %s", m.selector, (unsigned long long)m.a[0], strerror(-e));
	tell_page();
	pthread_mutex_unlock(&lock);
	return e;
}

void *
channel_main(void *arg)
{
	const int fd = (int)(intptr_t)arg;
	channel_buffer *b = new channel_buffer;

	for (;;) {
		ssize_t n = recv(fd, b, sizeof(*b), 0);
		umg_msg out;

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		memset(&out, 0, sizeof(out));
		out.magic = UMG_MAGIC;
		out.op = UMG_RETURN;
		if ((size_t)n < sizeof(umg_msg) || b->m.magic != UMG_MAGIC || b->m.bytes > (size_t)n - sizeof(umg_msg)) {
			say("channel %d: a malformed message (%zd bytes)", fd, n);
			out.ret = -EINVAL;
		} else if (b->m.op != UMG_CALL || b->m.client != 0) {
			out.ret = (int32_t)0xe00002c7;  /* kIOReturnUnsupported: nothing of reims-vgpu's is here */
		} else {
			out.ret = serve_call(b->m, b->data);
		}
		if (send(fd, &out, sizeof(out), MSG_NOSIGNAL) < 0)
			break;
	}
	delete b;
	return nullptr;
}

/* ---- the start's test: kgsl, and the memory of a memfd remapped, before the machine's is given up -------------- */

int
first_test()
{
	const uint64_t target = VA_START, commands = VA_START + 0x10000, size = 0x10000;
	unsigned int target_id = 0, commands_id = 0;
	int m = (int)syscall(SYS_memfd_create, "darwin-kgsl-test", 0);
	uint8_t *own;
	uint32_t *w;
	umg_kgsl_ib ib;
	unsigned bad = 0;
	int r;

	if (m < 0 || ftruncate(m, 2 * size))
		return -errno;
	own = (uint8_t *)mmap(nullptr, 2 * size, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
	close(m);
	if (own == MAP_FAILED)
		return -errno;
	r = alias(own, target, 2 * size);
	if (r) {
		say("the test's memory not remapped: %s", strerror(-r));
		return r;
	}
	w = (uint32_t *)(own + size);
	for (unsigned int i = 0; i < 256; i++) {
		*w++ = pkt7(CP_MEM_WRITE, 3);
		*w++ = (uint32_t)(target + 4 * i);
		*w++ = (uint32_t)((target + 4 * i) >> 32);
		*w++ = 0xc0de0000 | i;
	}
	*w++ = pkt7(CP_NOP, 0);
	ib.address = commands;
	ib.words = (uint32_t)(w - (uint32_t *)(own + size));
	ib.reserved = 0;
	r = import(target, size, false, &target_id);
	if (!r)
		r = import(commands, size, true, &commands_id);
	if (r) {
		say("the test's memory not taken: %s", strerror(-r));
	} else {
		uint64_t began = now_us();
		volatile uint32_t *t = (volatile uint32_t *)own;
		uint32_t seen = 0;

		/*
		 * The hazards of a GPU that does not see the cores' caches, after kgsl has taken the memory (which may clean what
		 * was written before): the first half of the target written by this core (lines of its that, written back after
		 * the GPU's, would be read in place of the GPU's words, unless cleaned before the submission), the second half
		 * read by it after that clean (lines it holds from before the GPU wrote, unless dropped after). Where the GPU
		 * sees the caches, neither matters.
		 */
		for (unsigned int i = 0; i < 128; i++)
			t[i] = 0x55550000 | i;
		to_memory(own, 2 * size);
		for (unsigned int i = 128; i < 256; i++)
			seen |= t[i];
		pthread_mutex_lock(&lock);
		r = submit(0, &ib, 1);          /* (0: the kernel's are from 1 on) */
		if (!r)
			r = drain(2000);
		pthread_mutex_unlock(&lock);
		to_memory(own, size);   /* (lines a core may have fetched ahead while the GPU wrote) */
		for (unsigned int i = 0; i < 256; i++)
			bad += ((volatile uint32_t *)own)[i] != (0xc0de0000 | i);
		say("the start's test: %u of 256 words written by the GPU right through the other mapping, %" PRIu64 " us%s%s%s",
		    256 - bad, now_us() - began, cleaned ? " (the caches cleaned for it)" : "", r ? ": " : "",
		    r ? strerror(-r) : "");
		if (bad != 0)
			say("the start's test: word 0 %#x, word 128 %#x (the half written before %#x, the other read as %#x)",
			    t[0], t[128], 0x55550000u, seen);
		if (!r && bad)
			r = -EIO;
	}
	if (target_id)
		free_object(target_id);
	if (commands_id)
		free_object(commands_id);
	fresh(target, 2 * size);
	munmap(own, 2 * size);
	return r;
}

/*
 * The display's memory (um_boot.h's struct um_display): a dma-buf of ION's the display controller fetches the window
 * server's frames from, the GPU's for good from here on. Not at an address of the kernel's: kgsl takes memory of a
 * user's address only where it can hold its pages (get_user_pages), and a dma-buf's mapping has none to hold (EFAULT);
 * a dma-buf it takes as itself, where it likes (KGSL_USER_MEM_TYPE_DMABUF, as Turnip imports one). The kernel is told
 * where (the page's scanout_gpu) and puts its buffers of that memory there. Not I/O-coherent: the memory is not cached.
 * (Where the picture is a layer of SurfaceFlinger's the memory is darwin-sfshow's buffer of Android's, taken the same way.)
 */
void
take_scanout(int fd)
{
	struct kgsl_gpuobj_import_dma_buf d;
	struct kgsl_gpuobj_import i;
	struct kgsl_gpuobj_info info;
	int r;

	memset(&d, 0, sizeof(d));
	memset(&i, 0, sizeof(i));
	memset(&info, 0, sizeof(info));
	d.fd = fd;
	i.priv = (uintptr_t)&d;
	i.priv_len = sizeof(d);
	i.type = KGSL_USER_MEM_TYPE_DMABUF;
	i.flags = (uint64_t)KGSL_CACHEMODE_WRITECOMBINE << KGSL_CACHEMODE_SHIFT;
	r = kioctl(IOCTL_KGSL_GPUOBJ_IMPORT, &i);
	if (!r) {
		info.id = i.id;
		r = kioctl(IOCTL_KGSL_GPUOBJ_INFO, &info);
	}
	if (r) {
		char path[32], link[96] = "";

		snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
		(void)readlink(path, link, sizeof(link) - 1);
		say("the display's memory (descriptor %d: %s, %lld bytes) not taken: %s; the window server's frames are copied",
		    fd, link, (long long)lseek(fd, 0, SEEK_END), strerror(-r));
	} else {
		page->scanout_bytes = info.size;
		page->scanout_gpu = info.gpuaddr;
		say("the display's memory (%" PRIu64 " KB) the GPU's for good at %#" PRIx64, (uint64_t)info.size >> 10,
		    (uint64_t)info.gpuaddr);
	}
	close(fd);      /* (kgsl holds it now) */
}

/* every descriptor of the file behind fd closed (kgsl's iterate_fd would find one) */
unsigned
close_every(int fd)
{
	struct stat want, st;
	unsigned closed = 0;
	std::vector<int> fds;

	if (fstat(fd, &want))
		return 0;
	if (DIR *d = opendir("/proc/self/fd")) {
		for (struct dirent *e; (e = readdir(d)) != nullptr;) {
			const int n = atoi(e->d_name);

			if (e->d_name[0] != '.' && n != dirfd(d))
				fds.push_back(n);
		}
		closedir(d);
	}
	for (int n : fds)
		if (fstat(n, &st) == 0 && st.st_dev == want.st_dev && st.st_ino == want.st_ino && close(n) == 0)
			closed++;
	return closed;
}

/*
 * kgsl's preemption (adreno.c: preempt_level 1, skipsaverestore 1, usesgmem 1 by default; the knobs in sysfs):
 * SurfaceFlinger's composition, at a higher priority than our context, switches the GPU to it in the middle of our
 * command buffers -- at a tile's end, and within a pass in sysmem. With skipsaverestore the switch does not keep all of
 * the GPU's state: what it leaves out the user-space driver is to set again in its ambles (adreno_pm4.xml: BIN_PREAMBLE
 * "is expected to restore static register values not saved when skipsaverestore is set"), and what that is for a pass
 * in sysmem neither Mesa nor kgsl says. On redwood, unlocking the phone, frames came out with parts missing -- the
 * icons, the dock, the wallpaper, the glass of the buttons -- in each of eight recordings looked at, Arcturus Engine's
 * passes tiled or all in sysmem (metal_gmem=0), its BIN_PREAMBLE (render::binPreamble) set; and with each of three more
 * tried in the stream, one or two recordings each: the tiles' stores cleaned out of the blit cache in every tile, the
 * blit's registers set in every tile, USES_GMEM on a sysmem pass's marker. (A POSTAMBLE cleaning the blit cache hung
 * the switch: kgsl's "Preemption Fault".) With skipsaverestore off kgsl saves and restores the whole state: none in
 * eight recordings, tiled and in sysmem, 650 to 680 switches each; the unlock's frames as fast, 60 and 64 a second
 * against 56 and 60 in the same boot (17.12). Turned off while gpud drives the GPU, given back when gpud ends after
 * umk (kgsl_end); init's "stop darwin" kills both, and then it stays off until the phone restarts, which brings kgsl's
 * default back (a gpud started with it off finds nothing to do and gives nothing back).
 */
int skip_save_restore_was = -1;   /* what it was, where gpud turned it off; -1: untouched */
constexpr const char *SKIP_SAVE_RESTORE = "/sys/class/kgsl/kgsl-3d0/skipsaverestore";

bool
set_skip_save_restore(const char *value)
{
	int fd = open(SKIP_SAVE_RESTORE, O_WRONLY | O_CLOEXEC);
	const bool ok = fd >= 0 && write(fd, value, 1) == 1;

	if (!ok)
		say("%s not set to %s: %s", SKIP_SAVE_RESTORE, value, strerror(errno));
	if (fd >= 0)
		close(fd);
	return ok;
}

void
keep_state_across_preemption()
{
	char b[4] = "";
	int fd = open(SKIP_SAVE_RESTORE, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return;         /* (no such knob: a kgsl without the A6XX's preemption) */
	const ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0 || b[0] != '1')
		return;
	if (!set_skip_save_restore("0"))
		return;
	skip_save_restore_was = 1;
	say("kgsl's preemption: skipsaverestore 1 -> 0, the GPU's whole state kept across a switch (given back at the end)");
}

} // namespace

/*
 * The GPU through kgsl, for Arcturus Engine (gpud.cpp's main(), where DARWIN_GPU=arcturus): the region's memfd (one
 * page, struct umg_kgsl_page) once kgsl has the GPU for the kernel, the channels are served, and the machine's memory
 * has no descriptor left here; -1, not so (why: on stderr) and nothing changed -- reims-vgpu's device is still the way.
 */
int
kgsl_start(int ram_fd, void *ram_at, uint64_t phys, uint64_t bytes, int channels, int scan_fd)
{
	const bool any = getenv("DARWIN_GPU_ANY_CHIP") != nullptr;
	pthread_t t;
	int rfd, r;

	ram = (uint8_t *)ram_at;
	ram_phys = phys;
	ram_bytes = bytes;
	as_uncoherent = getenv("DARWIN_KGSL_UNCOHERENT") != nullptr && strcmp(getenv("DARWIN_KGSL_UNCOHERENT"), "0") != 0;
	if (open_gpu())
		return -1;
	const ChipRow *row = chipRow(gpu.chip_id);
	/* (the generation by the row, else by the id's core: an Adreno Mesa has no row for, the A308 or the A418) */
	const unsigned generation = row != nullptr ? arcturus::engine::kChipInfos[row->info].chip :
	    (unsigned)(gpu.chip_id >> 24) & 0xff;
	support = chipSupport(row);
	say("chip %#" PRIx64 ": %s, A%uXX, Arcturus Engine's %s", gpu.chip_id, row != nullptr ? row->name : "no row of Mesa's",
	    generation, support == ChipSupport::kVerified ? "verified chip" : support == ChipSupport::kExperimental ?
	    "experimental chip (an A6XX its streams were not written for)" :
	    "unsupported chip");
	if (support != ChipSupport::kVerified && !any) {
		say("chip %#" PRIx64 " is not one Arcturus Engine drives: %s; reims-vgpu's device over the vendor's Vulkan where "
		    "it has one, else CoreAnimation on the processors (DARWIN_GPU_ANY_CHIP=1 tries Arcturus Engine all the same)",
		    gpu.chip_id, row == nullptr ? "no row of Mesa's" : support == ChipSupport::kExperimental ? "it writes the A635 family's values" :
		    "its generation's command streams are not written");
		close(kgsl);
		return -1;
	}
	if (make_context() || make_bookends() || hold_addresses() || pthread_create(&t, nullptr, retirer, nullptr)) {
		close(kgsl);
		return -1;
	}
	r = first_test();
	if (r) {
		say("the start's test failed (%s): the GPU is not taken", strerror(-r));
		quit = 1;
		pthread_mutex_lock(&lock);
		pthread_cond_broadcast(&moved);
		pthread_mutex_unlock(&lock);
		pthread_join(t, nullptr);
		drop_context();
		munmap((void *)(uintptr_t)VA_START, VA_SIZE);
		close(kgsl);
		return -1;
	}
	keep_state_across_preemption();
	rfd = (int)syscall(SYS_memfd_create, "darwin-kgsl", 0);
	if (rfd < 0 || ftruncate(rfd, REGION_BYTES)) {
		say("the region: %s", strerror(errno));
		return -1;      /* (the machine's memory still has its descriptor: reims-vgpu's device may yet be made) */
	}
	page = (volatile umg_kgsl_page *)mmap(nullptr, REGION_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
	if (page == MAP_FAILED) {
		say("the region not mapped: %s", strerror(errno));
		page = nullptr;
		close(rfd);
		return -1;
	}
	page->version = UMG_KGSL_VERSION;
	page->pid = (uint32_t)getpid();
	page->chip_id = gpu.chip_id;
	page->gmem_bytes = gpu.gmem_bytes;
	page->gmem_base = gpu.gmem_base;
	page->max_hz = gpu.max_hz;
	page->highest_bank_bit = gpu.highest_bank_bit;
	page->ubwc_mode = gpu.ubwc_mode;
	page->ubwc_swizzle = gpu.ubwc_swizzle;
	page->macrotile_mode = gpu.macrotile_mode;
	page->cleaned = cleaned;
	page->va_start = VA_START;
	page->va_size = VA_SIZE;
	page->contexts = 1;
	page->retired = 0;              /* (the start's test was submission 0; the kernel's first is 1) */
	page->submitted = 0;
	snprintf((char *)page->name, sizeof(page->name), "Adreno %x%x%x", (unsigned)(gpu.chip_id >> 24) & 0xff,
		 (unsigned)(gpu.chip_id >> 16) & 0xff, (unsigned)(gpu.chip_id >> 8) & 0xff);
	say("the machine's memory: %u descriptors of it closed (kgsl takes no memory a descriptor of ours is the file of)",
	    close_every(ram_fd));
	if (scan_fd >= 0)
		take_scanout(scan_fd);
	for (int i = 0; i < channels; i++) {
		pthread_attr_t attr;

		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		pthread_create(&t, &attr, channel_main, (void *)(intptr_t)(UMG_GPUD_CHANNEL_FD + i));
		pthread_attr_destroy(&attr);
	}
	page->state = UMG_KGSL_READY;
	__atomic_store_n(&page->magic, UMG_KGSL_MAGIC, __ATOMIC_RELEASE);
	say("serving the kernel: %s, the GPU's addresses %#" PRIx64 "..%#" PRIx64 " are its to give", (const char *)page->name,
	    VA_START, VA_START + VA_SIZE - 1);
	return rfd;
}

/* the launcher has gone: what is pending waited for a moment, everything let go */
void
kgsl_end()
{
	pthread_mutex_lock(&lock);
	drain(1000);
	free_all();
	if (skip_save_restore_was == 1)
		set_skip_save_restore("1");
	say("done: %u submissions timed, the GPU at work %" PRIu64 " ms; retired on average %" PRIu64 " us after they were "
	    "given, at worst %" PRIu64 " us", timed_all, ticks_all / 19200, timed_all ? retire_us_all / timed_all : 0,
	    retire_max_us);
	pthread_mutex_unlock(&lock);
}
