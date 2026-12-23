/*
 * ARMv8.1's atomics on processors without them (Cortex-A53, A72, A73): the shared cache's LSE instructions -- about
 * a million, every retain and release, every lock -- are each a trap the stub answers otherwise
 * (arch/um/stub/a64v80.h), a few microseconds a time: one every 16 thousand instructions of a boot, a third more
 * time. Here each (CASP too) becomes a branch to a trampoline that does the same with ARMv8.0's exclusives
 * (um_lse.h), when its page of the cache's code is first filled (um_user_text()): the page is the machine's, the same
 * in every process, and is done once. LRCPC2's loads and stores of an offset likewise (no Snapdragon core before the
 * Cortex-X2 has them), and LDAPR becomes LDAR in its place. And ARMv8.3's FJCVTZS (JSCVT), JavaScriptCore's and
 * WebCore's every double made a JavaScript number -- none of the Cortex-A53 to A78 and X1 has it: on redwood's A78 a
 * trap of a microsecond and a half each, a loop of JavaScript's numbers a second where it is a few milliseconds. And,
 * where a processor is a Cortex-A53 (or Qualcomm's Kryo 2xx Silver, one), the code of its errata 843419 and 835769
 * that Apple's toolchain does not avoid: an ADRP or a multiply-accumulate moved to a trampoline (um_lse.h). And
 * ARMv8.2's half-precision arithmetic, some 78 thousand instructions of CoreGraphics, vImage, QuartzCore and the rest,
 * which the Cortex-A53, A72 and A73 lack (um_fp16.h): a loop of pixels in halves was nine tenths of SpringBoard's and
 * iconservicesagent's time in the stub's signal on the Galaxy M21. And the reads of the timer the kernel makes traps
 * where its time is not the counter's (um_user.c, UM_UDF_COUNTER): every mach_absolute_time(). And the system calls,
 * svc #0x80, a branch to the stub's code without Linux's signal (um_user.h's UM_SVC_*). Those three only where they
 * ran, the stub's traps told of (um_lse_learn()): their encodings are data's too, and the code has data.
 *
 * Where the trampolines are: the shared region's holes. The cache's subcaches of code come every 128 MB, each
 * followed by 2.5 to 3.5 MB that nothing maps, and every instruction is within a branch's reach (128 MB) of one.
 * They are found when the cache is mapped (um_lse_region_mapped(), from vm_shared_region_map_file()), from its
 * mappings. Their pages are the kernel's memory, taken as trampolines need them; a process's access to one is filled
 * here (um_lse_fill(), from um_user_fault()), not by the VM, which knows nothing of them -- so a range unnested
 * from the region, whose entries become the process's own, reaches them all the same.
 *
 * Only the cache's instructions: the sections its images' headers say hold them (um_lse_code_read(), by a thread of
 * its own while the boot goes on: um_lse_reader()). The rest of its __TEXT is data -- strings, Swift's metadata,
 * unwind tables, constants -- and a quarter of a million of its words read as atomics. Nor the code of an image that
 * checks its own (corecrypto's FIPS self-test, which a process must pass to run).
 *
 * A page's trampolines are one block, in the order of its instructions. The block is found again, by the page's
 * place in the cache, when the page is read from its file again (let go, then needed): the same branches, the same
 * block. A branch is relative, and every region of the same cache (another slide) has its holes at the same places
 * relative to its first mapping: each region of the same cache (its uuid) whose mappings are laid out as the first's
 * gets the trampolines too (um_lse.region[]), as its processes run the same pages of the files.
 *
 * boot-arg um_lse: 0 never; 1 (the default) what the processors lack (AT_HWCAP: LSE, LRCPC, LRCPC2, JSCVT, FPHP) and the
 * timer's trapped reads; 2 all five whatever they have, a test of the trampolines on processors that have them. um_a53: 0 never, 1 (the default) where
 * the launcher says a processor is a Cortex-A53 (um_boot's errata), 2 whatever they are. um_objc: Objective-C's
 * method cache read as a pair that may be torn (um_lse.h, um_lse_objc_site()): 0 never, 1 (the default) where the
 * processors lack LSE2 (AT_HWCAP's USCAT), 2 whatever they have. um_lse_watch=OFFSET: what is done with one page of the
 * cache, each fill (below).
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <libkern/copyio.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/machine/vm_types.h>
#include <vm/pmap.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_shared_region.h>
#include <arm/pmap.h>
#include <pexpert/pexpert.h>

#include "um_boot.h"
#include "um_user.h"
#include "um_lse.h"

extern struct um_boot um_boot_info;
extern void um_sync_code(void *start, size_t len);
extern pmap_paddr_t kvtophys(vm_offset_t va);
extern void qsort(void *a, size_t n, size_t es, int (*cmp)(const void *, const void *));
extern void um_user_flush(pmap_t pmap, vm_map_address_t va, vm_map_size_t len);
extern pmap_paddr_t pmap_um_walk(pmap_t pmap, vm_map_address_t va, uint64_t *descp);
extern uint64_t pmap_um_page_size(pmap_t pmap);

static TUNABLE(uint32_t, um_lse_mode, "um_lse", 1);
static TUNABLE(uint32_t, um_a53_mode, "um_a53", 1);
static TUNABLE(uint32_t, um_objc_mode, "um_objc", 1);
/* (boot-args um_fp16=0, um_counter=0: of what um_lse does, not the halves, not the timer's reads) */
static TUNABLE(uint32_t, um_fp16_mode, "um_fp16", 1);
static TUNABLE(uint32_t, um_counter_mode, "um_counter", 1);
/* (boot-arg um_svc=0: the system calls stay SIGSYS, um_user.h's UM_SVC_*) */
static TUNABLE(uint32_t, um_svc_mode, "um_svc", 1);
/*
 * (boot-arg um_lse_watch=OFFSET: what is done with the page of the cache's code that has this offset, each fill --
 * kept here, as a fill cannot print with interrupts off, and printed by the refill's thread call; and how many code
 * pages were filled in a pmap of no region with trampolines)
 */
static TUNABLE(uint64_t, um_lse_watch, "um_lse_watch", 0);
static struct um_lse_seen {
	uint64_t        va, pa;
	uint32_t        state, nsites, inplace, done, word;
} um_lse_seen[16];
static uint32_t _Atomic um_lse_nseen, um_lse_nprinted;
static uint64_t _Atomic um_lse_unregioned;

#define UM_HWCAP_FPHP           (1u << 9)
#define UM_HWCAP_JSCVT          (1u << 13)
#define UM_HWCAP_LRCPC          (1u << 15)
#define UM_HWCAP_ILRCPC         (1u << 26)
#define UM_HWCAP_USCAT          (1u << 25)      /* (LSE2: an aligned pair is one access) */

/* what is done: LSE's atomics, LDAPR, LRCPC2's, FJCVTZS, the Cortex-A53's errata, Objective-C's cache hits, the halves,
 * the timer's reads (decided with the first region) */
static bool um_lse_do_atomics, um_lse_do_rcpc, um_lse_do_rcpc2, um_lse_do_jscvt, um_lse_do_a53, um_lse_do_objc;
static bool um_lse_do_fp16, um_lse_do_counter, um_lse_do_svc;
/* the stubs' way in for a system call (um_uproc.svc_entry): every process's the same, the stub being one program */
static uint64_t um_lse_svc_entry;
_Static_assert(UM_LSE_SVC_WORDS == UM_SVC_WORDS && UM_SVC_TAIL == 4 * 5 && UM_SVC_FALLBACK == 4 * 8 &&
    UM_SVC_SITE == 4 * 14 && UM_SVC_FRAME == 144, "um_lse_svc()'s words are um_user.h's");

extern bool darwin_timebase_24;
extern uint64_t darwin_tb_num, darwin_tb_den;

/* (the holes' pages: 16 KB, whole, as the largest of a process's pages -- of 4 KB or 16 KB, the kernel's of 4 KB) */
#define UM_LSE_PAGE             (16u << 10)
#define UM_LSE_HOLES            64
#define UM_LSE_MIN_HOLE         (64u << 10)     /* (a gap smaller than this is not taken) */
#define UM_LSE_MAX_HOLE         (4u << 20)      /* (of a larger one, its first 4 MB: the subcaches' are 2.5 to 3.5 MB) */
#define UM_LSE_REGIONS          16              /* (the cache's regions, each at a slide of its own) */
#define UM_LSE_SITES            512             /* a page's trampolines at most */
#define UM_LSE_REACH            ((128ull << 20) - (64u << 10))  /* (a branch's, less a margin) */

struct um_lse_hole {
	uint64_t        start, end;     /* from the cache's first mapping */
	uint64_t        used;           /* the bytes taken, from start */
	vm_offset_t     *page;          /* the kernel's address of each of its pages taken, 0 for none yet */
};

/* the first region's cache: not yet, its instructions being read (no page is done meanwhile), read, or not readable */
#define UM_LSE_NONE             0
#define UM_LSE_READING          1
#define UM_LSE_READY            2
#define UM_LSE_FAILED           3

/* a range of the cache's instructions, in words from its first mapping */
struct um_lse_code {
	uint32_t        start, end;
};

/* a page's block: the page (from the cache's first mapping, in 4 KB, + 1; 0 a free entry), its hole and place there */
struct um_lse_rec {
	uint32_t        page;
	uint32_t        where;          /* hole << 24 | offset */
};

static struct {
	struct um_lse_hole holes[UM_LSE_HOLES];
	uint32_t        nholes;
	uint64_t        span;           /* the first mapping to the end of the last */
	uint8_t         uuid[16];       /* the cache's */
	uint64_t        base;           /* its own address of its first mapping */
	uint64_t        images, nimages; /* (its images' text: where in its header, how many) */
	uint32_t _Atomic state;         /* (UM_LSE_NONE ...: its instructions read, with release) */
	struct um_lse_code *code;       /* its instructions, in order */
	uint32_t        ncode;
	struct um_lse_rec *recs;
	uint32_t        nrecs_log2, nrecs;
	/* the regions laid out so: their nested pmap and first mapping */
	struct {
		pmap_t          nested;
		uint64_t        first;
	} region[UM_LSE_REGIONS];
	/* pages taken ahead, for the holes (a fill cannot wait for memory) */
	vm_offset_t     pool[32];
	uint32_t        npool;
	thread_call_t   refill;
	/* what was done (for the log) */
	uint64_t        pages, sites, bytes, refused, next_report;
	uint64_t        learned, among_data;
	uint64_t _Atomic filled;        /* (pages of the cache filled, whether with any to do or not) */
	uint64_t _Atomic inplace, objc; /* (instructions made in place: LDAPR's LDAR; the cache hits' CBZ) */
	bool _Atomic    report;         /* (the refill says how far it has got) */
} um_lse;

static uint32_t _Atomic um_lse_nregions;               /* (published with release once a region's entry is whole) */
static LCK_GRP_DECLARE(um_lse_grp, "um_lse");
static LCK_SPIN_DECLARE(um_lse_lock, &um_lse_grp);
static LCK_MTX_DECLARE(um_lse_setup, &um_lse_grp);      /* (the regions' mapping: one at a time) */

/* --- the pages the holes take ----------------------------------------------------------------------------------- */

static void
um_lse_refill(thread_call_param_t p0 __unused, thread_call_param_t p1 __unused)
{
	for (uint32_t i = os_atomic_load(&um_lse_nprinted, relaxed), n = os_atomic_load(&um_lse_nseen, acquire);
	    i < n && i < 16; i++) {
		const struct um_lse_seen *e = &um_lse_seen[i];
		printf("arch/um: lse watch: 0x%llx at 0x%llx (0x%llx): state %u, %u sites, %u in place, done %u, the word "
		    "%08x; %llu code pages filled in no region's pmap\n", um_lse_watch, e->va, e->pa, e->state, e->nsites,
		    e->inplace, e->done, e->word, os_atomic_load(&um_lse_unregioned, relaxed));
		os_atomic_store(&um_lse_nprinted, i + 1, relaxed);
	}
	if (os_atomic_xchg(&um_lse.report, false, relaxed)) {
		lck_spin_lock(&um_lse_lock);
		const uint64_t pages = um_lse.pages, sites = um_lse.sites, bytes = um_lse.bytes, refused = um_lse.refused;
		const uint64_t learned = um_lse.learned, among_data = um_lse.among_data;
		lck_spin_unlock(&um_lse_lock);
		printf("arch/um: trampolines: %llu of %llu pages of the cache filled have some, %llu instructions, %llu KB; "
		    "%llu LDAPR in place; %llu Objective-C cache hits made to test their IMP; %llu half-precision "
		    "instructions and reads of the timer that ran; %llu left as traps, %llu as data\n", pages,
		    os_atomic_load(&um_lse.filled, relaxed), sites, bytes >> 10, os_atomic_load(&um_lse.inplace, relaxed),
		    os_atomic_load(&um_lse.objc, relaxed), learned, refused, among_data);
	}
	for (;;) {
		lck_spin_lock(&um_lse_lock);
		const bool full = um_lse.npool >= sizeof(um_lse.pool) / sizeof(um_lse.pool[0]);
		lck_spin_unlock(&um_lse_lock);
		if (full) {
			return;
		}
		vm_offset_t page = 0;
		/* (whole: a process's page is one mapping of the memory) */
		if (kmem_alloc_contig(kernel_map, &page, UM_LSE_PAGE, UM_LSE_PAGE - 1, 0, (UM_LSE_PAGE / PAGE_SIZE) - 1,
		    KMA_KOBJECT | KMA_ZERO | KMA_PERMANENT, VM_KERN_MEMORY_OSFMK) != KERN_SUCCESS) {
			return;
		}
		lck_spin_lock(&um_lse_lock);
		um_lse.pool[um_lse.npool++] = page;
		lck_spin_unlock(&um_lse_lock);
	}
}

/* (lock held) the kernel's address of the hole's page at off, taken from the pool if it has none yet; 0 if none left */
static vm_offset_t
um_lse_hole_page(struct um_lse_hole *h, uint64_t off)
{
	const uint64_t i = off / UM_LSE_PAGE;

	if (h->page[i] == 0) {
		if (um_lse.npool == 0) {
			return 0;
		}
		os_atomic_store(&h->page[i], um_lse.pool[--um_lse.npool], release);
		if (um_lse.npool < sizeof(um_lse.pool) / sizeof(um_lse.pool[0]) / 2) {
			thread_call_enter(um_lse.refill);
		}
	}
	return h->page[i];
}

/* (lock held) the words at off in the hole: written, or compared (true if they are those) */
static bool
um_lse_hole_words(struct um_lse_hole *h, uint64_t off, const uint32_t *w, unsigned n, bool write)
{
	for (unsigned i = 0; i < n; i++, off += 4) {
		uint32_t *const at = (uint32_t *)(um_lse_hole_page(h, off) + off % UM_LSE_PAGE);
		if (write) {
			*at = w[i];
		} else if (*at != w[i]) {
			return false;
		}
	}
	return true;
}

/* --- the regions -------------------------------------------------------------------------------------------------- */

static int
um_lse_code_cmp(const void *a, const void *b)
{
	const struct um_lse_code *x = a, *y = b;
	return x->start < y->start ? -1 : x->start > y->start;
}

/*
 * (the first region's mapping, with the thread switched to its config map: the process that maps it has not entered
 * it yet, and the region's own map's pmap is nested, never switched to) The cache's header, at first (its first
 * mapping): its uuid, and where its images are. False if it is no cache.
 */
static bool
um_lse_header(uint64_t first)
{
	uint8_t hdr[0x98];
	uint64_t map0[2];
	uint32_t mapoff;

	if (copyin(first, hdr, sizeof(hdr)) != 0 || memcmp(hdr, "dyld_v1", 7) != 0) {
		return false;
	}
	memcpy(&mapoff, hdr + 0x10, 4);
	memcpy(&um_lse.images, hdr + 0x88, 8);
	memcpy(&um_lse.nimages, hdr + 0x90, 8);
	if (copyin(first + mapoff, map0, sizeof(map0)) != 0 || um_lse.nimages == 0 || um_lse.nimages > 65536 ||
	    um_lse.images >= map0[1]) {
		return false;
	}
	um_lse.base = map0[0];
	memcpy(um_lse.uuid, hdr + 0x58, 16);
	return true;
}

/*
 * (um_lse_reader(), switched to the first region's config map) The cache's instructions: the sections of its images
 * that hold them (S_ATTR_PURE_INSTRUCTIONS, S_ATTR_SOME_INSTRUCTIONS), from their headers -- in um_lse.code. Not an
 * image's that checks its own (a section __fips_hmacs: corecrypto's self-test, which a process must pass to run).
 */
static bool
um_lse_code_read(uint64_t first, uint64_t span)
{
	const uint64_t slide = first - um_lse.base;    /* (the header's addresses are the cache's own) */
	/* (as many as 8 for an image before they are put in order, and those next to each other made one) */
	const vm_size_t cap = um_lse.nimages * 8, cmds_max = 64 << 10;
	vm_offset_t ranges = 0, cmds = 0;

	if (kmem_alloc(kernel_map, &ranges, cap * sizeof(struct um_lse_code), KMA_DATA | KMA_ZERO,
	    VM_KERN_MEMORY_OSFMK) != KERN_SUCCESS) {
		return false;
	}
	if (kmem_alloc(kernel_map, &cmds, cmds_max, KMA_DATA, VM_KERN_MEMORY_OSFMK) != KERN_SUCCESS) {
		kmem_free(kernel_map, ranges, cap * sizeof(struct um_lse_code));
		return false;
	}
	struct um_lse_code *const r = (struct um_lse_code *)ranges;
	uint32_t n = 0, images = 0, selfchecked = 0;
	for (uint64_t k = 0; k < um_lse.nimages; k++) {
		/* (dyld_cache_image_text_info: uuid, loadAddress, textSegmentSize, pathOffset) */
		uint64_t load;
		uint32_t mh[8];
		if (copyin(first + um_lse.images + 32 * k + 16, &load, 8) != 0 || copyin(load + slide, mh, sizeof(mh)) != 0 ||
		    mh[0] != 0xfeedfacf || mh[5] > cmds_max || copyin(load + slide + sizeof(mh), (void *)cmds, mh[5]) != 0) {
			continue;
		}
		images++;
		const uint32_t had = n;
		bool fips = false;
		const uint8_t *lc = (const uint8_t *)cmds, *const lc_end = lc + mh[5];
		for (uint32_t c = 0; c < mh[4] && lc + 8 <= lc_end; c++) {
			uint32_t cmd, size, nsects;
			memcpy(&cmd, lc, 4);
			memcpy(&size, lc + 4, 4);
			if (size < 8 || lc + size > lc_end) {
				break;
			}
			if (cmd == 0x19 /* LC_SEGMENT_64 */ && size >= 72) {
				memcpy(&nsects, lc + 64, 4);
				for (uint32_t q = 0; q < nsects && 72 + 80 * (q + 1) <= size; q++) {
					const uint8_t *const sect = lc + 72 + 80 * q;
					uint64_t addr, len;
					uint32_t flags;
					memcpy(&addr, sect + 32, 8);
					memcpy(&len, sect + 40, 8);
					memcpy(&flags, sect + 64, 4);
					fips = fips || memcmp(sect, "__fips_hmacs", 13) == 0;
					if (!(flags & 0x80000400u) || addr < um_lse.base || addr + len > um_lse.base + span ||
					    n >= cap) {
						continue;
					}
					r[n++] = (struct um_lse_code){
						.start = (uint32_t)((addr - um_lse.base + 3) >> 2),
						.end = (uint32_t)((addr + len - um_lse.base) >> 2),
					};
				}
			}
			lc += size;
		}
		if (fips) {
			n = had;
			selfchecked++;
		}
	}
	kmem_free(kernel_map, cmds, cmds_max);
	qsort(r, n, sizeof(r[0]), um_lse_code_cmp);
	uint32_t m = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (r[i].end <= r[i].start) {
			continue;
		}
		if (m > 0 && r[i].start <= r[m - 1].end) {
			r[m - 1].end = MAX(r[m - 1].end, r[i].end);
		} else {
			r[m++] = r[i];
		}
	}
	vm_offset_t code = 0;
	if (m == 0 || kmem_alloc(kernel_map, &code, round_page(m * sizeof(r[0])), KMA_DATA | KMA_PERMANENT,
	    VM_KERN_MEMORY_OSFMK) != KERN_SUCCESS) {
		kmem_free(kernel_map, ranges, cap * sizeof(struct um_lse_code));
		return false;
	}
	memcpy((void *)code, r, m * sizeof(r[0]));
	kmem_free(kernel_map, ranges, cap * sizeof(struct um_lse_code));
	um_lse.code = (struct um_lse_code *)code;
	um_lse.ncode = m;
	uint64_t words = 0;
	for (uint32_t i = 0; i < m; i++) {
		words += um_lse.code[i].end - um_lse.code[i].start;
	}
	printf("arch/um: the shared cache's instructions: %u images (%u that check their own left), %u ranges, %llu MB\n",
	    images, selfchecked, m, (words * 4) >> 20);
	return true;
}

/*
 * The first region's instructions, read while the boot goes on: a page of 4759 images each, which a slow processor
 * reads in seconds. A page of the cache filled meanwhile is left as it is, and done at its next fill -- which the
 * processes that have it get at once: the region's mappings taken from them all when the reading is done.
 */
static void
um_lse_reader(void *param, wait_result_t wr __unused)
{
	vm_map_t const config_map = param;
	const uint64_t t0 = mach_absolute_time();

	const vm_map_switch_context_t ctx = vm_map_switch_to(config_map);
	const bool read = um_lse_code_read(um_lse.region[0].first, um_lse.span);
	vm_map_switch_back(ctx);
	vm_map_deallocate(config_map);
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	if (read) {
		/* (where it is: a profile's addresses less the slide are the cache's own, its images' as its header has them) */
		printf("arch/um: the shared cache's images read in %llu ms: its atomics become trampolines (the first region "
		    "at 0x%llx, slid 0x%llx)\n", ns / 1000000, um_lse.region[0].first, um_lse.region[0].first - um_lse.base);
	} else {
		printf("arch/um: the shared cache's images could not be read: its atomics stay traps\n");
	}
	lck_mtx_lock(&um_lse_setup);
	os_atomic_store(&um_lse.state, read ? UM_LSE_READY : UM_LSE_FAILED, release);
	thread_wakeup(&um_lse.state);
	const pmap_t nested = um_lse.region[0].nested;
	lck_mtx_unlock(&um_lse_setup);
	if (read && nested != PMAP_NULL) {
		um_user_flush(nested, um_lse.region[0].first, um_lse.span);
	}
}

/* (a later region's mapping, switched to its config map) whether the cache at first is the first region's */
static bool
um_lse_same(uint64_t first)
{
	uint8_t hdr[0x68];

	return copyin(first, hdr, sizeof(hdr)) == 0 && memcmp(hdr, "dyld_v1", 7) == 0 &&
	       memcmp(hdr + 0x58, um_lse.uuid, 16) == 0;
}

/* (vm_shared_region_map_file(), once the region's mappings are made, before its config map is let go) */
void
um_lse_region_mapped(vm_map_t config_map, vm_map_t sr_map, int nfiles, struct _sr_file_mappings *files)
{
	uint64_t start[256], end[256];
	unsigned n = 0;

	if (um_lse_mode == 0 && um_a53_mode == 0 && um_objc_mode == 0) {
		return;
	}
	lck_mtx_lock(&um_lse_setup);
	/* the mappings, in order */
	for (int f = 0; f < nfiles; f++) {
		for (uint32_t m = 0; m < files[f].mappings_count && n < 256; m++) {
			const uint64_t s = files[f].mappings[m].sms_address, e = s + files[f].mappings[m].sms_size;
			unsigned i = n++;
			for (; i > 0 && start[i - 1] > s; i--) {
				start[i] = start[i - 1];
				end[i] = end[i - 1];
			}
			start[i] = s;
			end[i] = e;
		}
	}
	if (n == 0) {
		goto out;
	}
	/* the holes between them, from the first */
	struct um_lse_hole holes[UM_LSE_HOLES];
	uint32_t nholes = 0;
	uint64_t reached = end[0];
	for (unsigned i = 1; i < n && nholes < UM_LSE_HOLES; i++) {
		if (start[i] >= reached + UM_LSE_MIN_HOLE) {
			const uint64_t hs = ((reached + UM_LSE_PAGE - 1) & ~(uint64_t)(UM_LSE_PAGE - 1)) - start[0];
			holes[nholes++] = (struct um_lse_hole){
				.start = hs, .end = MIN((start[i] & ~(uint64_t)(UM_LSE_PAGE - 1)) - start[0], hs + UM_LSE_MAX_HOLE),
			};
		}
		reached = MAX(reached, end[i]);
	}
	const uint64_t span = reached - start[0];

	const uint32_t state = os_atomic_load(&um_lse.state, relaxed);
	if (state == UM_LSE_FAILED) {
		goto out;
	}
	if (state == UM_LSE_NONE) {
		/* the first region: what is done, its cache's header, the holes' pages, the blocks' table, the pool */
		const uint32_t hw = um_boot_info.hwcap;
		um_lse_do_atomics = um_lse_mode == 2 || !(hw & UM_HWCAP_ATOMICS);
		um_lse_do_rcpc = um_lse_mode == 2 || !(hw & UM_HWCAP_LRCPC);
		um_lse_do_rcpc2 = um_lse_mode == 2 || !(hw & UM_HWCAP_ILRCPC);
		um_lse_do_jscvt = um_lse_mode == 2 || !(hw & UM_HWCAP_JSCVT);
		um_lse_do_a53 = um_a53_mode == 2 || (um_a53_mode == 1 && (um_boot_info.errata & UM_ERRATA_A53));
		um_lse_do_objc = um_objc_mode == 2 || (um_objc_mode == 1 && !(hw & UM_HWCAP_USCAT));
		um_lse_do_fp16 = um_fp16_mode != 0 && (um_lse_mode == 2 || !(hw & UM_HWCAP_FPHP));
		/* (the timer's reads are traps only where the kernel's time is scaled: um_user_patch_text()) */
		um_lse_do_counter = um_counter_mode != 0 && darwin_timebase_24;
		/* (every phone's: Linux's SIGSYS and rt_sigreturn are costly on all, on some very) */
		um_lse_do_svc = um_svc_mode != 0;
		um_lse_time.num = darwin_tb_num;
		um_lse_time.den = darwin_tb_den;
		um_lse_time.freq = gPEClockFrequencyInfo.timebase_frequency_hz;
		if (um_lse_mode == 0) {
			um_lse_do_atomics = um_lse_do_rcpc = um_lse_do_rcpc2 = um_lse_do_jscvt = false;
			um_lse_do_fp16 = um_lse_do_counter = false;
		}
		if (!um_lse_do_atomics && !um_lse_do_rcpc && !um_lse_do_rcpc2 && !um_lse_do_jscvt && !um_lse_do_a53 &&
		    !um_lse_do_objc && !um_lse_do_fp16 && !um_lse_do_counter && !um_lse_do_svc) {
			goto out;
		}
		const vm_map_switch_context_t ctx = vm_map_switch_to(config_map);
		const bool cache = um_lse_header(start[0]);
		vm_map_switch_back(ctx);
		if (!cache) {
			printf("arch/um: the shared region's first mapping is no cache's header: its atomics stay traps\n");
			goto out;
		}
		uint64_t room = 0;
		for (uint32_t i = 0; i < nholes; i++) {
			const uint64_t pages = (holes[i].end - holes[i].start) / UM_LSE_PAGE;
			holes[i].page = kalloc_data(pages * sizeof(vm_offset_t), Z_WAITOK | Z_ZERO | Z_NOFAIL);
			room += holes[i].end - holes[i].start;
		}
		/* (pages of the cache's code with trampolines: 64 thousand at most -- 1 GB of it -- the table half full) */
		const uint32_t log2 = 17;
		vm_offset_t recs = 0;
		if (kmem_alloc(kernel_map, &recs, sizeof(struct um_lse_rec) << log2, KMA_KOBJECT | KMA_ZERO | KMA_PERMANENT,
		    VM_KERN_MEMORY_OSFMK) != KERN_SUCCESS) {
			printf("arch/um: no memory for the trampolines' table: the shared cache's atomics stay traps\n");
			goto out;
		}
		um_lse.recs = (struct um_lse_rec *)recs;
		um_lse.nrecs_log2 = log2;
		memcpy(um_lse.holes, holes, sizeof(holes[0]) * nholes);
		um_lse.nholes = nholes;
		um_lse.span = span;
		um_lse.refill = thread_call_allocate_with_options(um_lse_refill, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
		um_lse.next_report = 256;
		um_lse_refill(NULL, NULL);
		/* its instructions, read by a thread of its own, the config map kept for it */
		thread_t reader;
		um_lse.region[0].first = start[0];
		vm_map_reference(config_map);
		os_atomic_store(&um_lse.state, UM_LSE_READING, relaxed);
		if (kernel_thread_start(um_lse_reader, config_map, &reader) != KERN_SUCCESS) {
			vm_map_deallocate(config_map);
			os_atomic_store(&um_lse.state, UM_LSE_FAILED, relaxed);
			goto out;
		}
		thread_deallocate(reader);
		printf("arch/um: the shared cache's %s%s%s%s%s%s%s%s become trampolines in %u holes of its region (%llu MB); "
		    "%u KB for the pages' blocks%s\n", um_lse_do_atomics ? "LSE atomics, " : "",
		    um_lse_do_rcpc ? "LDAPR, " : "", um_lse_do_rcpc2 ? "LRCPC2 loads and stores, " : "",
		    um_lse_do_jscvt ? "FJCVTZS, " : "", um_lse_do_fp16 ? "half-precision arithmetic, " : "",
		    um_lse_do_counter ? "the timer's reads, " : "", um_lse_do_svc ? "system calls, " : "",
		    um_lse_do_a53 ? "the Cortex-A53's erratum sequences (843419's ADRP, 835769's multiply-accumulate)" : "",
		    nholes, room >> 20,
		    (uint32_t)((sizeof(struct um_lse_rec) << log2) >> 10),
		    um_lse_do_objc ? "; Objective-C's cache hits test their IMP (no LSE2: a bucket's pair may be read torn)" : "");
	} else {
		/* another region: the trampolines only if its cache is the first's, laid out the same (once that is read) */
		while (os_atomic_load(&um_lse.state, relaxed) == UM_LSE_READING) {
			lck_mtx_sleep(&um_lse_setup, LCK_SLEEP_DEFAULT, (event_t)&um_lse.state, THREAD_UNINT);
		}
		bool same = os_atomic_load(&um_lse.state, relaxed) == UM_LSE_READY && nholes == um_lse.nholes &&
		    span == um_lse.span;
		for (uint32_t i = 0; same && i < nholes; i++) {
			same = holes[i].start == um_lse.holes[i].start && holes[i].end == um_lse.holes[i].end;
		}
		if (same) {
			const vm_map_switch_context_t ctx = vm_map_switch_to(config_map);
			same = um_lse_same(start[0]);
			vm_map_switch_back(ctx);
		}
		if (!same) {
			printf("arch/um: a shared region of another cache (%u holes, %llu MB): its atomics stay traps\n",
			    nholes, span >> 20);
			goto out;
		}
	}
	const uint32_t r = os_atomic_load(&um_lse_nregions, relaxed);
	if (r >= UM_LSE_REGIONS) {
		printf("arch/um: a shared region of the cache past the %u with trampolines: its atomics stay traps\n",
		    UM_LSE_REGIONS);
		goto out;
	}
	if (r > 0) {
		printf("arch/um: another shared region of the cache (the %u.): its atomics become trampolines too\n", r + 1);
	}
	pmap_t nested = vm_map_pmap(sr_map);
	pmap_reference(nested);                 /* (its address is never another's) */
	um_lse.region[r].nested = nested;
	um_lse.region[r].first = start[0];
	os_atomic_store(&um_lse_nregions, r + 1, release);
out:
	lck_mtx_unlock(&um_lse_setup);
}

/* the first mapping of the region pmap nests, 0 if it is none of those with trampolines */
static uint64_t
um_lse_first(pmap_t pmap)
{
	const uint32_t n = os_atomic_load(&um_lse_nregions, acquire);

	if (pmap == PMAP_NULL || pmap->nested_pmap == PMAP_NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (um_lse.region[i].nested == pmap->nested_pmap) {
			return um_lse.region[i].first;
		}
	}
	return 0;
}

/* --- a page's block ----------------------------------------------------------------------------------------------- */

/* (lock held) the page's entry: its own, or the free one it would take; NULL if the table is too full */
static struct um_lse_rec *
um_lse_rec(uint32_t page)
{
	const uint32_t mask = (1u << um_lse.nrecs_log2) - 1;

	for (uint32_t i = (page * 0x9e3779b1u) >> (32 - um_lse.nrecs_log2), n = 0; n <= mask; i = (i + 1) & mask, n++) {
		struct um_lse_rec *e = &um_lse.recs[i];
		if (e->page == page || e->page == 0) {
			return e->page == 0 && um_lse.nrecs >= (mask + 1) / 2 ? NULL : e;
		}
	}
	return NULL;
}

/* (lock held) a hole for len bytes of trampolines of the page at off (from the first mapping), each within reach */
static int
um_lse_choose(uint64_t off, uint64_t size, uint64_t len)
{
	int best = -1;
	uint64_t best_d = 0;

	for (uint32_t i = 0; i < um_lse.nholes; i++) {
		const struct um_lse_hole *h = &um_lse.holes[i];
		const uint64_t b = h->start + h->used;
		if (b + len > h->end) {
			continue;
		}
		const uint64_t lo = MIN(b, off), hi = MAX(b + len, off + size);
		if (hi - lo >= UM_LSE_REACH) {
			continue;
		}
		const uint64_t d = b > off ? b - off : off - b;
		if (best < 0 || d < best_d) {
			best = (int)i;
			best_d = d;
		}
	}
	return best;
}

/* (um_lse_watch) a fill of the page watched, kept for the thread call to print */
static void
um_lse_note(uint64_t va, pmap_paddr_t pa, uint32_t state, unsigned nsites, unsigned inplace, bool done, uint32_t word)
{
	const uint32_t i = os_atomic_inc_orig(&um_lse_nseen, relaxed);

	if (i < 16) {
		um_lse_seen[i] = (struct um_lse_seen){
			.va = va, .pa = pa, .state = state, .nsites = nsites, .inplace = inplace, .done = done, .word = word,
		};
		os_atomic_thread_fence(release);
		if (um_lse.refill != NULL) {
			thread_call_enter(um_lse.refill);
		}
	}
}

/* --- what ran ---------------------------------------------------------------------------------------------------- */

/*
 * A word more likely data than an instruction: in A64's reserved space (UDF, and the small numbers) or all ones. The
 * cache's code sections have data -- tables of offsets, of masks, of constants -- and a word of data that has an
 * instruction's encoding is taken for it, made a branch, and the data is changed: so an instruction next to one of
 * these is left as it is. (Of the iOS 27 cache's: AudioCodecs' 3 "atomics" among coefficients, and no instruction.)
 */
static inline bool
um_lse_datalike(uint32_t x)
{
	return (x & 0x9e000000u) == 0 || x == 0xffffffffu;
}

static inline bool
um_lse_among_data(const uint32_t *w, unsigned i, unsigned n)
{
	return (i > 0 && um_lse_datalike(w[i - 1])) || (i + 1 < n && um_lse_datalike(w[i + 1]));
}

/*
 * The half-precision instructions, the reads of the timer and svc: trampolines of those only that ran -- that the stub
 * did, having trapped, and told of (um_uproc.learn, um_lse_learn()). Their encodings are data's too, and data that
 * looks like neither: libcompression's masks, (1 << n) - 1, are in its code, and 0x1fffffff is an FNMSUB of halves --
 * a branch in its place garbled what it decompressed, iconservicesagent's SVGs --; libsystem_m's doubles among its
 * functions; JavaScriptCore's, MapsUI's, BiomeStreams' tables of offsets, 0x0000c0xx the udf of a read of the timer.
 * Each its own trampoline, in a hole within reach, kept here by the word's place: the page's next fill (when it was let
 * go and read again) makes the branch to it.
 */
#define UM_LSE_LEARNED          4096            /* (a power of 2) */
#define UM_LSE_LEARNED_LOG2     12
static uint64_t um_lse_learned[UM_LSE_LEARNED];         /* (word + 1) << 32 | 1 << 31 | hole << 24 | offset; 0 free */

static inline uint32_t
um_lse_learned_slot(uint32_t word)
{
	return (word * 0x9e3779b1u) >> (32 - UM_LSE_LEARNED_LOG2);
}

/* the trampoline of the word (from the first mapping) that ran: 1 << 31 | hole << 24 | offset; 0 if none */
static uint32_t
um_lse_learned_at(uint32_t word)
{
	for (uint32_t i = um_lse_learned_slot(word), k = 0; k < UM_LSE_LEARNED; k++, i = (i + 1) & (UM_LSE_LEARNED - 1)) {
		const uint64_t e = os_atomic_load(&um_lse_learned[i], acquire);
		if (e == 0) {
			return 0;
		}
		if ((uint32_t)(e >> 32) == word + 1) {
			return (uint32_t)e;
		}
	}
	return 0;
}

/* its address in the region whose first mapping is first */
static inline uint64_t
um_lse_learned_addr(uint64_t first, uint32_t at)
{
	return first + um_lse.holes[(at >> 24) & 0x7f].start + (at & 0xffffff);
}

/* (the word's place, from the first mapping) one of the cache's instructions */
static bool
um_lse_in_code(uint32_t word)
{
	uint32_t lo = 0, hi = um_lse.ncode;

	while (lo < hi) {
		const uint32_t mid = (lo + hi) / 2;
		if (um_lse.code[mid].end <= word) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	return lo < um_lse.ncode && um_lse.code[lo].start <= word;
}

/* the kinds done only where they ran: the halves, the timer's reads, the system calls */
static inline bool
um_lse_learnable(int kind)
{
	return (kind == UM_LSE_FP16 && um_lse_do_fp16) || (kind == UM_LSE_COUNTER && um_lse_do_counter) ||
	       (kind == UM_LSE_SVC && um_lse_do_svc && um_lse_svc_entry != 0);
}

static inline unsigned
um_lse_learned_tramp(uint32_t insn, uint64_t site, uint64_t at, uint32_t *w)
{
	return um_lse_kind(insn) == UM_LSE_SVC ? um_lse_svc(site, at, um_lse_svc_entry, w) : um_lse_tramp(insn, site, at, w);
}

/* (lock held) the instruction at pc in pmap, whose region's first mapping is first, ran: its trampoline, and the branch */
static void
um_lse_learn_one(pmap_t pmap, uint64_t first, uint64_t pc)
{
	const uint64_t off = pc - first, size = pmap_um_page_size(pmap);
	const uint32_t word = (uint32_t)(off >> 2);
	uint64_t desc = 0;

	if ((pc & 3) != 0 || pc < first || off >= um_lse.span || size > UM_LSE_PAGE || !um_lse_in_code(word)) {
		return;
	}
	/* (its page as it is now: not there, it is done at its next fill) */
	const pmap_paddr_t pa = pmap_um_walk(pmap, pc & ~(size - 1), &desc);
	if (pa == 0) {
		return;
	}
	uint32_t *const w = (uint32_t *)phystokv((pa & ~(size - 1)) + (pc & (size - 1)));
	const uint32_t insn = *w;
	const int kind = um_lse_kind(insn);
	if (!um_lse_learnable(kind)) {
		return;         /* (a branch already: told of more than once) */
	}
	uint32_t at = um_lse_learned_at(word);
	if (at == 0) {
		uint32_t tramp[UM_LSE_WORDS];
		const unsigned n = um_lse_learned_tramp(insn, pc, pc + 4, tramp);      /* (its length, wherever it is) */
		const int hole = n == 0 || um_lse.learned >= UM_LSE_LEARNED / 4 * 3 ? -1 :
		    um_lse_choose(off & ~(size - 1), size, 4 * n);
		if (hole < 0) {
			um_lse.refused++;
			return;
		}
		struct um_lse_hole *const h = &um_lse.holes[hole];
		const uint64_t b = h->used, len = 4 * n;
		for (uint64_t o = b & ~(uint64_t)(UM_LSE_PAGE - 1); o < b + len; o += UM_LSE_PAGE) {
			if (um_lse_hole_page(h, o) == 0) {
				return;         /* (the pool is being refilled: when it runs again) */
			}
		}
		if (um_lse_learned_tramp(insn, pc, first + h->start + b, tramp) != n) {
			return;
		}
		(void)um_lse_hole_words(h, b, tramp, n, true);
		for (uint64_t p = b & ~(uint64_t)(UM_LSE_PAGE - 1); p < b + len; p += UM_LSE_PAGE) {
			const uint64_t from = MAX(p, b), to = MIN(p + UM_LSE_PAGE, b + len);
			um_sync_code((void *)(h->page[p / UM_LSE_PAGE] + from % UM_LSE_PAGE), to - from);
		}
		h->used = b + len;
		um_lse.bytes += len;
		um_lse.learned++;
		if (um_lse.learned >= 16 && (um_lse.learned & (um_lse.learned - 1)) == 0) {
			os_atomic_store(&um_lse.report, true, relaxed);
			thread_call_enter(um_lse.refill);       /* (which says how far it has got) */
		}
		at = 1u << 31 | (uint32_t)hole << 24 | (uint32_t)b;
		for (uint32_t i = um_lse_learned_slot(word);; i = (i + 1) & (UM_LSE_LEARNED - 1)) {
			if (um_lse_learned[i] == 0) {
				os_atomic_store(&um_lse_learned[i], (uint64_t)(word + 1) << 32 | at, release);
				break;
			}
		}
	}
	*w = um_lse_b(pc, um_lse_learned_addr(first, at));
	um_sync_code(w, sizeof(*w));
}

/*
 * (um_user_trap(), interrupts disabled) What the process's stub did, of the cache's half-precision instructions,
 * reads of the timer and system calls, since the last time (*seen: the ring's count then): made trampolines.
 */
void
um_lse_learn(pmap_t pmap, struct um_uproc *ctl, uint32_t *seen)
{
	const uint64_t first = um_lse_first(pmap);
	const uint32_t n = os_atomic_load(&ctl->learn_n, acquire);

	if (n == os_atomic_load(seen, relaxed) || first == 0 || os_atomic_load(&um_lse.state, acquire) != UM_LSE_READY ||
	    (!um_lse_do_fp16 && !um_lse_do_counter && !um_lse_do_svc)) {
		os_atomic_store(seen, n, relaxed);
		return;
	}
	lck_spin_lock(&um_lse_lock);
	/* (the stubs' entry, from the first that has one: the trampolines go there in every process) */
	const uint64_t entry = ctl->svc_entry;
	if (um_lse_svc_entry == 0 && entry >= UM_STUB_TEXT && entry < UM_STUB_TEXT_END && (entry & 3) == 0) {
		um_lse_svc_entry = entry;
	}
	uint32_t from = *seen;
	*seen = n;
	if (n - from > UM_LEARN_RING) {
		from = n - UM_LEARN_RING;
	}
	for (uint32_t i = from; i != n; i++) {
		const uint64_t pc = os_atomic_xchg(&ctl->learn[i % UM_LEARN_RING], 0, relaxed);
		if (pc != 0) {
			um_lse_learn_one(pmap, first, pc);
		}
	}
	lck_spin_unlock(&um_lse_lock);
}

/*
 * (um_user_text(): a page about to be run at va in pmap, at pa, with interrupts disabled) Its atomics made branches to
 * their trampolines. False if not done for want of a page for its block: the page is read through again at its next
 * fill (a refill of the pool is under way).
 */
bool
um_lse_patch(pmap_t pmap, uint64_t va, pmap_paddr_t pa, uint64_t size)
{
	const uint64_t first = um_lse_first(pmap);

	if (um_lse_watch != 0 && first == 0 && os_atomic_load(&um_lse_nregions, relaxed) != 0) {
		os_atomic_inc(&um_lse_unregioned, relaxed);
	}
	if (first == 0 || size > UM_LSE_PAGE || va < first || va - first >= um_lse.span) {
		return true;
	}
	/* (its instructions being read: the page is done at its next fill) */
	const uint32_t state = os_atomic_load(&um_lse.state, acquire);
	const bool watched = um_lse_watch != 0 && um_lse_watch - (va - first) < size;
	if (watched && state != UM_LSE_READY) {
		um_lse_note(va, pa, state, 0, 0, state != UM_LSE_READING,
		    ((uint32_t *)phystokv(pa))[(um_lse_watch - (va - first)) / 4]);
	}
	if (state != UM_LSE_READY) {
		return state != UM_LSE_READING;
	}
	if (os_atomic_inc(&um_lse.filled, relaxed) == 4096) {
		os_atomic_store(&um_lse.report, true, relaxed);
		thread_call_enter(um_lse.refill);       /* (which says how far it has got) */
	}
	uint32_t *const w = (uint32_t *)phystokv(pa);
	const uint64_t off = va - first;
	uint32_t tramp[UM_LSE_WORDS];
	uint16_t site[UM_LSE_SITES];
	unsigned nsites = 0, inplace = 0, objc = 0, learned = 0, among_data = 0;
	uint64_t len = 0;
	bool done = true;

	/* the instructions to do, read without the lock (most pages have none): LDAPR in place, the others' sites --
	 * of the page's instructions alone, the ranges of um_lse.code it has */
	const uint32_t w0 = (uint32_t)(off >> 2), w1 = (uint32_t)((off + size) >> 2);
	uint32_t lo = 0, hi = um_lse.ncode;
	while (lo < hi) {
		const uint32_t mid = (lo + hi) / 2;
		if (um_lse.code[mid].end <= w0) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	for (uint32_t c = lo; c < um_lse.ncode && um_lse.code[c].start < w1; c++) {
		const unsigned from = MAX(um_lse.code[c].start, w0) - w0, to = MIN(um_lse.code[c].end, w1) - w0;
		for (unsigned i = from; i < to; i++) {
			const int kind = um_lse_kind(w[i]);
			if (kind == UM_LSE_NONE) {
				if (um_lse_do_a53 && nsites < UM_LSE_SITES &&
				    um_lse_a53_site(w, i, (unsigned)(size >> 2), va + 4 * (uint64_t)i)) {
					site[nsites++] = (uint16_t)i;
				}
				/* (in place, as LDAPR: the EOR and the CBZ are both right, whichever a processor fetches) */
				if (um_lse_do_objc && w[i] == 0xca01014au) {
					const uint32_t cbz = um_lse_objc_site(w, i, (unsigned)(size >> 2));
					if (cbz != 0) {
						w[i] = cbz;
						objc++;
					}
				}
				continue;
			}
			if (um_lse_learnable(kind)) {
				/* (those that ran only, each with its own trampoline: um_lse_learn_one()) */
				const uint32_t at = um_lse_learned_at(w0 + i);
				if (at != 0) {
					w[i] = um_lse_b(va + 4 * (uint64_t)i, um_lse_learned_addr(first, at));
					learned++;
				}
				continue;
			}
			if (um_lse_among_data(w, i, (unsigned)(size >> 2))) {
				among_data++;
				continue;
			}
			if (kind == UM_LSE_RCPC) {
				if (um_lse_do_rcpc) {
					w[i] = um_lse_inplace(w[i]);
					inplace++;
				}
			} else if (((kind == UM_LSE_ATOMIC && um_lse_do_atomics) ||
			    (kind == UM_LSE_RCPC2 && um_lse_do_rcpc2) || (kind == UM_LSE_JSCVT && um_lse_do_jscvt)) &&
			    nsites < UM_LSE_SITES) {
				site[nsites++] = (uint16_t)i;
			}
		}
	}
	if (inplace != 0) {
		os_atomic_add(&um_lse.inplace, inplace, relaxed);
	}
	if (objc != 0) {
		os_atomic_add(&um_lse.objc, objc, relaxed);
	}
	if (among_data != 0) {
		os_atomic_add(&um_lse.among_data, among_data, relaxed);
	}
	if (nsites == 0) {
		goto synced;
	}
	lck_spin_lock(&um_lse_lock);
	/* (again under the lock: another fill of the page may have done them meanwhile) the trampolines' length (their
	 * place does not change it); CASP and a load to xzr have none, and stay traps */
	unsigned kept = 0;
	for (unsigned k = 0; k < nsites; k++) {
		const uint64_t at = va + 4 * site[k];
		const unsigned n = um_lse_tramp(w[site[k]], at, at + 4, tramp);
		if (n != 0) {
			site[kept++] = site[k];
			len += 4 * n;
		}
	}
	nsites = kept;
	if (nsites == 0) {
		goto out;
	}
	/* the page's block: the one it had, or a new one */
	const uint32_t page = (uint32_t)(off >> 12) + 1;
	struct um_lse_rec *rec = um_lse_rec(page);
	if (rec == NULL) {
		um_lse.refused += nsites;
		goto out;
	}
	const bool known = rec->page == page;
	int hole;
	uint64_t b;
	if (known) {
		hole = (int)(rec->where >> 24);
		b = rec->where & 0xffffff;
	} else {
		hole = um_lse_choose(off, size, len);
		if (hole < 0) {
			um_lse.refused += nsites;
			goto out;
		}
		b = um_lse.holes[hole].used;
		/* (the block's pages first: none written into unless it can be had whole) */
		for (uint64_t o = b & ~(uint64_t)(UM_LSE_PAGE - 1); o < b + len; o += UM_LSE_PAGE) {
			if (um_lse_hole_page(&um_lse.holes[hole], o) == 0) {
				done = false;
				goto out;
			}
		}
	}
	struct um_lse_hole *const h = &um_lse.holes[hole];
	const uint64_t base = first + h->start;         /* (the hole's address in this region) */
	/* the trampolines: written, or (a block it had) the same as written then -- else the page is left as it is */
	uint64_t o = b;
	for (unsigned k = 0; k < nsites; k++) {
		const uint64_t at = va + 4 * site[k];
		const unsigned n = um_lse_tramp(w[site[k]], at, base + o, tramp);
		if (n == 0 || !um_lse_hole_words(h, o, tramp, n, !known)) {
			um_lse.refused += nsites;
			goto out;
		}
		o += 4 * n;
	}
	if (!known) {
		rec->page = page;
		rec->where = (uint32_t)hole << 24 | (uint32_t)b;
		um_lse.nrecs++;
		h->used = b + len;
		um_lse.bytes += len;
		/* (the block's words where the processors fetch them, before any branch to them) */
		for (uint64_t p = b & ~(uint64_t)(UM_LSE_PAGE - 1); p < b + len; p += UM_LSE_PAGE) {
			const uint64_t from = MAX(p, b), to = MIN(p + UM_LSE_PAGE, b + len);
			um_sync_code((void *)(h->page[p / UM_LSE_PAGE] + from % UM_LSE_PAGE), to - from);
		}
	}
	o = b;
	for (unsigned k = 0; k < nsites; k++) {
		const uint64_t at = va + 4 * site[k];
		const unsigned n = um_lse_tramp(w[site[k]], at, base + o, tramp);
		w[site[k]] = um_lse_b(at, base + o);
		o += 4 * n;
	}
	um_lse.pages++;
	um_lse.sites += nsites;
	if (um_lse.pages >= um_lse.next_report) {
		um_lse.next_report *= 4;
		os_atomic_store(&um_lse.report, true, relaxed);
		thread_call_enter(um_lse.refill);       /* (which says how far it has got) */
	}
out:
	lck_spin_unlock(&um_lse_lock);
synced:
	if (watched) {
		um_lse_note(va, pa, state, nsites, inplace + objc, done, w[(um_lse_watch - (va - first)) / 4]);
	}
	if (nsites != 0 || inplace != 0 || objc != 0 || learned != 0) {
		um_sync_code(w, size);
	}
	return done;
}

/*
 * (um_user_fault(): an access at far that pmap's tables do not map) A hole's page that has trampolines: the fill
 * that maps it, read and run, and true; false if far is none (or is written).
 */
bool
um_lse_fill(pmap_t pmap, uint64_t far, bool write, uint64_t size, struct um_op *op)
{
	const uint64_t first = um_lse_first(pmap);

	if (first == 0 || write || size > UM_LSE_PAGE || far < first) {
		return false;
	}
	const uint64_t off = far - first;
	for (uint32_t i = 0; i < um_lse.nholes; i++) {
		const struct um_lse_hole *h = &um_lse.holes[i];
		if (off < h->start || off >= h->end) {
			continue;
		}
		const vm_offset_t page = os_atomic_load(&h->page[(off - h->start) / UM_LSE_PAGE], acquire);
		if (page == 0) {
			return false;
		}
		/* (a process of 4 KB pages: its part of the hole's page) */
		const uint64_t part = ((off - h->start) % UM_LSE_PAGE) & ~(size - 1);
		*op = (struct um_op){
			.kind = UM_OP_MAP, .prot = UM_PROT_READ | UM_PROT_EXEC, .va = far & ~(size - 1), .len = size,
			.off = kvtophys(page) + part - gPhysBase,
		};
		return true;
	}
	return false;
}
