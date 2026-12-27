/*
 * Darwin GSI: the processes of the system (doc/gsi/gsi-internals.md, gsi_user.h). A process is a Linux process
 * that runs the stub; a thread of it in user mode is a Linux thread of that process, and the same thread in the kernel
 * is its kernel stack's Linux thread in the launcher's process (gsi_thread.c), which waits while the other runs.
 *
 * Going back to user mode -- the processor's eret, arm64_thread_exception_return() -- is: the ASTs taken as
 * locore.s takes them, the thread's registers written to its page, the stub's thread woken, and a wait until it
 * traps. A trap is then what an exception from EL0 is on a phone: its registers become the thread's saved state,
 * and sleh_synchronous() has it with the ESR the hardware would have given (svc, an abort, an undefined
 * instruction, brk). An interrupt of the processor while the thread is in user mode is GSI_SIG_KICK to the stub's
 * thread (gsi_cpu_raise()), which traps; the kernel then takes it with the thread's state saved.
 *
 * The process's TLB is its mappings of the memory file. A fault whose page the tables allow is a miss: the kernel
 * answers it with the mapping to make (a fill), and nothing of the VM's runs. An invalidation of the tables takes
 * mappings away, in the process, before it returns (gsi_user_flush(): the stub's service thread does it): a
 * shootdown. A fill read from the tables races a flush: the stub undoes one made after a flush had begun.
 */
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <mach/shared_region.h>
#include <kern/ast.h>
#include <kern/backtrace.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/policy_internal.h>
#include <kern/queue.h>
#include <kern/recount.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <vm/pmap.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include <arm/commpage/commpage.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <arm/pmap.h>
#include <arm64/proc_reg.h>

#include "gsi_boot.h"
#include "gsi_cpu.h"
#include "gsi_linux.h"
#include "gsi_user.h"

/* the kernel's time over the host counter's (pexpert/arm/pe_identify_machine.c): a process's reads of it the same */
extern bool darwin_timebase_24;
extern uint64_t darwin_tb_num, darwin_tb_den;

#define LNX_SIGKILL             9
#define LNX_ESRCH               3
#define LNX_ETIMEDOUT           110

extern struct gsi_boot gsi_boot_info;
extern pmap_paddr_t pmap_gsi_walk(pmap_t pmap, vm_map_address_t va, uint64_t *descp);
extern uint64_t pmap_gsi_page_size(pmap_t pmap);
/* (gsi_lse.c) */
extern bool gsi_lse_patch(pmap_t pmap, uint64_t va, pmap_paddr_t pa, uint64_t size);
extern void gsi_lse_learn(pmap_t pmap, struct gsi_uproc *ctl, uint32_t *seen);
extern bool gsi_lse_fill(pmap_t pmap, uint64_t far, bool write, uint64_t size, struct gsi_op *op);
void gsi_sync_code(void *start, size_t len);
extern void *pmap_gsi_set_proc(pmap_t pmap, void *proc);
extern void sleh_synchronous(arm_context_t *context, uint64_t esr, vm_offset_t far, bool did_initiate_panic_lockdown);
extern long gsi_spawn(const char *path, char *const argv[], char *const envp[], void *stack);  /* gsi_gate.s */
extern void gsi_run_on(vm_offset_t sp, const void *fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d) __dead2;

void gsi_user_flush(pmap_t pmap, vm_map_address_t va, vm_map_size_t len);
void gsi_user_pmap_destroy(pmap_t pmap);
void gsi_user_thread_destroy(thread_t thread);
void arm64_thread_exception_return(void) __dead2;
void thread_bootstrap_return(void) __dead2;

/* a process of the system, the kernel's side (the pmap's reserved0) */
struct gsi_proc {
	pmap_t                  pmap;
	struct gsi_uproc        *ctl;           /* the process's page */
	int32_t                 tgid;
	uint32_t                refs;           /* the pmap's, one, and one per thread attached */
	uint32_t                nthreads;
	bool                    dead;           /* killed: nothing is asked of it any more */
	bool                    lost;           /* and not by the kernel: its stub went by itself (gsi_user_lost()) */
	bool                    stale;          /* flushed while no thread was attached: all of it, before the next */
	uint64_t                flush_end;      /* the flushes done (ctl->flush_begin: begun) */
	/*
	 * Its threads that may be running its code now (from gsi_user_run()'s resume to the trap that ends it): with none,
	 * nothing of it reads the mappings a flush takes away, and the flush waits for its next resume -- pending[], one
	 * request then for all of them. Otherwise a nested pmap's flush (the shared region's: a page of the dyld cache
	 * taken away) asked every process at once, one after the other under a spin lock: some 150 of them, half a second.
	 */
	uint32_t                running;
	uint32_t                npending;
	bool                    flushing;       /* the ones put off are being done: none of its threads runs till then */
	struct gsi_op           pending[GSI_FLUSH_OPS];
	lck_spin_t              lock;           /* its slots, its threads running, the flushes put off */
	/*
	 * Its requests to the service thread, one at a time (ctl's kind, ops and answer): taken under lock, or alone, and
	 * lock is given up while the stub does what was asked (gsi_proc_flush(), gsi_proc_pending_locked(), a thread's
	 * start). With it held throughout, every thread of the process that trapped or resumed meanwhile waited for the
	 * stub's answer, spinning: a tenth of the launcher's time with the phone idle.
	 */
	lck_spin_t              req;
	queue_chain_t           link;           /* gsi_procs */
	struct gsi_uthread      *pages[GSI_THREADS_MAX];
	uint8_t                 used[GSI_THREADS_MAX];
	struct gsi_shadow       *shadow;        /* boot-arg gsi_shadow=1: what its TLB holds, as the kernel filled it */
	uint32_t                sweep;          /* the shadow's next entry to check against the tables */
	struct gsi_trapstat     *stat;          /* boot-arg gsi_trapstat=SECONDS: its traps, counted */
	uint64_t                *nested;        /* the parts of the shared region it may have filled (gsi_nested_may()) */
	uint32_t                learn_seen;     /* ctl->learn_n as gsi_lse_learn() last took the ring */
};

/*
 * What the processes' traps are (boot-arg gsi_trapstat=SECONDS): every so many seconds the processes that trapped
 * most since the last report, on the console -- their system calls by number (BSD's; Mach's traps negative), their
 * faults that a fill of the TLB answered and those the VM took, and the kicks (another processor's interrupt). A
 * process's own code is the host's, at its speed; what makes it slow here is how often it leaves it.
 */
#define GSI_STAT_BSD            560
#define GSI_STAT_MACH           128
#define GSI_STAT_TOP            6
struct gsi_trapstat {
	uint64_t        total;
	uint32_t        kick, fill, fault, other;
	uint32_t        fast;           /* the system calls without a signal (gsi_user.h's GSI_SVC_*) */
	uint32_t        bsd[GSI_STAT_BSD], mach[GSI_STAT_MACH];
};
static TUNABLE(uint32_t, gsi_trapstat, "gsi_trapstat", 0);

/*
 * A test of the TLB's protocol (boot-arg gsi_shadow=1): each process's fills as the kernel made them, a page each,
 * in a table of GSI_SHADOW entries indexed by the page's number, cleared by the flushes. A fill of a page the table
 * has with another physical page is one whose flush never came: the process went on with the page it had.
 */
#define GSI_SHADOW              32768
#define GSI_SHADOW_SHIFT        12      /* (the pmap's pages, not the kernel's PAGE_SIZE: 16K over a 4K pmap) */
struct gsi_shadow {
	uint64_t        va, pa;
	uint64_t        since;          /* when the tables were first seen to have another page there (0: they have it) */
	uint64_t        pte;            /* the last descriptor written there since the fill, and by what */
	uintptr_t       bt[6];
};
static TUNABLE(bool, gsi_shadow, "gsi_shadow", false);
/*
 * How long a thread's halves wait for each other awake before they sleep (gsi_spin_change()), in microseconds:
 * gsi_spin the process's, for the kernel's answer to its trap; gsi_kspin the kernel's, for its process's next trap.
 * (15 and 5, not the 50 and 20 before: less of the fast cores spent waiting awake. On the POCO X5 Pro apps opened at
 * 53-55 frames a second before and 54-59 after, over two runs: a small gain, if any.)
 */
static TUNABLE(uint32_t, gsi_spin_us, "gsi_spin", 15);
static TUNABLE(uint32_t, gsi_kspin_us, "gsi_kspin", 5);
static uint64_t gsi_spin_ticks, gsi_kspin_ticks;
/*
 * The kernel's wait for the next trap is each thread's own (gsi_kthread.kspin, gsi_kspin_note()): a thread whose code
 * runs longer than gsi_kspin between its traps would have its processor wait awake for nothing every time. As
 * Linux's haltpoll adapts its poll, from how long the code ran (the stub's gsi_uthread.trap_at): the whole of gsi_kspin
 * again after a run it would have caught, half as long after one it would not have, none below an eighth of it.
 * Boot-arg gsi_kspin_adapt=0: gsi_kspin for every wait, as before.
 */
static TUNABLE(bool, gsi_kspin_adapt, "gsi_kspin_adapt", true);
/* (gsi_trapstat) those waits: the traps caught awake, those slept for, and how long they were awake in all */
static uint64_t gsi_kwait_awake, gsi_kwait_slept, gsi_kwait_ticks;
/*
 * (gsi_trapstat) the threads that went off their processor in their trap (gsi_user_off_cpu()), answered: the stubs told
 * to sleep at once, and those left awake; of each, the ones answered within gsi_spin of the trap, which a wait awake
 * catches
 */
static uint64_t gsi_off_told, gsi_off_told_soon, gsi_off_kept, gsi_off_kept_soon;

static uint64_t
gsi_host_ticks(uint32_t us)
{
	uint64_t freq;

	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(freq));
	return freq * us / 1000000;
}
static uint32_t gsi_shadow_reports, gsi_shadow_printed;
/* (found with interrupts disabled, printed later with them on: gsi_shadow_print()) */
static struct {
	uint64_t        va, pa, left, pc, desc, esr;
	int32_t         tgid, code;
	bool            ready, sweep;
	uint64_t        pte, desc2, desc3;
	uintptr_t       bt[6];
} gsi_shadow_log[40];

static void
gsi_shadow_print(void)
{
	while (gsi_shadow_printed < MIN(os_atomic_load(&gsi_shadow_reports, acquire), 40)) {
		uint32_t i = gsi_shadow_printed;

		if (!os_atomic_load(&gsi_shadow_log[i].ready, acquire) ||
		    !os_atomic_cmpxchg(&gsi_shadow_printed, i, i + 1, relaxed)) {
			return;
		}
		if (gsi_shadow_log[i].code == -1) {
			printf("gsi: shadow: process %d, page %llx (%llx): table [%llx, +%llx) out, flushed [%llx, %llx); "
			    "written %llx by %llx; in the table %llx\n", gsi_shadow_log[i].tgid,
			    gsi_shadow_log[i].va, gsi_shadow_log[i].left, gsi_shadow_log[i].pa,
			    gsi_shadow_log[i].desc & 0x0fffffffffffffffULL, gsi_shadow_log[i].pc, gsi_shadow_log[i].esr,
			    gsi_shadow_log[i].pte, gsi_shadow_log[i].desc2, gsi_shadow_log[i].desc3);
			continue;
		}
		if (gsi_shadow_log[i].sweep) {
			printf("gsi: shadow: process %d, page %llx: has %llx in its TLB, the tables %llx (desc %llx) "
			    "for 50 ms and more: a flush that never came; written %llx by %lx %lx %lx %lx %lx %lx\n",
			    gsi_shadow_log[i].tgid, gsi_shadow_log[i].va, gsi_shadow_log[i].left, gsi_shadow_log[i].pa,
			    gsi_shadow_log[i].desc, gsi_shadow_log[i].pte, gsi_shadow_log[i].bt[0], gsi_shadow_log[i].bt[1],
			    gsi_shadow_log[i].bt[2], gsi_shadow_log[i].bt[3], gsi_shadow_log[i].bt[4], gsi_shadow_log[i].bt[5]);
			continue;
		}
		printf("gsi: shadow: process %d, page %llx: filled with %llx, but %llx was left there (no flush); "
		    "pc %llx, desc %llx, host esr %llx code %d\n", gsi_shadow_log[i].tgid, gsi_shadow_log[i].va,
		    gsi_shadow_log[i].pa, gsi_shadow_log[i].left, gsi_shadow_log[i].pc, gsi_shadow_log[i].desc,
		    gsi_shadow_log[i].esr, gsi_shadow_log[i].code);
	}
}

/* (p->lock held) */
static void
gsi_shadow_flush_locked(struct gsi_proc *p, uint64_t va, uint64_t len)
{
	if (p->shadow == NULL) {
		return;
	}
	if (len >= ((uint64_t)GSI_SHADOW << GSI_SHADOW_SHIFT)) {
		bzero(p->shadow, sizeof(struct gsi_shadow) * GSI_SHADOW);
		return;
	}
	for (uint64_t a = va & ~((1ULL << GSI_SHADOW_SHIFT) - 1); a < va + len; a += 1ULL << GSI_SHADOW_SHIFT) {
		struct gsi_shadow *e = &p->shadow[(a >> GSI_SHADOW_SHIFT) % GSI_SHADOW];

		if (e->va == a) {
			e->va = e->pa = e->since = 0;
		}
	}
}

/*
 * (pmap.c's pmap_tte_remove(), pmap's lock held) A table of [base, base + size) taken out of a process's pmap, the
 * TLB flushed for [va_start, va_end) only: a page the shadow has outside that is a mapping left without a flush.
 */
void
gsi_user_tte_removed(pmap_t pmap, uint64_t base, uint64_t size, uint64_t va_start, uint64_t va_end, unsigned level,
    const uint64_t *table)
{
	struct gsi_proc *p;

	if (!gsi_shadow || (p = (struct gsi_proc *)pmap->reserved0) == NULL || p->shadow == NULL) {
		return;
	}
	struct backtrace_control ctl = BTCTL_INIT;
	uintptr_t bt[8] = { 0 };
	(void)backtrace(bt, 8, &ctl, NULL);
	lck_spin_lock(&p->lock);
	for (uint32_t i = 0; i < GSI_SHADOW; i++) {
		struct gsi_shadow *e = &p->shadow[i];

		if (e->va == 0 || e->va < base || e->va >= base + size || (e->va >= va_start && e->va < va_end)) {
			continue;
		}
		uint32_t n = os_atomic_inc_orig(&gsi_shadow_reports, relaxed);
		if (n < 40) {
			gsi_shadow_log[n].tgid = p->tgid;
			gsi_shadow_log[n].va = e->va;
			gsi_shadow_log[n].pa = base;
			gsi_shadow_log[n].left = e->pa;
			gsi_shadow_log[n].desc = ((uint64_t)level << 60) | size;
			gsi_shadow_log[n].pc = va_start;
			gsi_shadow_log[n].esr = va_end;
			gsi_shadow_log[n].code = -1;
			memcpy(gsi_shadow_log[n].bt, bt + 1, sizeof(gsi_shadow_log[n].bt));
			/* (and the entry's own writer, if one wrote it since the fill) */
			gsi_shadow_log[n].pte = e->pte;
			gsi_shadow_log[n].desc2 = e->bt[0];
			/* (the page's descriptor in the table taken out: still a mapping, or not) */
			gsi_shadow_log[n].desc3 = table != NULL ? table[(e->va - base) >> GSI_SHADOW_SHIFT] : 0xbad;
			os_atomic_store(&gsi_shadow_log[n].ready, true, release);
		}
		e->va = e->pa = e->since = 0;
	}
	lck_spin_unlock(&p->lock);
}

/*
 * The pages of the memory gsi_user_patch_text() has read through, as they are now (gsi_text): a word each 4 KB of the
 * machine's memory, its low bit set once the page was read through, the rest a count that every change of the page's
 * mappings that may come with new content raises, clearing the bit (gsi_user_pte()): a mapping that lets the page be
 * written, made or ended, and any mapping of it ended or moved to another page. A page gets other content -- freed
 * and used again, read from its file again -- only once no process maps it, and a process writes one only through a
 * mapping that lets it. A fill of a page whose bit is set leaves its words alone: the shared cache's code, which every
 * process runs, is read through once, not at each fault of each of them (up to gsi_around pages a fault,
 * read word by word: a fifth of the kernel's own time while the home screen paged, in gsi_fill_op()). The bit is set only if the
 * page is still mapped there once it has been read through, and its count is still the one read before: a page
 * changed meanwhile is read through again at its next fill. What a process writes through one mapping of a page that
 * another runs, both kept (a JIT's), is read through at the next change of its mappings, not at the next fill.
 * Boot-arg gsi_text_once=0: every fill reads its page through.
 */
static TUNABLE(bool, gsi_text_once, "gsi_text_once", true);
#define GSI_TEXT_SHIFT          12              /* (a word a 4 KB page: the processes' pages are of 4 KB or 16 KB) */
#define GSI_TEXT_MOST           4               /* (words of a page of the largest) */
static uint32_t *gsi_text;                      /* (gsi_text_pages words: made with the first process) */
static uint64_t gsi_text_pages;
static uint64_t gsi_text_read, gsi_text_kept;   /* pages read through, and fills that needed not (gsi_trapstat) */

/* the first of the page's words, NULL where none are kept (not a page of the machine's memory) */
static uint32_t *
gsi_text_words(pmap_paddr_t pa, uint64_t size)
{
	uint32_t *const text = os_atomic_load(&gsi_text, acquire);

	if (text == NULL || pa < gPhysBase || size < (1ULL << GSI_TEXT_SHIFT) || (size >> GSI_TEXT_SHIFT) > GSI_TEXT_MOST) {
		return NULL;
	}
	const uint64_t n = (pa - gPhysBase) >> GSI_TEXT_SHIFT;
	return n + (size >> GSI_TEXT_SHIFT) <= gsi_text_pages ? &text[n] : NULL;
}

static void
gsi_text_forget(pmap_paddr_t pa, uint64_t size)
{
	uint32_t *const w = gsi_text_words(pa & ~(size - 1), size);
	uint32_t was, now;

	for (uint64_t i = 0; w != NULL && i < (size >> GSI_TEXT_SHIFT); i++) {
		os_atomic_rmw_loop(&w[i], was, now, release, {
			now = (was + 2) & ~1u;
		});
	}
}

/* (gsi_user_pte()) a mapping of size bytes in a process's pmap from old to pte: what may come with new content */
static void
gsi_text_changed(uint64_t old, uint64_t pte, uint64_t size)
{
	const bool was = (old & ARM_PTE_TYPE_MASK) == ARM_PTE_TYPE_VALID, is = (pte & ARM_PTE_TYPE_MASK) == ARM_PTE_TYPE_VALID;
	const pmap_paddr_t from = old & ARM_PTE_PAGE_MASK & ~(size - 1), to = pte & ARM_PTE_PAGE_MASK & ~(size - 1);
	const bool from_writable = was && (old & ARM_PTE_APMASK) == ARM_PTE_AP(AP_RWRW);
	const bool to_writable = is && (pte & ARM_PTE_APMASK) == ARM_PTE_AP(AP_RWRW);

	if (was && (!is || from != to || from_writable || to_writable)) {
		gsi_text_forget(from, size);
	}
	if (to_writable && (!was || from != to)) {
		gsi_text_forget(to, size);
	}
}

/* (pmap.c's write_pte_fast(), a process's pmap's descriptor written, old before) its page's text; the shadow's writer */
void
gsi_user_pte(pmap_t pmap, vm_map_address_t va, uint64_t old, uint64_t pte, unsigned int count)
{
	struct gsi_proc *p;

	/* (count descriptors of the pmap's pages, one VM page: written together, each the next page of the one before) */
	gsi_text_changed(old, pte, pmap_gsi_page_size(pmap) * count);
	if (!gsi_shadow || (p = (struct gsi_proc *)pmap->reserved0) == NULL || p->shadow == NULL) {
		return;
	}
	for (unsigned int k = 0; k < count; k++, va += 1ULL << GSI_SHADOW_SHIFT) {
		struct gsi_shadow *e = &p->shadow[(va >> GSI_SHADOW_SHIFT) % GSI_SHADOW];
		if (e->va != (va & ~((1ULL << GSI_SHADOW_SHIFT) - 1))) {
			continue;
		}
		struct backtrace_control ctl = BTCTL_INIT;
		uintptr_t bt[8] = { 0 };
		(void)backtrace(bt, 8, &ctl, NULL);
		e->pte = pte;
		memcpy(e->bt, bt + 2, sizeof(e->bt));
	}
}

/*
 * (p->lock held, interrupts disabled) Some of the shadow against the tables: an entry whose page the tables no
 * longer have there, 50 ms on, is a mapping the process still has with no flush on its way.
 */
static void
gsi_shadow_sweep_locked(struct gsi_proc *p)
{
	const uint64_t now = mach_absolute_time();
	uint64_t limit;

	if (p->shadow == NULL || p->dead) {
		return;
	}
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &limit);
	for (int k = 0; k < 256; k++) {
		struct gsi_shadow *e = &p->shadow[p->sweep++ % GSI_SHADOW];
		uint64_t desc = 0;

		if (e->va == 0) {
			continue;
		}
		const pmap_paddr_t pa = pmap_gsi_walk(p->pmap, e->va, &desc);
		const uint64_t ppa = pa & ~(pmap_gsi_page_size(p->pmap) - 1);
		if (pa != 0 && ppa == e->pa) {
			e->since = 0;
			continue;
		}
		if (e->since == 0) {
			e->since = now;
			continue;
		}
		if (now - e->since < limit) {
			continue;
		}
		uint32_t n = os_atomic_inc_orig(&gsi_shadow_reports, relaxed);
		if (n < 40) {
			gsi_shadow_log[n].tgid = p->tgid;
			gsi_shadow_log[n].va = e->va;
			gsi_shadow_log[n].pa = pa;
			gsi_shadow_log[n].left = e->pa;
			gsi_shadow_log[n].desc = desc;
			gsi_shadow_log[n].sweep = true;
			gsi_shadow_log[n].pte = e->pte;
			memcpy(gsi_shadow_log[n].bt, e->bt, sizeof(e->bt));
			os_atomic_store(&gsi_shadow_log[n].ready, true, release);
		}
		e->va = e->pa = e->since = 0;
	}
}

/* a thread's, the kernel's side (machine.gsi_user) */
struct gsi_kthread {
	struct gsi_proc         *proc;
	struct gsi_uthread      *ut;
	uint32_t                slot;
	bool                    killed;         /* its process killed for its stub's going (gsi_user_ready()) */
	uint8_t                 ended;          /* why its turn ended without a trap, said at the kick: GSI_ENDED_* */
	/* faults one after the other at the same place, each answered with a fill (gsi_fault_loop()) */
	uint32_t                loop_count;
	uint64_t                loop_pc, loop_far;
	uint64_t                kspin;          /* how long its processor waits awake for its next trap (gsi_kspin_note()) */
	bool                    off_cpu;        /* off its processor since its trap (gsi_user_off_cpu()) */
	bool                    tell;           /* its stub told to sleep when it is: its last such wait was long */
};

extern char *proc_name_address(void *p);
extern void *get_bsdtask_info(task_t);
extern void psignal(void *p, int sig);          /* (bsd/kern/kern_sig.c: struct proc *) */
#define GSI_DARWIN_SIGKILL      9

static LCK_GRP_DECLARE(gsi_user_grp, "gsi_user");
static LCK_SPIN_DECLARE(gsi_procs_lock, &gsi_user_grp);
static queue_head_t gsi_procs = QUEUE_HEAD_INITIALIZER(gsi_procs);

#define gsi_proc_of(pmap)       ((struct gsi_proc *)(pmap)->reserved0)

/* --- the shared pages ------------------------------------------------------------------------------------- */

/* a page of the memory file for the kernel and a process to share: GSI_PAGE, contiguous, aligned */
static void *
gsi_shared_alloc(void)
{
	vm_offset_t va = 0;

	/* (aligned in the file too, not only contiguous: a host whose pages are 16 KB maps it whole or not at all) */
	if (kmem_alloc_contig(kernel_map, &va, GSI_PAGE, GSI_PAGE - 1, 0, (ppnum_t)(atop(GSI_PAGE) - 1),
	    KMA_KOBJECT | KMA_NOPAGEWAIT, VM_KERN_MEMORY_OSFMK) != KERN_SUCCESS) {
		panic("gsi: no page to share with a process");
	}
	bzero((void *)va, GSI_PAGE);
	return (void *)va;
}

static void
gsi_shared_free(void *page)
{
	kmem_free(kernel_map, (vm_offset_t)page, GSI_PAGE);
}

static uint64_t
gsi_shared_off(const void *page)
{
	return (uint64_t)kvtophys((vm_offset_t)page) - gPhysBase;
}

/* --- waiting on the process --------------------------------------------------------------------------------- */

static bool
gsi_proc_alive(struct gsi_proc *p)
{
	return gsi_sys2(LNX_kill, p->tgid, 0) != -LNX_ESRCH;
}

/* until *word != old, or a second: false if it timed out (the futex is the file's page: shared, not private) */
static bool
gsi_wait_change(volatile uint32_t *word, uint32_t old)
{
	struct lnx_timespec ts = { .tv_sec = 1, .tv_nsec = 0 };

	if (os_atomic_load(word, acquire) != old) {
		return true;
	}
	return gsi_sys6(LNX_futex, word, LNX_FUTEX_WAIT, old, &ts, 0, 0) != -LNX_ETIMEDOUT ||
	       os_atomic_load(word, acquire) != old;
}

static void
gsi_wake(volatile uint32_t *word)
{
	gsi_sys6(LNX_futex, word, LNX_FUTEX_WAKE, INT32_MAX, 0, 0, 0);
}

/* the thread's state while it is OLD: awake for a while, then asleep and counted (gsi_spin_change()); as gsi_wait_change() */
static bool
gsi_wait_state(struct gsi_uthread *ut, uint32_t old, uint64_t ticks, bool *slept)
{
	if (gsi_spin_change(&ut->state, old, ticks)) {
		return true;
	}
	if (slept != NULL) {
		*slept = true;
	}
	os_atomic_inc(&ut->sleepers, seq_cst);
	os_atomic_thread_fence(seq_cst);
	bool changed = gsi_wait_change(&ut->state, old);
	os_atomic_dec(&ut->sleepers, seq_cst);
	return changed;
}

/* a request to the service thread, and its answer; with p->req held. False if the process is gone. */
static bool
gsi_proc_request(struct gsi_proc *p, uint32_t kind)
{
	struct gsi_uproc *ctl = p->ctl;

	if (p->dead) {
		return false;
	}
	ctl->kind = kind;
	uint32_t req = os_atomic_inc(&ctl->req, release);
	gsi_wake(&ctl->req);
	for (;;) {
		uint32_t done = os_atomic_load(&ctl->done, acquire);
		if (done == req) {
			return true;
		}
		if (!gsi_wait_change(&ctl->done, done) && !gsi_proc_alive(p)) {
			p->dead = true;
			p->lost = true;
			return false;
		}
	}
}

/* --- what the processes' traps are (gsi_trapstat) ------------------------------------------------------------- */

static struct {
	char                    name[16];
	int32_t                 tgid;
	struct gsi_trapstat     s;
} gsi_stat_top[GSI_STAT_TOP];
static thread_call_t gsi_stat_call;

static void gsi_flush_report(void);

/* the traps the stubs answered by themselves (gsi_uproc.stub_traps): the processes with the most */
static struct {
	char            name[16];
	int32_t         tgid;
	uint32_t        n[GSI_ST_KINDS];
	uint64_t        total;
} gsi_stub_top[GSI_STAT_TOP];

static void
gsi_trapstat_report(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	struct gsi_proc *top[GSI_STAT_TOP] = { NULL }, *p;
	unsigned n = 0, nstub = 0;

	lck_spin_lock(&gsi_procs_lock);
	qe_foreach_element(p, &gsi_procs, link) {
		uint32_t k[GSI_ST_KINDS];
		uint64_t total = 0;
		for (unsigned j = 0; j < GSI_ST_KINDS; j++) {
			k[j] = os_atomic_xchg(&p->ctl->stub_traps[j], 0, relaxed);
			total += k[j];
		}
		if (total == 0) {
			continue;
		}
		unsigned i = nstub < GSI_STAT_TOP ? nstub++ : GSI_STAT_TOP;
		while (i > 0 && gsi_stub_top[i - 1].total < total) {
			if (i < GSI_STAT_TOP) {
				gsi_stub_top[i] = gsi_stub_top[i - 1];
			}
			i--;
		}
		if (i < GSI_STAT_TOP) {
			strlcpy(gsi_stub_top[i].name, p->ctl->name, sizeof(gsi_stub_top[i].name));
			gsi_stub_top[i].tgid = p->tgid;
			memcpy(gsi_stub_top[i].n, k, sizeof(k));
			gsi_stub_top[i].total = total;
		}
	}
	qe_foreach_element(p, &gsi_procs, link) {
		if (p->stat == NULL || p->stat->total == 0) {
			continue;
		}
		unsigned i = n < GSI_STAT_TOP ? n++ : GSI_STAT_TOP;
		while (i > 0 && top[i - 1]->stat->total < p->stat->total) {
			if (i < GSI_STAT_TOP) {
				top[i] = top[i - 1];
			}
			i--;
		}
		if (i < GSI_STAT_TOP) {
			top[i] = p;
		}
	}
	for (unsigned i = 0; i < n; i++) {
		strlcpy(gsi_stat_top[i].name, top[i]->ctl->name, sizeof(gsi_stat_top[i].name));
		gsi_stat_top[i].tgid = top[i]->tgid;
		gsi_stat_top[i].s = *top[i]->stat;
	}
	qe_foreach_element(p, &gsi_procs, link) {
		if (p->stat != NULL) {
			bzero(p->stat, sizeof(*p->stat));
		}
	}
	lck_spin_unlock(&gsi_procs_lock);

	for (unsigned i = 0; i < n; i++) {
		struct gsi_trapstat *s = &gsi_stat_top[i].s;
		char calls[160];
		size_t at = 0;

		calls[0] = '\0';
		for (int k = 0; k < 6; k++) {
			int best = 0;
			uint32_t most = 0;
			for (int c = 0; c < GSI_STAT_BSD; c++) {
				if (s->bsd[c] > most) {
					most = s->bsd[c];
					best = c;
				}
			}
			for (int c = 1; c < GSI_STAT_MACH; c++) {
				if (s->mach[c] > most) {
					most = s->mach[c];
					best = -c;
				}
			}
			if (most == 0 || at >= sizeof(calls)) {
				break;
			}
			at += (size_t)snprintf(calls + at, sizeof(calls) - at, " %d:%u", best, most);
			if (best >= 0) {
				s->bsd[best] = 0;
			} else {
				s->mach[-best] = 0;
			}
		}
		printf("gsi-traps: %s[%d] %llu in %us: fills %u, faults %u, kicks %u, other %u, calls without a signal %u; calls%s\n",
		    gsi_stat_top[i].name, gsi_stat_top[i].tgid, s->total, gsi_trapstat, s->fill, s->fault, s->kick, s->other, s->fast,
		    calls);
	}
	for (unsigned i = 0; i < nstub; i++) {
		printf("gsi-traps: %s[%d]'s stub answered %llu in %us: timer %u, halves %u, other SIMD %u, atomics %u\n",
		    gsi_stub_top[i].name, gsi_stub_top[i].tgid, gsi_stub_top[i].total, gsi_trapstat, gsi_stub_top[i].n[GSI_ST_COUNTER],
		    gsi_stub_top[i].n[GSI_ST_FP16], gsi_stub_top[i].n[GSI_ST_SIMD], gsi_stub_top[i].n[GSI_ST_V80]);
	}
	gsi_flush_report();
	static uint64_t read_before, kept_before;
	const uint64_t read = os_atomic_load(&gsi_text_read, relaxed), kept = os_atomic_load(&gsi_text_kept, relaxed);
	printf("gsi-traps: code pages read through %llu, filled as they were %llu (gsi_text_once=%d)\n", read - read_before,
	    kept - kept_before, gsi_text_once);
	read_before = read;
	kept_before = kept;
	uint64_t deadline;
	clock_interval_to_deadline(gsi_trapstat, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(gsi_stat_call, deadline);
}

static void
gsi_trapstat_start(void)
{
	static bool started;

	if (os_atomic_xchg(&started, true, relaxed)) {
		return;
	}
	gsi_stat_call = thread_call_allocate_with_options(gsi_trapstat_report, NULL, THREAD_CALL_PRIORITY_LOW, 0);
	uint64_t deadline;
	clock_interval_to_deadline(gsi_trapstat, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(gsi_stat_call, deadline);
}

static void
gsi_trapstat_count(struct gsi_trapstat *s, const struct gsi_uthread *ut)
{
	s->total++;
	switch (ut->trap) {
	case GSI_T_START:
	case GSI_T_KICK:
		s->kick++;
		break;
	case GSI_T_SVC: {
		const int64_t nr = (int64_t)ut->x[16];
		if (ut->code == 0) {
			s->fast++;      /* (a SIGSYS's code is SYS_SECCOMP, 1) */
		}
		if (nr >= 0 && nr < GSI_STAT_BSD) {
			s->bsd[nr]++;
		} else if (nr < 0 && -nr < GSI_STAT_MACH) {
			s->mach[-nr]++;
		} else {
			s->other++;
		}
		break;
	}
	case GSI_T_FAULT:
		break;          /* (gsi_user_trap(): a fill or the VM's) */
	default:
		s->other++;
		break;
	}
}

/* --- a process: made, flushed, ended ------------------------------------------------------------------------ */

/*
 * The parts of the shared region (the dyld cache, a nested pmap's) a process may have filled: a bit each 64 KB
 * (the window of gsi_around's fills), set by its fault before the fault reads the tables, never cleared. A nested
 * pmap's flush skips a process whose bits there are all clear: the fill that sets one after the flush has looked
 * reads the tables after the flush's change (the two fences, gsi_nested_mark() and gsi_user_flush_now()). Without,
 * every page the pageout daemon took from the cache went to every process: on the phone (12 December) some 1500
 * a second, 1.3 ms each, several processors' worth while the home screen was paged. Boot-arg gsi_nested_all=1:
 * every process is asked, as before (and a process whose bits there was no memory for always is).
 */
static TUNABLE(bool, gsi_nested_all, "gsi_nested_all", false);
static uint64_t gsi_nested_asked, gsi_nested_skipped;   /* (gsi_trapstat, under gsi_procs_lock) */
#define GSI_NESTED_SHIFT        16
#define GSI_NESTED_BITS         (SHARED_REGION_SIZE_ARM64 >> GSI_NESTED_SHIFT)

static void
gsi_nested_mark(struct gsi_proc *p, uint64_t va, uint64_t len)
{
	uint64_t *const bits = p->nested;

	if (bits == NULL || va < SHARED_REGION_BASE_ARM64 || va + len > SHARED_REGION_BASE_ARM64 + SHARED_REGION_SIZE_ARM64 ||
	    len == 0) {
		return;
	}
	const uint64_t first = (va - SHARED_REGION_BASE_ARM64) >> GSI_NESTED_SHIFT;
	const uint64_t last = (va + len - 1 - SHARED_REGION_BASE_ARM64) >> GSI_NESTED_SHIFT;
	for (uint64_t i = first; i <= last; i++) {
		const uint64_t bit = 1ULL << (i & 63);
		if (!(os_atomic_load(&bits[i >> 6], relaxed) & bit)) {
			os_atomic_or(&bits[i >> 6], bit, relaxed);
		}
	}
	os_atomic_thread_fence(seq_cst);
}

/* (a nested pmap's flush of [va, va + len)) whether the process may have some of it */
static bool
gsi_nested_may(struct gsi_proc *p, uint64_t va, uint64_t len)
{
	const uint64_t *const bits = p->nested;

	if (bits == NULL || va < SHARED_REGION_BASE_ARM64 || va + len > SHARED_REGION_BASE_ARM64 + SHARED_REGION_SIZE_ARM64 ||
	    len == 0) {
		return true;
	}
	const uint64_t first = (va - SHARED_REGION_BASE_ARM64) >> GSI_NESTED_SHIFT;
	const uint64_t last = (va + len - 1 - SHARED_REGION_BASE_ARM64) >> GSI_NESTED_SHIFT;
	for (uint64_t i = first; i <= last; i++) {
		if (os_atomic_load(&bits[i >> 6], relaxed) & (1ULL << (i & 63))) {
			return true;
		}
	}
	return false;
}

static struct gsi_proc *
gsi_proc_create(pmap_t pmap, const char *name)
{
	struct gsi_proc *p = kalloc_type(struct gsi_proc, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	char off[24], *argv[3], *envp[1] = { NULL };

	if (gsi_shadow) {
		/* (none if the memory is not there: the test is then not made for this process) */
		p->shadow = kalloc_data(sizeof(struct gsi_shadow) * GSI_SHADOW, Z_WAITOK | Z_ZERO);
	}
	uint8_t stack[1024] __attribute__((aligned(16)));

	if (gsi_trapstat != 0) {
		p->stat = kalloc_type(struct gsi_trapstat, Z_WAITOK | Z_ZERO | Z_NOFAIL);
		gsi_trapstat_start();
	}
	if (gsi_text_once && os_atomic_load(&gsi_text, relaxed) == NULL) {
		/* (none if the memory is not there: every fill then reads its page through) */
		const uint64_t pages = gPhysSize >> GSI_TEXT_SHIFT;
		uint32_t *text = kalloc_data(pages * sizeof(uint32_t), Z_WAITOK | Z_ZERO);

		if (text != NULL) {
			gsi_text_pages = pages;
			if (!os_atomic_cmpxchg(&gsi_text, NULL, text, release)) {
				kfree_data(text, pages * sizeof(uint32_t));
			}
		}
	}
	if (!gsi_nested_all) {
		p->nested = kalloc_data(GSI_NESTED_BITS / 8, Z_WAITOK | Z_ZERO);
	}
	p->pmap = pmap;
	p->ctl = gsi_shared_alloc();
	p->refs = 1;
	/* (the time a process reads, the kernel's: GSI_UDF_COUNTER) */
	p->ctl->tb_num = darwin_timebase_24 ? darwin_tb_num : 1;
	p->ctl->tb_den = darwin_timebase_24 ? darwin_tb_den : 1;
	p->ctl->tb_freq = gPEClockFrequencyInfo.timebase_frequency_hz;
	if (gsi_spin_ticks == 0 && gsi_spin_us != 0) {
		gsi_spin_ticks = gsi_host_ticks(gsi_spin_us);
	}
	if (gsi_kspin_ticks == 0 && gsi_kspin_us != 0) {
		gsi_kspin_ticks = gsi_host_ticks(gsi_kspin_us);
	}
	p->ctl->spin = (uint32_t)gsi_spin_ticks;
	strlcpy(p->ctl->name, name, sizeof(p->ctl->name));
	lck_spin_init(&p->lock, &gsi_user_grp, LCK_ATTR_NULL);
	lck_spin_init(&p->req, &gsi_user_grp, LCK_ATTR_NULL);
	snprintf(off, sizeof(off), "%llx", gsi_shared_off(p->ctl));
	argv[0] = (char *)"darwin-stub";
	argv[1] = off;
	argv[2] = NULL;
	/* (the child runs on stack until it has called execve; the parent waits for that: CLONE_VFORK) */
	long pid = gsi_spawn((const char *)gsi_boot_info.stub_path, argv, envp, stack + sizeof(stack));
	if (pid < 0) {
		panic("gsi: cannot start the stub %s: Linux error %ld", (const char *)gsi_boot_info.stub_path, -pid);
	}
	p->tgid = (int32_t)pid;
	while (os_atomic_load(&p->ctl->ready, acquire) == 0) {
		if (!gsi_wait_change(&p->ctl->ready, 0) && !gsi_proc_alive(p)) {
			panic("gsi: the stub (process %ld) ended as it started: see the launcher's log", pid);
		}
	}
	lck_spin_lock(&gsi_procs_lock);
	enqueue_tail(&gsi_procs, &p->link);
	lck_spin_unlock(&gsi_procs_lock);
	return p;
}

static void
gsi_proc_free(thread_call_param_t p0, thread_call_param_t p1 __unused)
{
	struct gsi_proc *p = p0;

	for (unsigned i = 0; i < GSI_THREADS_MAX; i++) {
		if (p->pages[i] != NULL) {
			gsi_shared_free(p->pages[i]);
		}
	}
	gsi_shared_free(p->ctl);
	if (p->shadow != NULL) {
		kfree_data(p->shadow, sizeof(struct gsi_shadow) * GSI_SHADOW);
	}
	if (p->stat != NULL) {
		kfree_type(struct gsi_trapstat, p->stat);
	}
	if (p->nested != NULL) {
		kfree_data(p->nested, GSI_NESTED_BITS / 8);
	}
	lck_spin_destroy(&p->lock, &gsi_user_grp);
	lck_spin_destroy(&p->req, &gsi_user_grp);
	kfree_type(struct gsi_proc, p);
}

/* one reference less (p->lock held, and let go); the last frees the process's pages once it is surely gone */
static void
gsi_proc_release_locked(struct gsi_proc *p)
{
	bool last = --p->refs == 0;

	lck_spin_unlock(&p->lock);
	if (last) {
		/* (killed, it touches its pages no more once the signal is taken; a moment's grace for that) */
		thread_call_t tc = thread_call_allocate_with_options(gsi_proc_free, p, THREAD_CALL_PRIORITY_LOW,
		    THREAD_CALL_OPTIONS_ONCE);
		thread_call_enter_delayed_with_leeway(tc, NULL, mach_absolute_time() + 2 * NSEC_PER_SEC *
		    gPEClockFrequencyInfo.timebase_frequency_hz / NSEC_PER_SEC, 0, THREAD_CALL_DELAY_LEEWAY);
	}
}

/* the pmap's last reference went (pmap_destroy_internal()): the process ends */
void
gsi_user_pmap_destroy(pmap_t pmap)
{
	struct gsi_proc *p = gsi_proc_of(pmap);

	if (p == NULL) {
		return;
	}
	pmap->reserved0 = NULL;
	lck_spin_lock(&gsi_procs_lock);
	remqueue(&p->link);
	lck_spin_unlock(&gsi_procs_lock);
	lck_spin_lock(&p->lock);
	p->dead = true;
	p->pmap = PMAP_NULL;
	gsi_sys2(LNX_kill, p->tgid, LNX_SIGKILL);
	/* (a thread of it resumed meanwhile waits for a trap that will not come: woken, it sees dead, gsi_user_ended()) */
	for (unsigned i = 0; i < GSI_THREADS_MAX; i++) {
		if (p->used[i] && p->pages[i] != NULL) {
			gsi_wake(&p->pages[i]->state);
		}
	}
	gsi_proc_release_locked(p);
}

/* [va, va + len) to be taken away before the process's code runs again (p->lock held): merged with what overlaps or
 * touches it, and when there is no room, with the pending range nearest to it */
static void
gsi_proc_defer_locked(struct gsi_proc *p, vm_map_address_t va, vm_map_size_t len)
{
	uint64_t lo = va, hi = va + len;

	for (uint32_t i = 0; i < p->npending;) {
		struct gsi_op *o = &p->pending[i];

		if (o->va <= hi && lo <= o->va + o->len) {
			lo = MIN(lo, o->va);
			hi = MAX(hi, o->va + o->len);
			*o = p->pending[--p->npending];
			i = 0;
			continue;
		}
		i++;
	}
	if (p->npending == GSI_FLUSH_OPS) {
		uint32_t near = 0;
		uint64_t gap = UINT64_MAX;

		for (uint32_t i = 0; i < p->npending; i++) {
			const struct gsi_op *o = &p->pending[i];
			const uint64_t g = o->va > hi ? o->va - hi : lo - (o->va + o->len);

			if (g < gap) {
				gap = g;
				near = i;
			}
		}
		lo = MIN(lo, p->pending[near].va);
		hi = MAX(hi, p->pending[near].va + p->pending[near].len);
		p->pending[near] = p->pending[--p->npending];
	}
	p->pending[p->npending++] = (struct gsi_op){ .kind = GSI_OP_UNMAP, .va = lo, .len = hi - lo };
}

/*
 * The flushes that waited for the process's code to run again, done now: p->lock held, given up while the stub does
 * them (flushing), held again on return. Its threads trap meanwhile without waiting; none of them runs its code until
 * they are done, and those that came meanwhile are done too, gsi_proc_catch_up_locked().
 */
static void
gsi_proc_pending_locked(struct gsi_proc *p)
{
	struct gsi_uproc *ctl = p->ctl;
	const bool all = p->stale;

	lck_spin_lock(&p->req);
	if (all) {
		/* (flushed while nothing ran there: all of it, now) */
		os_atomic_inc(&ctl->flush_begin, seq_cst);
		gsi_shadow_flush_locked(p, 0, GSI_USER_END);
		ctl->nops = 1;
		ctl->ops[0] = (struct gsi_op){ .kind = GSI_OP_UNMAP, .va = 0, .len = GSI_USER_END };
		p->stale = false;
	} else {
		/* (flush_begin went up when each was put off: a fill read from the tables before then is undone) */
		ctl->nops = p->npending;
		memcpy(ctl->ops, p->pending, sizeof(p->pending[0]) * p->npending);
	}
	p->npending = 0;
	p->flushing = true;
	lck_spin_unlock(&p->lock);
	(void)gsi_proc_request(p, GSI_R_FLUSH);
	lck_spin_unlock(&p->req);
	if (all) {
		os_atomic_inc(&p->flush_end, release);
	}
	lck_spin_lock(&p->lock);
	p->flushing = false;
}

/* before a thread of the process runs its code: every flush put off done, and none under way (p->lock held) */
static void
gsi_proc_catch_up_locked(struct gsi_proc *p)
{
	while (p->stale || p->npending != 0 || p->flushing) {
		if (p->flushing) {
			/* (another thread's: its request holds req until the stub is done) */
			lck_spin_unlock(&p->lock);
			lck_spin_lock(&p->req);
			lck_spin_unlock(&p->req);
			lck_spin_lock(&p->lock);
			continue;
		}
		gsi_proc_pending_locked(p);
	}
}

/* the process's mappings of [va, va + len) taken away before this returns */
static void
gsi_proc_flush(struct gsi_proc *p, vm_map_address_t va, vm_map_size_t len)
{
	struct gsi_uproc *ctl = p->ctl;

	lck_spin_lock(&p->lock);
	if (p->dead) {
		lck_spin_unlock(&p->lock);
		return;
	}
	os_atomic_inc(&ctl->flush_begin, seq_cst);
	gsi_shadow_flush_locked(p, va, len);
	if (p->nthreads == 0) {
		/* (nothing runs there: all of it goes before the next thread does) */
		p->stale = true;
		lck_spin_unlock(&p->lock);
	} else if (p->running == 0) {
		/* (nothing of it runs now: before the next of its threads does, gsi_proc_pending_locked()) */
		gsi_proc_defer_locked(p, va, len);
		lck_spin_unlock(&p->lock);
	} else {
		/*
		 * (its threads come and go as the stub does it: one that resumes meanwhile may use the old mappings until
		 * the stub is done, as those that run already may -- what an invalidation of a TLB allows until it is
		 * complete --, and one that faults fills nothing until then, flush_end)
		 */
		lck_spin_lock(&p->req);
		lck_spin_unlock(&p->lock);
		ctl->nops = 1;
		ctl->ops[0] = (struct gsi_op){ .kind = GSI_OP_UNMAP, .va = va, .len = len };
		(void)gsi_proc_request(p, GSI_R_FLUSH);
		lck_spin_unlock(&p->req);
	}
	os_atomic_inc(&p->flush_end, release);
}

/*
 * The TLB's invalidation of [va, va + len) in pmap (pmap.c's flush_mmu_tlb_region_asid_async() and kin): in its
 * process; a nested pmap's (the shared region's, the commpage's) is in every process that may nest it.
 */
static TUNABLE(bool, gsi_fullflush, "gsi_fullflush", false);

/* (gsi_trapstat) where the invalidations come from: the kernel's frames that asked, how many, and their time */
#define GSI_FLUSH_SITES         24
static struct {
	uintptr_t               key, bt[5];
	uint32_t                n, nested;
	uint64_t                ticks;
} gsi_flush_sites[GSI_FLUSH_SITES];
static uint32_t gsi_flush_lost;

static void
gsi_flush_note(const uintptr_t bt[5], bool nested, uint64_t ticks)
{
	const uintptr_t key = bt[1] ^ (bt[2] << 1) ^ (bt[3] << 2) ^ (bt[4] << 3);

	for (unsigned i = 0; i < GSI_FLUSH_SITES; i++) {
		uintptr_t had = os_atomic_load(&gsi_flush_sites[i].key, relaxed);

		if (had == 0 && os_atomic_cmpxchg(&gsi_flush_sites[i].key, 0, key, relaxed)) {
			memcpy(gsi_flush_sites[i].bt, bt, sizeof(gsi_flush_sites[i].bt));
			had = key;
		}
		if (had == key) {
			os_atomic_inc(&gsi_flush_sites[i].n, relaxed);
			os_atomic_add(&gsi_flush_sites[i].nested, nested ? 1 : 0, relaxed);
			os_atomic_add(&gsi_flush_sites[i].ticks, ticks, relaxed);
			return;
		}
	}
	os_atomic_inc(&gsi_flush_lost, relaxed);
}

static void gsi_user_flush_now(pmap_t pmap, vm_map_address_t va, vm_map_size_t len);

extern unsigned int vm_page_free_count, vm_page_free_target, vm_page_active_count, vm_page_inactive_count;
extern unsigned int vm_page_wire_count, vm_page_speculative_count;
extern uint32_t c_segment_pages_compressed, memorystatus_available_pages;

static void
gsi_flush_report(void)
{
	uint64_t total = 0;
	uint32_t count = 0;

	printf("gsi-traps: memory: free %u (target %u), active %u, inactive %u, speculative %u, wired %u, compressed %u, "
	    "available %u (pages of %llu)\n", vm_page_free_count, vm_page_free_target, vm_page_active_count,
	    vm_page_inactive_count, vm_page_speculative_count, vm_page_wire_count, c_segment_pages_compressed,
	    memorystatus_available_pages, (unsigned long long)PAGE_SIZE);

	/* (taken as they are and begun anew: a count that comes in between is lost, it is a report) */
	static __typeof__(gsi_flush_sites) sites;
	memcpy(&sites, &gsi_flush_sites, sizeof(sites));
	bzero(&gsi_flush_sites, sizeof(gsi_flush_sites));
	const uint32_t lost = os_atomic_xchg(&gsi_flush_lost, 0, relaxed);
	for (unsigned k = 0; k < 10; k++) {
		int best = -1;
		for (unsigned i = 0; i < GSI_FLUSH_SITES; i++) {
			if (sites[i].n != 0 && (best < 0 || sites[i].ticks > sites[best].ticks)) {
				best = (int)i;
			}
		}
		if (best < 0) {
			break;
		}
		uint64_t ns;
		absolutetime_to_nanoseconds(sites[best].ticks, &ns);
		total += ns;
		count += sites[best].n;
		printf("gsi-traps: flushes %u (%u nested) in %llu us from %lx %lx %lx %lx %lx\n", sites[best].n,
		    sites[best].nested, ns / 1000, VM_KERNEL_UNSLIDE(sites[best].bt[0]), VM_KERNEL_UNSLIDE(sites[best].bt[1]),
		    VM_KERNEL_UNSLIDE(sites[best].bt[2]), VM_KERNEL_UNSLIDE(sites[best].bt[3]), VM_KERNEL_UNSLIDE(sites[best].bt[4]));
		sites[best].n = 0;
	}
	printf("gsi-traps: the flushes above: %u, %llu us; sites not kept %u; nested: processes asked %llu, skipped %llu\n",
	    count, total / 1000, lost, gsi_nested_asked, gsi_nested_skipped);
	gsi_nested_asked = gsi_nested_skipped = 0;
	const uint64_t awake = os_atomic_xchg(&gsi_kwait_awake, 0, relaxed), slept = os_atomic_xchg(&gsi_kwait_slept, 0, relaxed);
	const uint64_t ticks = os_atomic_xchg(&gsi_kwait_ticks, 0, relaxed);
	const uint64_t told = os_atomic_xchg(&gsi_off_told, 0, relaxed), told_soon = os_atomic_xchg(&gsi_off_told_soon, 0, relaxed);
	const uint64_t kept = os_atomic_xchg(&gsi_off_kept, 0, relaxed), kept_soon = os_atomic_xchg(&gsi_off_kept_soon, 0, relaxed);
	printf("gsi-traps: the kernel's waits for a trap: %llu caught awake, %llu slept for (gsi_kspin_adapt=%d), awake %llu us "
	    "in all\n", awake, slept, gsi_kspin_adapt, ticks * 1000 / gsi_host_ticks(1000));
	printf("gsi-traps: off their processor in a trap: %llu stubs told to sleep (%llu answered within gsi_spin), %llu left "
	    "awake (%llu within gsi_spin)\n", told, told_soon, kept, kept_soon);
}

void
gsi_user_flush(pmap_t pmap, vm_map_address_t va, vm_map_size_t len)
{
	if (gsi_trapstat == 0 || pmap == kernel_pmap || va >= GSI_USER_END || len == 0) {
		gsi_user_flush_now(pmap, va, len);
		return;
	}
	struct backtrace_control ctl = BTCTL_INIT;
	uintptr_t bt[8] = { 0 };
	const uint64_t began = mach_absolute_time();

	gsi_user_flush_now(pmap, va, len);
	(void)backtrace(bt, 8, &ctl, NULL);
	gsi_flush_note(bt + 1, pmap->type == PMAP_TYPE_NESTED || pmap->type == PMAP_TYPE_COMMPAGE, mach_absolute_time() - began);
}

static void
gsi_user_flush_now(pmap_t pmap, vm_map_address_t va, vm_map_size_t len)
{
	if (pmap == kernel_pmap || va >= GSI_USER_END || len == 0) {
		return;
	}
	len = MIN(len, GSI_USER_END - va);
	if (gsi_fullflush) {
		/* (boot-arg gsi_fullflush=1, a test: every invalidation takes all of the process's mappings) */
		va = 0;
		len = GSI_USER_END;
	}
	if (pmap->type == PMAP_TYPE_NESTED || pmap->type == PMAP_TYPE_COMMPAGE) {
		struct gsi_proc *p;

		/* (the list's lock is a spin lock too: the requests are taken under it, one process at a time) */
		lck_spin_lock(&gsi_procs_lock);
		/* (the tables' change before the bits are read: gsi_nested_mark()) */
		os_atomic_thread_fence(seq_cst);
		qe_foreach_element(p, &gsi_procs, link) {
			if (!gsi_nested_may(p, va, len)) {
				gsi_nested_skipped++;
				continue;
			}
			gsi_nested_asked++;
			gsi_proc_flush(p, va, len);
		}
		lck_spin_unlock(&gsi_procs_lock);
		return;
	}
	struct gsi_proc *p = gsi_proc_of(pmap);
	if (p != NULL) {
		gsi_proc_flush(p, va, len);
	}
}

/* the Linux process of a map's (for logs: which stub a task's is), 0 if none yet */
int32_t gsi_user_tgid(pmap_t pmap);
int32_t
gsi_user_tgid(pmap_t pmap)
{
	struct gsi_proc *p = pmap != PMAP_NULL ? gsi_proc_of(pmap) : NULL;

	return p != NULL ? p->tgid : 0;
}

/* --- a thread: attached to its map's process, or no longer --------------------------------------------------- */

static void
gsi_user_detach(thread_t thread)
{
	struct gsi_kthread *kt = thread->machine.gsi_user;

	if (kt == NULL) {
		return;
	}
	thread->machine.gsi_user = NULL;
	struct gsi_proc *p = kt->proc;
	lck_spin_lock(&p->lock);
	os_atomic_store(&kt->ut->state, GSI_U_EXIT, release);
	gsi_wake(&kt->ut->state);
	p->used[kt->slot] = 0;
	p->nthreads--;
	gsi_proc_release_locked(p);
	kfree_type(struct gsi_kthread, kt);
}

void
gsi_user_thread_destroy(thread_t thread)
{
	gsi_user_detach(thread);
}

/* the thread's Linux thread in the process of its map, made if it has none; with interrupts enabled */
static struct gsi_kthread *
gsi_user_attach(thread_t thread, pmap_t pmap)
{
	struct gsi_kthread *kt = thread->machine.gsi_user;

	if (kt != NULL && kt->proc->pmap == pmap) {
		return kt;
	}
	gsi_user_detach(thread);

	struct gsi_proc *p = gsi_proc_of(pmap);
	if (p == NULL) {
		void *bsd = get_bsdtask_info(get_threadtask(thread));
		struct gsi_proc *made = gsi_proc_create(pmap, bsd != NULL ? proc_name_address(bsd) : "");
		/* (a thread of the same map may have made one meanwhile: the pmap's lock decides) */
		p = pmap_gsi_set_proc(pmap, made);
		if (p == made) {
			made = NULL;
		}
		if (made != NULL) {
			/* (the list's lock before the process's, never under it: gsi_user_flush() takes them in that order) */
			lck_spin_lock(&gsi_procs_lock);
			remqueue(&made->link);
			lck_spin_unlock(&gsi_procs_lock);
			lck_spin_lock(&made->lock);
			made->pmap = PMAP_NULL;
			made->dead = true;
			gsi_sys2(LNX_kill, made->tgid, LNX_SIGKILL);
			gsi_proc_release_locked(made);
		}
	}

	/* a slot, and its page (kept for the next thread of the slot, until the process ends) */
	struct gsi_uthread *fresh = NULL;
	uint32_t slot;
	lck_spin_lock(&p->lock);
	for (;;) {
		for (slot = 0; slot < GSI_THREADS_MAX && p->used[slot]; slot++) {
		}
		if (slot == GSI_THREADS_MAX) {
			panic("gsi: process %d has %u threads", p->tgid, GSI_THREADS_MAX);
		}
		if (p->pages[slot] != NULL || fresh != NULL) {
			break;
		}
		lck_spin_unlock(&p->lock);
		fresh = gsi_shared_alloc();
		lck_spin_lock(&p->lock);
	}
	if (p->pages[slot] == NULL) {
		p->pages[slot] = fresh;
		fresh = NULL;
	}
	p->used[slot] = 1;
	p->refs++;
	lck_spin_unlock(&p->lock);
	if (fresh != NULL) {
		gsi_shared_free(fresh);
	}

	struct gsi_uthread *ut = p->pages[slot];
	/* (the slot's last Linux thread may be still on its way out: Linux clears the tid when it is gone) */
	for (int32_t tid; (tid = os_atomic_load(&ut->tid, acquire)) != 0;) {
		(void)gsi_wait_change((volatile uint32_t *)&ut->tid, (uint32_t)tid);
	}
	bzero(ut, sizeof(*ut));

	lck_spin_lock(&p->lock);
	gsi_proc_catch_up_locked(p);
	p->nthreads++;
	/* (from here a flush is put off for the thread's first resume, gsi_user_run(): the lock is not needed for the start) */
	lck_spin_lock(&p->req);
	lck_spin_unlock(&p->lock);
	p->ctl->slot = slot;
	p->ctl->page_off = gsi_shared_off(ut);
	bool asked = gsi_proc_request(p, GSI_R_THREAD);
	int64_t tid = p->ctl->result;
	lck_spin_unlock(&p->req);
	if ((!asked || tid <= 0) && !*(volatile bool *)&p->dead) {
		panic("gsi: process %d could not start a thread: %lld", p->tgid, tid);
	}
	/* its first trap: it waits for its registers */
	while (os_atomic_load(&ut->state, acquire) != GSI_U_TRAP) {
		if (*(volatile bool *)&p->dead) {
			/* (ended under it: gsi_user_run() sees it, and the thread its ASTs) */
			break;
		}
		if (!gsi_wait_state(ut, os_atomic_load(&ut->state, relaxed), gsi_kspin_ticks, NULL) && !gsi_proc_alive(p) &&
		    !*(volatile bool *)&p->dead) {
			panic("gsi: process %d ended as its thread started", p->tgid);
		}
	}

	kt = kalloc_type(struct gsi_kthread, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	kt->proc = p;
	kt->ut = ut;
	kt->slot = slot;
	kt->kspin = gsi_kspin_ticks;
	kt->tell = true;
	thread->machine.gsi_user = kt;
	return kt;
}

/* --- the registers ------------------------------------------------------------------------------------------- */

#define GSI_NZCV        0xF0000000ULL

static void
gsi_state_from_ut(thread_t thread, const struct gsi_uthread *ut)
{
	arm_saved_state64_t *ss = saved_state64(thread->machine.upcb);
	arm_neon_saved_state64_t *ns = neon_state64(thread->machine.uNeon);

	for (int i = 0; i < 29; i++) {
		ss->x[i] = ut->x[i];
	}
	ss->fp = ut->x[29];
	ss->lr = ut->x[30];
	ss->sp = ut->sp;
	ss->pc = ut->pc;
	ss->cpsr = (uint32_t)(ut->pstate & GSI_NZCV) | PSR64_USER64_DEFAULT;
	for (int i = 0; i < 32; i++) {
		ns->v.q[i] = ut->v[i];
	}
	ns->fpsr = ut->fpsr;
	ns->fpcr = ut->fpcr;
}

static void
gsi_state_to_ut(thread_t thread, struct gsi_uthread *ut)
{
	const arm_saved_state64_t *ss = saved_state64(thread->machine.upcb);
	const arm_neon_saved_state64_t *ns = neon_state64(thread->machine.uNeon);

	for (int i = 0; i < 29; i++) {
		ut->x[i] = ss->x[i];
	}
	/* (the platform register, which Darwin's code leaves alone: the thread's own data, TPIDRRO_EL0's on a phone -- the
	 * process's reads of that register, which Linux does not let it have, are reads of this one, gsi_user_patch_text()) */
	ut->x[18] = thread->machine.cthread_self;
	ut->x[29] = ss->fp;
	ut->x[30] = ss->lr;
	ut->sp = ss->sp;
	ut->pc = ss->pc;
	ut->pstate = ss->cpsr & GSI_NZCV;       /* (the stub keeps Linux's other bits of its frame) */
	for (int i = 0; i < 32; i++) {
		ut->v[i] = ns->v.q[i];
	}
	ut->fpsr = ns->fpsr;
	ut->fpcr = ns->fpcr;
	/* TPIDR_EL0: the processor's number and cluster, as XNU has it for the user (cswitch.s) */
	ut->tpidr = getCpuDatap()->cpu_tpidr_el0;
}

/* --- the TLB's fill ------------------------------------------------------------------------------------------- */

#define GSI_MRS_TPIDRRO         0xD53BD060u     /* mrs Xt, TPIDRRO_EL0 (| t) */
#define GSI_MOV_FROM_X18        0xAA1203E0u     /* orr Xt, xzr, x18: mov Xt, x18 (| t) */
#define GSI_MRS_CNTFRQ          0xD53BE000u     /* mrs Xt, CNTFRQ_EL0 */
#define GSI_MRS_CNTPCT          0xD53BE020u     /* mrs Xt, CNTPCT_EL0 */
#define GSI_MRS_CNTVCT          0xD53BE040u     /* mrs Xt, CNTVCT_EL0 */
#define GSI_MRS_CNTPCTSS        0xD53BE0A0u     /* mrs Xt, CNTPCTSS_EL0 */
#define GSI_MRS_CNTVCTSS        0xD53BE0C0u     /* mrs Xt, CNTVCTSS_EL0 */

/* code written through the kernel's mapping, where the processors fetch it from: the data cache to the point of
 * unification, the instruction cache's lines dropped (gsi_lse.c's trampolines too) */
void
gsi_sync_code(void *start_, size_t len)
{
	uint64_t ctr;
	__asm__ volatile ("mrs %0, CTR_EL0" : "=r"(ctr));
	const uint64_t dline = 4ULL << ((ctr >> 16) & 0xf), iline = 4ULL << (ctr & 0xf);
	const uint64_t start = (uint64_t)start_, end = start + len;
	for (uint64_t a = start & ~(dline - 1); a < end; a += dline) {
		__asm__ volatile ("dc cvau, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile ("dsb ish" ::: "memory");
	for (uint64_t a = start & ~(iline - 1); a < end; a += iline) {
		__asm__ volatile ("ic ivau, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile ("dsb ish\n\tisb" ::: "memory");
}

/*
 * A page about to be executable in a process: its reads of TPIDRRO_EL0 -- the thread's own data on a phone, a register
 * Linux keeps for itself -- made reads of x18, where the kernel puts that (gsi_state_to_ut()). In place, in the memory:
 * the same page in every process, and the same result however often it is done; the page's next reading from its
 * file (after it was let go) is done again at its next fill. Then the instruction cache, which may hold the line.
 */
static void
gsi_user_patch_text(pmap_paddr_t pa, uint64_t size)
{
	uint32_t *const w = (uint32_t *)phystokv(pa);
	const size_t n = size / sizeof(uint32_t);
	bool changed = false;

	for (size_t i = 0; i < n; i++) {
		const uint32_t insn = w[i];
		const uint32_t op = insn & ~0x1fu, t = insn & 0x1fu;
		if (op == GSI_MRS_TPIDRRO && t != 18) {
			w[i] = GSI_MOV_FROM_X18 | t;
			changed = true;
		} else if (darwin_timebase_24 && (op == GSI_MRS_CNTVCT || op == GSI_MRS_CNTVCTSS || op == GSI_MRS_CNTPCT ||
		    op == GSI_MRS_CNTPCTSS || op == GSI_MRS_CNTFRQ)) {
			/* (the timer's reads: the stub's, GSI_UDF_COUNTER) */
			const uint32_t kind = op == GSI_MRS_CNTFRQ ? GSI_COUNTER_FRQ :
			    (op == GSI_MRS_CNTPCT || op == GSI_MRS_CNTPCTSS) ? GSI_COUNTER_PCT : GSI_COUNTER_VCT;
			w[i] = GSI_UDF_COUNTER | (kind << 5) | t;
			changed = true;
		}
	}
	if (changed) {
		gsi_sync_code(w, size);
	}
}

/* (gsi_fill_op()) a page about to be run at va in pmap, read through unless it was as it is now */
static void
gsi_user_text(pmap_t pmap, uint64_t va, pmap_paddr_t pa, uint64_t size)
{
	uint32_t *const w = gsi_text_once ? gsi_text_words(pa, size) : NULL;
	const uint64_t n = size >> GSI_TEXT_SHIFT;
	uint32_t seen[GSI_TEXT_MOST] = { 0 };
	bool all = w != NULL;

	for (uint64_t i = 0; w != NULL && i < n; i++) {
		seen[i] = os_atomic_load(&w[i], acquire);
		all = all && (seen[i] & 1);
	}
	if (all) {
		os_atomic_inc(&gsi_text_kept, relaxed);
		return;
	}
	gsi_user_patch_text(pa, size);
	os_atomic_inc(&gsi_text_read, relaxed);
	/* (the shared cache's atomics a processor lacks: branches to trampolines; not yet, for want of a page for them,
	 * and the page is read through again at its next fill) */
	if (!gsi_lse_patch(pmap, va, pa, size) || w == NULL || pmap == PMAP_NULL) {
		return;
	}
	uint64_t desc = 0;
	const pmap_paddr_t now = pmap_gsi_walk(pmap, va, &desc);
	for (uint64_t i = 0; now != 0 && (now & ~(size - 1)) == pa && i < n; i++) {
		(void)os_atomic_cmpxchg(&w[i], seen[i], seen[i] | 1, release);
	}
}

static bool
gsi_desc_allows(uint64_t desc, bool write, bool exec)
{
	const uint64_t ap = desc & ARM_PTE_APMASK;

	if (!(desc & ARM_PTE_AF)) {
		return false;
	}
	/*
	 * (a fetch as the processor allows it: by UXN alone, whatever AP says of reads -- pmap's execute-only page is
	 * AP_RONA without UXN, as JavaScriptCore's thunk that writes its JIT code is made: vm_protect(VM_PROT_EXECUTE).
	 * Refused here, it was a fault the VM found answered, again and again, and a process with JIT spun forever)
	 */
	if (exec) {
		return !(desc & ARM_PTE_NX);
	}
	return ap == ARM_PTE_AP(AP_RWRW) || (!write && ap == ARM_PTE_AP(AP_RORO));
}

/*
 * the host's mapping of the page at va, which pmap's tables map at pa with desc (allowed: gsi_desc_allows()). Always
 * readable: an execute-only page too, which the stub reads the instruction of when it traps (stub_peek32(), which
 * would otherwise run it again and again), and which Linux before 4.9 and from 5.13 on (without EPAN) cannot map
 * so anyway; a read of one is not refused here as on a phone.
 */
static struct gsi_op
gsi_fill_op(pmap_t pmap, uint64_t va, pmap_paddr_t pa, uint64_t desc, uint64_t size)
{
	uint32_t prot = GSI_PROT_READ;

	if ((desc & ARM_PTE_APMASK) == ARM_PTE_AP(AP_RWRW)) {
		prot |= GSI_PROT_WRITE;
	}
	/* (the GPU's region: its own file, never code) */
	const bool gpu = gsi_boot_info.gpu_size != 0 && pa >= gsi_boot_info.gpu_phys &&
	    pa - gsi_boot_info.gpu_phys < gsi_boot_info.gpu_size;
	/* (the display's memory: its own file too, never code) */
	const bool scan = gsi_boot_info.scanout_size != 0 && pa >= gsi_boot_info.scanout_phys &&
	    pa - gsi_boot_info.scanout_phys < gsi_boot_info.scanout_size;
	if (!(desc & ARM_PTE_NX) && !gpu && !scan) {
		prot |= GSI_PROT_EXEC;
		gsi_user_text(pmap, va, pa & ~(size - 1), size);
	}
	return (struct gsi_op){
		       .kind = GSI_OP_MAP, .prot = prot, .va = va, .len = size,
		       .off = gpu ? GSI_OFF_GPU | ((pa & ~(size - 1)) - gsi_boot_info.gpu_phys) :
		       scan ? GSI_OFF_SCANOUT | ((pa & ~(size - 1)) - gsi_boot_info.scanout_phys) : (pa & ~(size - 1)) - gPhysBase,
	};
}

/*
 * The fault's neighbours, filled with it (boot-arg gsi_around: the window, in pages, aligned, that the faulting
 * page is in): the pages of the window the tables already map for a read, with their access flag -- a page
 * without one is the VM's to see touched (an access flag fault), and one the tables do not map is a fault of
 * its own -- each as the fault's fill would be, and run together where they follow each other in the memory
 * too. A fault costs the process a signal and the kernel a hand-over each way, a fill one mmap(); the code and
 * the data a process touches tend to come in runs of pages. gsi_around=1: the fault's page alone.
 */
static TUNABLE(uint32_t, gsi_around, "gsi_around", 16);

static void
gsi_fill_around(struct gsi_uthread *ut, pmap_t pmap, uint64_t far, uint64_t size)
{
	const uint64_t window = size * gsi_around;
	const uint64_t at = far & ~(size - 1), base = far & ~(window - 1);
	const struct gsi_op fault = ut->fills[0];
	uint32_t n = 0;

	for (uint64_t va = base; va < base + window && va < GSI_USER_END && n < GSI_FILL_OPS; va += size) {
		struct gsi_op op;

		if (va == at) {
			op = fault;
		} else {
			uint64_t desc = 0;
			const pmap_paddr_t pa = pmap_gsi_walk(pmap, va, &desc);
			if (pa == 0 || !gsi_desc_allows(desc, false, false)) {
				continue;
			}
			op = gsi_fill_op(pmap, va, pa, desc, size);
		}
		struct gsi_op *last = n != 0 ? &ut->fills[n - 1] : NULL;
		if (last != NULL && last->va + last->len == op.va && last->off + last->len == op.off && last->prot == op.prot) {
			last->len += op.len;
		} else {
			ut->fills[n++] = op;
		}
	}
	/* (the window's pages after the last place are left: the fault's own fill is always among those made) */
	for (uint32_t i = 0; i < n; i++) {
		if (at >= ut->fills[i].va && at < ut->fills[i].va + ut->fills[i].len) {
			ut->nfills = n;
			return;
		}
	}
	ut->fills[0] = fault;
	ut->nfills = 1;
}

/* the FSC the processor would report for the access in pmap's tables (as gsi_kernel_fsc() for the kernel's) */
static uint32_t
gsi_user_fsc(uint64_t pa, uint64_t desc)
{
	if (pa == 0) {
		return FSC_TRANSLATION_FAULT_L3;
	}
	if (!(desc & ARM_PTE_AF)) {
		return FSC_ACCESS_FLAG_FAULT_L3;
	}
	return FSC_PERMISSION_FAULT_L3;
}

/*
 * A fault of the process: a miss of its TLB if the tables allow the access (then the fill to make, and true),
 * else what the processor would report (*esrp).
 */
static bool
gsi_user_fault(struct gsi_kthread *kt, pmap_t pmap, uint64_t *esrp)
{
	struct gsi_uthread *ut = kt->ut;
	const uint64_t far = ut->addr;
	const uint64_t host_ec = ut->esr >> ESR_EC_SHIFT;
	bool exec = ut->esr != 0 ? (host_ec == 0x20 || host_ec == 0x21) : far == ut->pc;
	/* (a cache maintenance instruction, dc cvau or ic ivau as dyld runs on code it has fixed up: the processor
	 * reports WnR with CM, but EL0 may clean what it may read; sleh_synchronous() reads CM the same way) */
	const bool cm = ut->esr != 0 && !exec && (ut->esr & ISS_DA_CM) != 0;
	bool write;
	uint64_t desc = 0;

	if (far >= GSI_USER_END) {
		pmap = PMAP_NULL;               /* (not the process's range: the stub's, or nothing) */
	}
	const uint64_t begun = os_atomic_load(&kt->proc->ctl->flush_begin, acquire);
	const bool quiet = begun == os_atomic_load(&kt->proc->flush_end, acquire);
	if (pmap != PMAP_NULL) {
		/* (after the flushes begun are read, before the tables are: the window gsi_fill_around() may fill) */
		const uint64_t window = pmap_gsi_page_size(pmap) * MAX(gsi_around, 1u);
		gsi_nested_mark(kt->proc, far & ~(window - 1), window);
	}
	const pmap_paddr_t pa = pmap != PMAP_NULL ? pmap_gsi_walk(pmap, far, &desc) : 0;

	if (ut->esr != 0 && !exec) {
		write = (ut->esr & ISS_DA_WNR) != 0 && !cm;
	} else {
		/* (no syndrome: a page mapped and still refused was written, or run; one not mapped, read) */
		write = !exec && ut->code == 2 /* SEGV_ACCERR */;
	}
	/* (a page of the trampolines in the shared region's holes, which the tables do not map: gsi_lse.c's) */
	if (pa == 0 && pmap != PMAP_NULL && gsi_lse_fill(pmap, far, write, pmap_gsi_page_size(pmap), &ut->fills[0])) {
		ut->nfills = quiet ? 1 : 0;
		ut->fill_seq = begun;
		return true;
	}
	if (pa != 0 && gsi_desc_allows(desc, write, exec)) {
		if (!quiet) {
			/* (a flush is under way: the access again once it is done, and the tables then) */
			ut->nfills = 0;
			return true;
		}
		const uint64_t size = pmap_gsi_page_size(pmap);

		ut->fills[0] = gsi_fill_op(pmap, far & ~(size - 1), pa, desc, size);
		ut->nfills = 1;
		if (gsi_around > 1 && kt->proc->shadow == NULL) {
			gsi_fill_around(ut, pmap, far, size);
		}
		if (kt->proc->shadow != NULL) {
			struct gsi_proc *p = kt->proc;
			const uint64_t pva = far & ~(size - 1), ppa = pa & ~(size - 1);
			uint64_t left = 0;

			lck_spin_lock(&p->lock);
			/* (recorded only if no flush began since the tables were read: one that did would undo the fill) */
			if (os_atomic_load(&p->ctl->flush_begin, relaxed) == begun) {
				struct gsi_shadow *e = &p->shadow[(pva >> GSI_SHADOW_SHIFT) % GSI_SHADOW];

				if (e->va == pva && e->pa != ppa) {
					left = e->pa;
				}
				e->va = pva;
				e->pa = ppa;
				e->since = 0;
				e->pte = 0;
				bzero(e->bt, sizeof(e->bt));
			}
			lck_spin_unlock(&p->lock);
			uint32_t n;
			if (left != 0 && (n = os_atomic_inc_orig(&gsi_shadow_reports, relaxed)) < 40) {
				gsi_shadow_log[n].tgid = p->tgid;
				gsi_shadow_log[n].va = pva;
				gsi_shadow_log[n].pa = ppa;
				gsi_shadow_log[n].left = left;
				gsi_shadow_log[n].pc = ut->pc;
				gsi_shadow_log[n].desc = desc;
				gsi_shadow_log[n].esr = ut->esr;
				gsi_shadow_log[n].code = ut->code;
				os_atomic_store(&gsi_shadow_log[n].ready, true, release);
			}
		}
		ut->fill_seq = begun;
		return true;
	}
	if (ut->signo == 7 /* SIGBUS */ && ut->code == 1 /* BUS_ADRALN */) {
		*esrp = ((uint64_t)ESR_EC_DABORT_EL0 << ESR_EC_SHIFT) | ESR_IL | FSC_ALIGNMENT_FAULT | (write ? ISS_DA_WNR : 0);
		return false;
	}
	*esrp = ((uint64_t)(exec ? ESR_EC_IABORT_EL0 : ESR_EC_DABORT_EL0) << ESR_EC_SHIFT) | ESR_IL |
	    gsi_user_fsc(pa, desc) | (write ? ISS_DA_WNR : 0) | (cm ? ISS_DA_CM | ISS_DA_WNR : 0);
	return false;
}

/* --- going back, and coming back ----------------------------------------------------------------------------- */

/*
 * The ASTs, as locore.s's return_to_user takes them, and the thread attached to its map's process (which an AST,
 * exec in the first, may have changed). Returns with interrupts disabled.
 */
static struct gsi_kthread *
gsi_user_ready(thread_t thread, bool check_pfz)
{
	for (;;) {
		struct gsi_kthread *kt = thread->machine.gsi_user;

		/* (its process ended under it, gsi_user_ended(): its map may be gone too, so its ASTs -- its end -- first) */
		if (kt != NULL && *(volatile bool *)&kt->proc->dead) {
			(void)ml_set_interrupts_enabled(FALSE);
			ast_propagate(thread);
			if (getCpuDatap()->cpu_pending_ast != AST_NONE) {
				check_pfz = false;
				ast_taken_user();
				continue;
			}
			/* (its stub went by itself, gsi_user_lost(): the process with it, unless an exec left it already) */
			if (*(volatile bool *)&kt->proc->lost && kt->proc->pmap == vm_map_pmap(thread->map) && !kt->killed) {
				void *bsd = get_bsdtask_info(get_threadtask(thread));

				kt->killed = true;
				(void)ml_set_interrupts_enabled(TRUE);
				if (bsd != NULL) {
					psignal(bsd, GSI_DARWIN_SIGKILL);
				}
				(void)ml_set_interrupts_enabled(FALSE);
				continue;
			}
			/*
			 * (killed, and its end not here yet: nothing of the process's can run without its stub, and a turn would
			 * only come back at once -- 800 of them a kill, each said. The end aborts this wait; the timeout is in
			 * case it is not this thread's to take.)
			 */
			if (*(volatile bool *)&kt->proc->lost && kt->killed && kt->proc->pmap == vm_map_pmap(thread->map)) {
				(void)ml_set_interrupts_enabled(TRUE);
				assert_wait_timeout((event_t)kt, THREAD_ABORTSAFE, 10, NSEC_PER_MSEC);
				(void)thread_block(THREAD_CONTINUE_NULL);
				(void)ml_set_interrupts_enabled(FALSE);
				continue;
			}
			static uint32_t goes_on_said;
			if (os_atomic_inc_orig(&goes_on_said, relaxed) < 20) {
				(void)ml_set_interrupts_enabled(TRUE);
				printf("gsi: a thread of process %d (%s), which was ended under it, goes on\n", kt->proc->tgid,
				    kt->proc->ctl->name);
				(void)ml_set_interrupts_enabled(FALSE);
			}
		}
		pmap_t pmap = vm_map_pmap(thread->map);

		if (kt == NULL || kt->proc->pmap != pmap) {
			(void)ml_set_interrupts_enabled(TRUE);
			kt = gsi_user_attach(thread, pmap);
		}
		(void)ml_set_interrupts_enabled(FALSE);
		thread->iotier_override = THROTTLE_LEVEL_NONE;
		if (getCpuDatap()->cpu_pending_ast != AST_NONE) {
			if (check_pfz && commpage_is_in_pfz64(get_saved_state_pc(thread->machine.upcb))) {
				/* (in the preemption-free zone: x15 asks it to come back for them when it leaves) */
				saved_state64(thread->machine.upcb)->x[15] = 1;
				check_pfz = false;
			} else {
				check_pfz = false;
				ast_taken_user();
				continue;
			}
		}
		if (thread->machine.gsi_user != kt || vm_map_pmap(thread->map) != kt->proc->pmap) {
			continue;
		}
		return kt;
	}
}

/*
 * Is the thread's Linux thread there? Linux clears the tid (CLONE_CHILD_CLEARTID) when a thread of a process ends --
 * not when the process's last one does: then only tgkill() tells. (tgkill() of tid 0 is EINVAL, not ESRCH: a wait
 * that asked only it went on for ever for the thread of a process killed under it.)
 */
static bool
gsi_user_half_alive(struct gsi_kthread *kt)
{
	const int32_t tid = os_atomic_load(&kt->ut->tid, acquire);

	return tid != 0 && gsi_sys3(LNX_tgkill, kt->proc->tgid, tid, 0) != -LNX_ESRCH;
}

/* why a turn ended without a trap (gsi_kthread's ended), said at its kick: never from the turn's loop, whose interrupts are
 * disabled (a console line there is a panic of its own, "Console I/O from interrupt-disabled context") */
#define GSI_ENDED_UNDER         1       /* its process ended under it, gsi_user_ended() */
#define GSI_ENDED_LOST          2       /* its Linux thread went by itself, gsi_user_lost() */
#define GSI_ENDED_LOST_WHOLE    3       /* and its stub with it */

/* (interrupts enabled) */
static void
gsi_user_say_ended(struct gsi_kthread *kt)
{
	static uint32_t said;
	const uint8_t why = kt->ended;

	kt->ended = 0;
	if (why == GSI_ENDED_UNDER) {
		if (os_atomic_inc_orig(&said, relaxed) < 20) {
			printf("gsi: process %d (%s) ended under its resumed thread %u\n", kt->proc->tgid, kt->proc->ctl->name,
			    kt->slot);
		}
	} else if (why != 0) {
		printf("gsi: process %d (%s): the Linux thread of its thread %u is gone (%s); the process is killed\n",
		    kt->proc->tgid, kt->proc->ctl->name, kt->slot, why == GSI_ENDED_LOST_WHOLE ? "and the whole stub" :
		    "the rest of the stub was there");
	}
}

/* the turn taken as a kick's: no trap of the process's, the kernel half's interrupts and ASTs (gsi_user_ready()) */
static void
gsi_user_kick_turn(struct gsi_uthread *ut)
{
	ut->trap = GSI_T_KICK;
	ut->signo = GSI_SIG_KICK;
	ut->code = 0;
	ut->esr = 0;
	ut->nfills = 0;
}

/*
 * The thread's process was ended under it while it was resumed (its pmap went, gsi_user_pmap_destroy(): threads hold
 * no reference on their map, and exec() lets go of the old one with the task's other threads still on their way to
 * their end, as task_terminate_internal() asked): no trap will come. Once its Linux thread is gone (killed, it still
 * may write its page until then), the turn is taken as a kick's: the kernel half takes its interrupts and ASTs
 * (gsi_user_ready(): its end). Waiting for the trap, all of the machine's processors were taken by four such threads.
 */
static void
gsi_user_ended(struct gsi_kthread *kt)
{
	struct gsi_uthread *ut = kt->ut;

	while (gsi_user_half_alive(kt)) {
		struct lnx_timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 };
		gsi_sys2(LNX_nanosleep, &ts, 0);
	}
	gsi_user_kick_turn(ut);
	kt->ended = GSI_ENDED_UNDER;
}

/*
 * The thread's Linux thread is gone, and the kernel ended neither it nor its process: its stub ended by itself (the
 * launcher says how: "darwin-launcher: process N (NAME) ended by signal S"), or only that thread of it did. The process
 * cannot go on without it: the rest of its stub is killed, the turn taken as a kick's, and the process killed at its
 * thread's next turn (gsi_user_ready(), with interrupts enabled) -- the machine goes on. A panic here took the machine
 * for one process; a wait before that, every processor whose thread was such a one, for ever.
 */
static void
gsi_user_lost(struct gsi_kthread *kt)
{
	struct gsi_proc *p = kt->proc;
	const bool whole = !gsi_proc_alive(p);

	kt->ended = whole ? GSI_ENDED_LOST_WHOLE : GSI_ENDED_LOST;
	lck_spin_lock(&p->lock);
	p->dead = true;
	p->lost = true;
	lck_spin_unlock(&p->lock);
	(void)gsi_sys2(LNX_kill, p->tgid, LNX_SIGKILL);
	gsi_user_kick_turn(kt->ut);
}

/*
 * A turn's trap came: how long the thread's code ran, for how long its processor waits awake for the next one
 * (gsi_kspin_adapt). From the stub's time of the trap; a stub without it (or one from before the resume): when it was
 * seen.
 */
static void
gsi_kspin_note(struct gsi_kthread *kt, const struct gsi_uthread *ut, uint64_t resumed, bool slept)
{
	const uint64_t at = ut->trap_at;
	uint64_t now;

	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
	const uint64_t ran = at >= resumed && at <= now ? at - resumed : now - resumed;

	if (gsi_trapstat != 0) {
		os_atomic_inc(slept ? &gsi_kwait_slept : &gsi_kwait_awake, relaxed);
		os_atomic_add(&gsi_kwait_ticks, slept ? kt->kspin : now - resumed, relaxed);
	}
	if (!gsi_kspin_adapt || ran <= kt->kspin) {
		return;
	}
	if (ran <= gsi_kspin_ticks) {
		kt->kspin = gsi_kspin_ticks;
	} else if ((kt->kspin >>= 1) < gsi_kspin_ticks / 8) {
		kt->kspin = 0;
	}
}

/*
 * A thread of a process's goes off its processor in the kernel (machine_switch_cpu_data(), osfmk/arm64/pcb.c: a
 * switch, or a stack handed over), its trap not answered yet. Its stub waits for the answer awake for gsi_spin first;
 * the answer now comes once the thread is back on a processor, after a wait of its own -- a message's, a lock's, the
 * scheduler's. Mostly that is long (the phone idle: 13600 a minute, 87 within gsi_spin), and the stub is told to
 * sleep at once (GSI_U_BLOCKED). Not always: as the home screen was paged, half came within gsi_spin, and a sleeping
 * stub takes longer to wake. So it is told only if its thread's last such wait was longer than gsi_spin
 * (gsi_user_run()).
 */
void gsi_user_off_cpu(thread_t old);
void
gsi_user_off_cpu(thread_t old)
{
	struct gsi_kthread *kt = old->machine.gsi_user;

	if (kt != NULL && os_atomic_load(&kt->ut->state, relaxed) == GSI_U_TRAP) {
		kt->off_cpu = true;
		if (kt->tell) {
			(void)os_atomic_cmpxchg(&kt->ut->state, GSI_U_TRAP, GSI_U_BLOCKED, relaxed);
		}
	}
}

/* the thread's registers to its Linux thread, which runs the process's code until it traps (interrupts disabled) */
static void
gsi_user_run(thread_t thread, struct gsi_kthread *kt)
{
	struct gsi_uthread *ut = kt->ut;
	cpu_data_t *cdp = getCpuDatap();

	gsi_state_to_ut(thread, ut);
	/* (what was flushed while none of its threads ran goes first; from now on a flush asks the process at once) */
	struct gsi_proc *p = kt->proc;
	lck_spin_lock(&p->lock);
	gsi_proc_catch_up_locked(p);
	p->running++;
	lck_spin_unlock(&p->lock);
#if PRECISE_USER_KERNEL_TIME
	recount_enter_user();
#endif
	uint64_t resumed;
	bool slept = false, trapped = false;

	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(resumed) :: "memory");
	if (kt->off_cpu) {
		/* (whether its stub is told to sleep the next time, gsi_user_off_cpu(); a stub without trap_at always is) */
		const bool soon = resumed - ut->trap_at <= gsi_spin_ticks;

		if (gsi_trapstat != 0) {
			const bool told = os_atomic_load(&ut->state, relaxed) == GSI_U_BLOCKED;

			os_atomic_inc(told ? &gsi_off_told : &gsi_off_kept, relaxed);
			if (soon) {
				os_atomic_inc(told ? &gsi_off_told_soon : &gsi_off_kept_soon, relaxed);
			}
		}
		kt->off_cpu = false;
		kt->tell = !soon;
	}
	os_atomic_store(&ut->state, GSI_U_RESUME, seq_cst);
	if (os_atomic_load(&ut->sleepers, seq_cst) != 0) {
		gsi_wake(&ut->state);
	}
	/* (an interrupt raised from now on comes to it, gsi_cpu_raise(); one raised before, now) */
	os_atomic_store(&cdp->gsi_user, ((uint64_t)(uint32_t)kt->proc->tgid << 32) | (uint32_t)ut->tid, seq_cst);
	if (os_atomic_load(&cdp->gsi_pending, seq_cst) != 0) {
		gsi_sys3(LNX_tgkill, kt->proc->tgid, ut->tid, GSI_SIG_KICK);
	}
	for (;;) {
		uint32_t s = os_atomic_load(&ut->state, acquire);
		if (s == GSI_U_TRAP) {
			trapped = true;
			break;
		}
		if (*(volatile bool *)&p->dead) {
			gsi_user_ended(kt);
			break;
		}
		/* (awake until kspin after the resume, all the changes of state together: its RUN, then its trap) */
		uint64_t now;
		__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
		const uint64_t left = slept || now - resumed >= kt->kspin ? 0 : kt->kspin - (now - resumed);
		if (!gsi_wait_state(ut, s, left, &slept) && !gsi_user_half_alive(kt) && !*(volatile bool *)&p->dead) {
			gsi_user_lost(kt);
			break;
		}
	}
	os_atomic_store(&cdp->gsi_user, 0, relaxed);
	if (trapped) {
		gsi_kspin_note(kt, ut, resumed, slept);
	}
	lck_spin_lock(&p->lock);
	p->running--;
	lck_spin_unlock(&p->lock);
#if PRECISE_USER_KERNEL_TIME
	recount_leave_user();
#endif
	gsi_state_from_ut(thread, ut);
	ut->nfills = 0;
}

/*
 * A fault answered with a fill comes back at once: the fill did not take (the stub's mmap() refused, the page not
 * what the tables say). The thread then never gets on, and its processor is busy for nothing: said once, at the
 * 10000th in a row, with what was asked of the stub.
 */
static void
gsi_fault_loop(thread_t thread, struct gsi_kthread *kt)
{
	struct gsi_uthread *ut = kt->ut;

	if (ut->pc != kt->loop_pc || ut->addr != kt->loop_far) {
		kt->loop_pc = ut->pc;
		kt->loop_far = ut->addr;
		kt->loop_count = 0;
		return;
	}
	if (++kt->loop_count != 10000) {
		return;
	}
	void *bsd = get_bsdtask_info(get_threadtask(thread));
	const struct gsi_op *f = &ut->fills[0];
	(void)ml_set_interrupts_enabled(TRUE);
	printf("gsi: %s (process %d, thread %d): 10000 faults in a row at pc 0x%llx on 0x%llx (signal %d code %d esr 0x%llx); "
	    "the fill: %u, 0x%llx+0x%llx prot %u from 0x%llx\n", bsd != NULL ? proc_name_address(bsd) : "?", kt->proc->tgid,
	    ut->tid, ut->pc, ut->addr, ut->signo, ut->code, ut->esr, ut->nfills, ut->nfills ? f->va : 0,
	    ut->nfills ? f->len : 0, ut->nfills ? f->prot : 0, ut->nfills ? f->off : 0);
	(void)ml_set_interrupts_enabled(FALSE);
}

/* what came from user mode, as its exception would be taken (interrupts disabled); true for an interrupt */
static bool
gsi_user_trap(thread_t thread, struct gsi_kthread *kt)
{
	struct gsi_uthread *ut = kt->ut;
	uint64_t esr;
	vm_offset_t far = 0;

	if (kt->proc->shadow != NULL) {
		lck_spin_lock(&kt->proc->lock);
		gsi_shadow_sweep_locked(kt->proc);
		lck_spin_unlock(&kt->proc->lock);
	}
	if (kt->proc->stat != NULL) {
		gsi_trapstat_count(kt->proc->stat, ut);
	}
	/* (the cache's instructions its stub did since, that a trampoline may do: gsi_uproc.learn) */
	if (kt->proc->ctl->learn_n != kt->proc->learn_seen) {
		gsi_lse_learn(vm_map_pmap(thread->map), kt->proc->ctl, &kt->proc->learn_seen);
	}
	switch (ut->trap) {
	case GSI_T_START:
	case GSI_T_KICK:
		/* the interrupts the kick was for, taken now that the thread's state is saved */
		(void)ml_set_interrupts_enabled(TRUE);
		if (kt->ended != 0) {
			gsi_user_say_ended(kt);
		}
		if (gsi_shadow) {
			gsi_shadow_print();
		}
		(void)ml_set_interrupts_enabled(FALSE);
		return true;
	case GSI_T_SVC:
		esr = ((uint64_t)ESR_EC_SVC_64 << ESR_EC_SHIFT) | ESR_IL | 0x80;
		break;
	case GSI_T_FAULT:
		if (gsi_user_fault(kt, vm_map_pmap(thread->map), &esr)) {
			if (kt->proc->stat != NULL) {
				kt->proc->stat->fill++;
			}
			gsi_fault_loop(thread, kt);
			return false;
		}
		if (kt->proc->stat != NULL) {
			kt->proc->stat->fault++;
		}
		far = ut->addr;
		break;
	case GSI_T_BRK: {
		uint32_t insn = 0;

		esr = ((uint64_t)ESR_EC_UNCATEGORIZED << ESR_EC_SHIFT) | ESR_IL;
		if (copyin(ut->pc, (char *)&insn, sizeof(insn)) == 0 && (insn & 0xffe0001f) == 0xd4200000) {
			esr = ((uint64_t)ESR_EC_BRK_AARCH64 << ESR_EC_SHIFT) | ESR_IL | ((insn >> 5) & 0xffff);
		}
		break;
	}
	case GSI_T_UNDEF:
	case GSI_T_FPE:
	default:
		esr = ((uint64_t)ESR_EC_UNCATEGORIZED << ESR_EC_SHIFT) | ESR_IL;
		break;
	}
	saved_state64(thread->machine.upcb)->esr = esr;
	saved_state64(thread->machine.upcb)->far = far;
	sleh_synchronous(thread->machine.contextData, esr, far, false);
	return false;
}

static void __dead2
gsi_user_loop(void *a0, void *a1 __unused, void *a2 __unused, void *a3 __unused)
{
	thread_t thread = a0;
	bool check_pfz = false;

	for (;;) {
		struct gsi_kthread *kt = gsi_user_ready(thread, check_pfz);
		gsi_user_run(thread, kt);
		check_pfz = gsi_user_trap(thread, kt);
	}
}

/* the processor's eret to EL0 (locore.s): the thread's kernel stack is let go of, from its top */
void
arm64_thread_exception_return(void)
{
	thread_t thread = current_thread();

	(void)ml_set_interrupts_enabled(FALSE);
	gsi_run_on((vm_offset_t)thread->machine.kstackptr, (const void *)gsi_user_loop, (uint64_t)thread, 0, 0, 0);
}

void
thread_bootstrap_return(void)
{
	arm64_thread_exception_return();
}
