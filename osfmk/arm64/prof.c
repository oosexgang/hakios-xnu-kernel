/*
 * A sampling profiler for one process (boot-arg darwin_prof=NAME, e.g. backboardd): about 1000 times a second each other
 * CPU running a thread of that process is interrupted (cpu_xcall) and the PC it was at is counted -- the user PC, or
 * the kernel PC when the thread was in the kernel. Every darwin_prof_secs (default 10) the log gets the 100 commonest PCs
 * ("dprof: PC count": a user PC marked u, the return address beside it l, a kernel PC k, its caller's c) and the
 * process's images outside the shared cache with their load addresses and the cache's slide, so the PCs can be named
 * on the host (ipsw dyld a2s for the cache, nm for our own libraries). A cross-call waits while the CPU has interrupts
 * off, so time spent so (a switch, a spin lock's hold) is counted where they come on again: current_thread() called
 * from _enable_preemption() or ml_set_interrupts_enabled() high in the list is that, not those functions' own cost. After Data A Live's pandora_prof.c (ShueiTsuki/data-a-live), without its call stacks.
 */
#include <kern/processor.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/misc_protos.h>
#include <kern/kalloc.h>
#include <arm/cpu_data_internal.h>
#include <arm/machine_routines.h>
#include <mach/arm/thread_status.h>
#include <arm64/proc_reg.h>
#include <kdp/kdp_dyld.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/board/loader.h>
#include <sys/board/drivers.h>

extern char *proc_name_address(void *p);
extern lck_mtx_t tasks_threads_lock;
extern kern_return_t cpu_xcall(int cpu_number, broadcastFunc func, void *param);

#define PROF_CPUS       8
#define PROF_SLOTS      8192u           /* distinct PCs a period */

static struct {
	uint64_t pc;
	uint32_t count;
} *prof_pcs;
static uint64_t prof_samples, prof_user, prof_lost;
static task_t prof_task;
/* boot-arg darwin_prof_main=1: the process's main thread alone (its first: the task's oldest thread) -- SpringBoard's
 * turn of 200 ms when an application opens, without its other threads' samples beside it */
static uint32_t prof_main_only;
static thread_t prof_main;
static char prof_name[17];
static int prof_param = 1;
static LCK_GRP_DECLARE(prof_grp, "darwin_prof");
static LCK_SPIN_DECLARE(prof_lock, &prof_grp);

static void
prof_count(uint64_t pc)
{
	uint32_t h = (uint32_t)((pc >> 2) * 2654435761u);

	lck_spin_lock(&prof_lock);
	for (uint32_t i = 0; i < 16; i++) {
		uint32_t k = (h + i) % PROF_SLOTS;

		if (prof_pcs[k].pc == pc || prof_pcs[k].pc == 0) {
			prof_pcs[k].pc = pc;
			prof_pcs[k].count++;
			lck_spin_unlock(&prof_lock);
			return;
		}
	}
	prof_lost++;
	lck_spin_unlock(&prof_lock);
}

/*
 * Boot-arg darwin_prof_stacks=1 beside darwin_prof=NAME: of each sample in user code also who called whom, the return
 * address in LR and those of the PROF_FRAMES innermost frames up the frame pointers, the same ones counted together; each
 * report then has the commonest ("dprof: s COUNT LR FRAME..."). LR alone names operator new for a sample in malloc, not what
 * asks for the memory. The stack is read in the interrupt, on the processor the thread runs on: each address is translated by
 * the MMU as the thread itself would read it (AT S1E0R) and read through the kernel's own map of memory, so nothing faults
 * and no lock of the pmap is taken; a page that is not there ends the walk.
 */
#define PROF_FRAMES     7
#define PROF_STACKS     4096u
static uint32_t prof_stacks_on;
static struct prof_stack {
	uint64_t at[1 + PROF_FRAMES];
	uint32_t count;
} *prof_stacks;
static uint64_t prof_stacks_lost;

static bool
prof_user_read(uint64_t va, uint64_t *value)
{
	const uint64_t before = __builtin_arm_rsr64("PAR_EL1");
	uint64_t par, pa;

	if ((va & 7) != 0 || va == 0 || (va >> 47) != 0) {
		return false;
	}
	__asm__ volatile ("at s1e0r, %0\n\tisb" : : "r"(va));
	par = __builtin_arm_rsr64("PAR_EL1");
	__builtin_arm_wsr64("PAR_EL1", before);         /* (what this interrupted may have been between the same two) */
	pa = (par & 0x0000fffffffff000ull) | (va & 0xfff);
	if ((par & 1) != 0 || pa < gPhysBase || pa >= gPhysBase + gPhysSize) {
		return false;
	}
	*value = *(volatile uint64_t *)phystokv((pmap_paddr_t)pa);
	return true;
}

static void
prof_stack_count(const arm_saved_state_t *st)
{
	uint64_t at[1 + PROF_FRAMES] = { get_saved_state_lr(st) & 0x7fffffffffull }, fp = get_saved_state_fp(st) & 0x0000ffffffffffffull, h = at[0];

	for (unsigned i = 1; i <= PROF_FRAMES; i++) {
		uint64_t next, back;

		if (!prof_user_read(fp, &next) || !prof_user_read(fp + 8, &back)) {
			break;
		}
		at[i] = back & 0x7fffffffffull;
		h = (h ^ at[i]) * 0x9e3779b97f4a7c15ull;
		next &= 0x0000ffffffffffffull;
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	lck_spin_lock(&prof_lock);
	for (uint32_t i = 0; i < 16; i++) {
		struct prof_stack *s = &prof_stacks[((uint32_t)(h >> 40) + i) % PROF_STACKS];

		if (s->count == 0 || memcmp(s->at, at, sizeof(at)) == 0) {
			memcpy(s->at, at, sizeof(at));
			s->count++;
			lck_spin_unlock(&prof_lock);
			return;
		}
	}
	prof_stacks_lost++;
	lck_spin_unlock(&prof_lock);
}

static void
prof_stacks_report(void)
{
	uint64_t lost;
	boolean_t istate;

	for (unsigned n = 0; n < 160; n++) {
		struct prof_stack best = { .count = 0 };
		uint32_t place = 0;

		istate = ml_set_interrupts_enabled(FALSE);
		lck_spin_lock(&prof_lock);
		for (uint32_t k = 0; k < PROF_STACKS; k++) {
			if (prof_stacks[k].count > best.count) {
				best = prof_stacks[k];
				place = k;
			}
		}
		if (best.count != 0) {
			prof_stacks[place].count = 0;
		}
		lck_spin_unlock(&prof_lock);
		ml_set_interrupts_enabled(istate);
		if (best.count < 2) {
			break;
		}
		darwin_tl("dprof: s %u %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx\n", best.count, best.at[0], best.at[1], best.at[2],
		    best.at[3], best.at[4], best.at[5], best.at[6], best.at[7]);
	}
	istate = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&prof_lock);
	bzero(prof_stacks, PROF_STACKS * sizeof(prof_stacks[0]));
	lost = prof_stacks_lost;
	prof_stacks_lost = 0;
	lck_spin_unlock(&prof_lock);
	ml_set_interrupts_enabled(istate);
	darwin_tl("dprof: %llu stacks past the table\n", lost);
}

/*
 * Boot-arg darwin_pmu=1 (or 2) beside darwin_prof=NAME: the core's own counters (the ARMv8 PMU, as Linux's perf reads
 * them) read at each sample as well, and what they counted since the last sample of the same CPU added to the thread
 * found there both times -- when it has not been switched out between them (its c_switch the same) and the samples are
 * at most 3 ms apart: what that thread did in that time. Each report then has a line a thread: its cycles (on the big
 * cores and on the small ones), instructions, and per thousand instructions the events of the set -- 1: L1D refills,
 * L2 refills, last-level misses (reads), and the cycles the back end and the front end stalled; 2: L1I refills, data
 * and instruction TLB walks, mispredicted branches, L3 refills, memory accesses. Why the window server's or
 * SpringBoard's main thread takes 250 ms to open an application on a 2.4 GHz Cortex-A78: few instructions a cycle
 * (waiting on memory) or many instructions (work done that need not be).
 */
#define PMU_THREADS     48
static uint32_t pmu_set;
static uint32_t pmu_ready[PROF_CPUS];
static struct {
	thread_t thread;
	uint32_t c_switch;
	uint64_t at, cyc, ev[6];
} pmu_last[PROF_CPUS];
struct pmu_thread {
	uint64_t tid, cycBig, cycSmall, ev[6], samples;
};
static struct pmu_thread pmu_threads[PMU_THREADS];

static void
pmu_program(void)
{
	static const uint32_t sets[2][6] = {
		{ 0x08, 0x03, 0x17, 0x37, 0x24, 0x23 },      /* INST_RETIRED, L1D_CACHE_REFILL, L2D_CACHE_REFILL, LL_CACHE_MISS_RD, STALL_BACKEND, STALL_FRONTEND */
		{ 0x08, 0x01, 0x34, 0x35, 0x10, 0x2a },      /* INST_RETIRED, L1I_CACHE_REFILL, DTLB_WALK, ITLB_WALK, BR_MIS_PRED, L3D_CACHE_REFILL */
	};
	const uint32_t *e = sets[pmu_set == 2 ? 1 : 0];

	__builtin_arm_wsr64("PMCNTENCLR_EL0", 0xffffffffull);
	__builtin_arm_wsr64("PMINTENCLR_EL1", 0xffffffffull);
	__builtin_arm_wsr64("PMEVTYPER0_EL0", e[0]);
	__builtin_arm_wsr64("PMEVTYPER1_EL0", e[1]);
	__builtin_arm_wsr64("PMEVTYPER2_EL0", e[2]);
	__builtin_arm_wsr64("PMEVTYPER3_EL0", e[3]);
	__builtin_arm_wsr64("PMEVTYPER4_EL0", e[4]);
	__builtin_arm_wsr64("PMEVTYPER5_EL0", e[5]);
	__builtin_arm_wsr64("PMCCFILTR_EL0", 0);
	/* E (enable), LC (a 64-bit cycle counter) */
	__builtin_arm_wsr64("PMCR_EL0", (__builtin_arm_rsr64("PMCR_EL0") & ~0xffull) | 1u | (1u << 6));
	__builtin_arm_wsr64("PMCNTENSET_EL0", 0x8000003full);
	__builtin_arm_isb(15);
}

static void
pmu_sample(thread_t th, int cpu, bool big)
{
	uint64_t cyc, ev[6], now = mach_absolute_time();

	if (cpu < 0 || cpu >= PROF_CPUS) {
		return;
	}
	if (!pmu_ready[cpu]) {
		pmu_program();
		pmu_ready[cpu] = 1;
		pmu_last[cpu].thread = THREAD_NULL;
	}
	cyc = __builtin_arm_rsr64("PMCCNTR_EL0");
	ev[0] = __builtin_arm_rsr64("PMEVCNTR0_EL0");
	ev[1] = __builtin_arm_rsr64("PMEVCNTR1_EL0");
	ev[2] = __builtin_arm_rsr64("PMEVCNTR2_EL0");
	ev[3] = __builtin_arm_rsr64("PMEVCNTR3_EL0");
	ev[4] = __builtin_arm_rsr64("PMEVCNTR4_EL0");
	ev[5] = __builtin_arm_rsr64("PMEVCNTR5_EL0");
	static uint64_t within;
	if (within == 0) {
		nanoseconds_to_absolutetime(3 * NSEC_PER_MSEC, &within);
	}
	if (pmu_last[cpu].thread == th && pmu_last[cpu].c_switch == th->c_switch && now - pmu_last[cpu].at < within) {
		uint64_t tid = thread_tid(th);

		lck_spin_lock(&prof_lock);
		for (unsigned i = 0; i < PMU_THREADS; i++) {
			if (pmu_threads[i].tid == tid || pmu_threads[i].tid == 0) {
				pmu_threads[i].tid = tid;
				if (big) {
					pmu_threads[i].cycBig += cyc - pmu_last[cpu].cyc;
				} else {
					pmu_threads[i].cycSmall += cyc - pmu_last[cpu].cyc;
				}
				for (unsigned k = 0; k < 6; k++) {
					pmu_threads[i].ev[k] += (uint32_t)(ev[k] - pmu_last[cpu].ev[k]);   /* (32-bit counters) */
				}
				pmu_threads[i].samples++;
				break;
			}
		}
		lck_spin_unlock(&prof_lock);
	}
	pmu_last[cpu].thread = th;
	pmu_last[cpu].c_switch = th->c_switch;
	pmu_last[cpu].at = now;
	pmu_last[cpu].cyc = cyc;
	for (unsigned k = 0; k < 6; k++) {
		pmu_last[cpu].ev[k] = ev[k];
	}
}

static void
pmu_report(void)
{
	static const char *names[2][6] = {
		{ "inst", "L1D", "L2", "LLC", "stallBE", "stallFE" },
		{ "inst", "L1I", "dTLBwalk", "iTLBwalk", "brMiss", "L3" },
	};
	const unsigned set = pmu_set == 2 ? 1 : 0;
	static struct pmu_thread seen[PMU_THREADS];
	boolean_t istate;

	/* (interrupts off for the reason prof_report() has; written to the log only after, for that takes milliseconds) */
	istate = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&prof_lock);
	memcpy(seen, pmu_threads, sizeof(seen));
	bzero(pmu_threads, sizeof(pmu_threads));
	lck_spin_unlock(&prof_lock);
	ml_set_interrupts_enabled(istate);
	for (unsigned i = 0; i < PMU_THREADS && seen[i].tid != 0; i++) {
		const uint64_t cyc = seen[i].cycBig + seen[i].cycSmall, inst = seen[i].ev[0] ? seen[i].ev[0] : 1;

		if (cyc < 20000000) {                  /* (under ~10 ms of a big core: not worth a line) */
			continue;
		}
		/* per thousand instructions, and the stalls in tenths of a per cent of the cycles (set 1) */
		darwin_tl("dpmu: tid %llu: %llu Mcycles (%llu on small cores), %llu Minst, IPC %llu.%02llu; per 1000 inst %s %llu, %s %llu, %s %llu; "
		    "%s %llu, %s %llu%s (%llu samples)\n", seen[i].tid, cyc / 1000000, seen[i].cycSmall / 1000000,
		    seen[i].ev[0] / 1000000, inst * 100 / (cyc ? cyc : 1) / 100, inst * 100 / (cyc ? cyc : 1) % 100,
		    names[set][1], seen[i].ev[1] * 1000 / inst, names[set][2], seen[i].ev[2] * 1000 / inst,
		    names[set][3], seen[i].ev[3] * 1000 / inst,
		    names[set][4], set == 0 ? seen[i].ev[4] * 1000 / (cyc ? cyc : 1) : seen[i].ev[4] * 1000 / inst,
		    names[set][5], set == 0 ? seen[i].ev[5] * 1000 / (cyc ? cyc : 1) : seen[i].ev[5] * 1000 / inst,
		    set == 0 ? " (stalls per 1000 cycles)" : "", seen[i].samples);
	}
}

static void
prof_sample_cpu(void *arg __unused)
{
	thread_t th = current_thread();
	cpu_data_t *cd = getCpuDatap();
	const arm_saved_state_t *st;

	if (th == THREAD_NULL || get_threadtask(th) != prof_task || (st = (const arm_saved_state_t *)cd->cpu_int_state) == NULL ||
	    (prof_main_only && th != prof_main)) {
		return;
	}
	if (pmu_set != 0) {
		pmu_sample(th, cpu_number(), cd->cpu_cluster_type != CLUSTER_TYPE_E);
	}
	if (PSR64_IS_USER(get_saved_state_cpsr(st))) {
		prof_count(get_saved_state_pc(st) & 0x0000ffffffffffffull);   /* (the PAC bits off) */
		/* ... and who called the leaf it is in (its return address, LR): marked 2 */
		prof_count((get_saved_state_lr(st) & 0x0000fffffffffffcull) | 2);
		prof_user++;
		if (prof_stacks != NULL) {
			prof_stack_count(st);
		}
	} else {
		prof_count(get_saved_state_pc(st) | 1);                         /* (odd: a kernel PC) */
		/* ... and its caller's return address, marked 3: a leaf's own PC (current_thread(), a lock's
		 * spin) says only that it is called often, not by whom */
		prof_count((get_saved_state_lr(st) & ~3ull) | 3);
	}
	prof_samples++;
}

static void
prof_images(task_t task)
{
	struct user64_dyld_all_image_infos infos;
	vm_map_t map = get_task_map_reference(task);

	if (map == VM_MAP_NULL) {
		return;
	}
	if (task->all_image_info_addr != 0 &&
	    vm_map_read_user(map, task->all_image_info_addr, &infos, sizeof(infos)) == KERN_SUCCESS && infos.infoArray != 0) {
		darwin_tl("dprof: images %u, shared cache at %#llx slide %#llx, kernel slide %#lx\n", infos.infoArrayCount,
		    infos.sharedCacheBaseAddress, infos.sharedCacheSlide, (unsigned long)vm_kernel_slide);
		for (uint32_t i = 0; i < infos.infoArrayCount && i < 1024; i++) {
			struct user64_dyld_image_info img;
			char path[160];

			if (vm_map_read_user(map, infos.infoArray + i * sizeof(img), &img, sizeof(img)) != KERN_SUCCESS) {
				break;
			}
			if (infos.sharedCacheBaseAddress && img.imageLoadAddress >= infos.sharedCacheBaseAddress &&
			    img.imageLoadAddress < infos.sharedCacheBaseAddress + (8ULL << 30)) {
				continue;
			}
			bzero(path, sizeof(path));
			(void)vm_map_read_user(map, img.imageFilePath, path, sizeof(path) - 1);
			darwin_tl("dprof: image %#llx %s\n", img.imageLoadAddress, path);
		}
	}
	vm_map_deallocate(map);
}

static void
prof_report(void)
{
	static struct {
		uint64_t pc;
		uint32_t count;
	} top[100];
	uint64_t samples, user, lost;
	boolean_t istate;

	bzero(top, sizeof(top));
	/*
	 * (prof_count() takes the lock in a cross-call's interrupt: one that reached this processor while
	 * this thread held it with interrupts on -- sent before the thread moved here -- would spin on it for
	 * good)
	 */
	istate = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&prof_lock);
	for (uint32_t k = 0; k < PROF_SLOTS; k++) {
		uint32_t c = prof_pcs[k].count;

		if (c == 0) {
			continue;
		}
		for (unsigned t = 0; t < 100; t++) {
			if (c > top[t].count) {
				memmove(&top[t + 1], &top[t], (99 - t) * sizeof(top[0]));
				top[t].pc = prof_pcs[k].pc;
				top[t].count = c;
				break;
			}
		}
	}
	bzero(prof_pcs, PROF_SLOTS * sizeof(prof_pcs[0]));
	samples = prof_samples;
	user = prof_user;
	lost = prof_lost;
	prof_samples = prof_user = prof_lost = 0;
	lck_spin_unlock(&prof_lock);
	ml_set_interrupts_enabled(istate);
	darwin_tl("dprof: %s: %llu samples (%llu in user code), %llu lost\n", prof_name, samples, user, lost);
	for (unsigned t = 0; t < 100 && top[t].count; t++) {
		darwin_tl("dprof: %c %#llx %u\n", "ulkc"[((top[t].pc & 1) << 1) | ((top[t].pc & 2) >> 1)], top[t].pc & ~3ull,
		    top[t].count);
	}
}

static task_t
prof_find(void)
{
	task_t found = TASK_NULL, task;

	lck_mtx_lock(&tasks_threads_lock);
	queue_iterate(&tasks, task, task_t, tasks) {
		void *p = get_bsdtask_info(task);

		if (p != NULL && strncmp(proc_name_address(p), prof_name, 16) == 0) {
			task_reference(task);
			found = task;
			task_lock(task);
			prof_main = queue_empty(&task->threads) ? THREAD_NULL : (thread_t)queue_first(&task->threads);
			task_unlock(task);
			break;
		}
	}
	lck_mtx_unlock(&tasks_threads_lock);
	return found;
}

static void
prof_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t secs = 10;

	PE_parse_boot_argn("darwin_prof_secs", &secs, sizeof(secs));
	secs = MAX(secs, 1);    /* (0 would be a division by zero below, as a product that wrapped to 0 in 32 bits) */
	PE_parse_boot_argn("darwin_pmu", &pmu_set, sizeof(pmu_set));
	PE_parse_boot_argn("darwin_prof_main", &prof_main_only, sizeof(prof_main_only));
	for (uint64_t tick = 1;; tick++) {
		delay(1000);
		if (prof_task == TASK_NULL || !prof_task->active) {
			if (tick % 1000 == 0) {
				if (prof_task != TASK_NULL) {
					task_deallocate(prof_task);
				}
				prof_task = prof_find();
			}
			continue;
		}
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);
			thread_t t = cd != NULL ? cd->cpu_active_thread : THREAD_NULL;

			if (cpu == cpu_number() || t == THREAD_NULL || get_threadtask(t) != prof_task) {
				continue;
			}
			(void)cpu_xcall(cpu, prof_sample_cpu, &prof_param);
		}
		if (tick % (secs * 1000ull) == 0) {
			prof_images(prof_task);
			prof_report();
			if (prof_stacks != NULL) {
				prof_stacks_report();
			}
			if (pmu_set != 0) {
				pmu_report();
			}
		}
	}
}

/*
 * darwin_prof=all: no PCs, only who is on each CPU, a thousand times a second -- the process each CPU's active thread
 * belongs to (the idle thread counted as "idle") -- and every darwin_prof_secs the processes that had the most of them:
 * which process keeps the cores busy, before asking what in it does.
 */
#define ALL_SLOTS       64

static void
prof_all_thread(__unused void *arg, __unused wait_result_t wr)
{
	static struct {
		char name[17];
		uint32_t count;
	} seen[ALL_SLOTS];
	uint32_t secs = 10, total = 0;

	PE_parse_boot_argn("darwin_prof_secs", &secs, sizeof(secs));
	secs = MAX(secs, 1);    /* (0 would be a division by zero below, as a product that wrapped to 0 in 32 bits) */
	for (uint64_t tick = 1;; tick++) {
		delay(1000);
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);
			thread_t t = cd != NULL ? cd->cpu_active_thread : THREAD_NULL;
			const char *name = "?";
			char own[17];

			if (cpu == cpu_number() || t == THREAD_NULL) {
				continue;
			}
			if (cpu_to_processor(cpu) != PROCESSOR_NULL && t == cpu_to_processor(cpu)->idle_thread) {
				name = "idle";
			} else {
				task_t task = get_threadtask(t);
				void *p = task != TASK_NULL ? get_bsdtask_info(task) : NULL;

				if (task == kernel_task) {
					name = "kernel_task";
				} else if (p != NULL) {
					strlcpy(own, proc_name_address(p), sizeof(own));
					name = own;
				}
			}
			total++;
			for (unsigned i = 0; i < ALL_SLOTS; i++) {
				if (seen[i].count == 0 || strncmp(seen[i].name, name, 16) == 0) {
					if (seen[i].count == 0) {
						strlcpy(seen[i].name, name, sizeof(seen[i].name));
					}
					seen[i].count++;
					break;
				}
			}
		}
		if (tick % (secs * 1000ull) == 0 && total != 0) {
			char line[400];
			int at = 0;

			for (unsigned n = 0; n < 12; n++) {
				unsigned best = ALL_SLOTS;

				for (unsigned i = 0; i < ALL_SLOTS; i++) {
					if (seen[i].count != 0 && (best == ALL_SLOTS || seen[i].count > seen[best].count)) {
						best = i;
					}
				}
				if (best == ALL_SLOTS) {
					break;
				}
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s %u%%", seen[best].name,
				    seen[best].count * 100 / total);
				seen[best].count = 0;
			}
			darwin_tl("dprof: who is on the CPUs (%u samples):%s\n", total, line);
			bzero(seen, sizeof(seen));
			total = 0;
		}
	}
}

/*
 * Boot-arg darwin_threads=NAME (e.g. backboardd): every darwin_threads_secs (default 2) the log gets each thread of
 * that process -- blocked ones too, which hold no kernel stack where they block with a continuation, so a dump of the
 * processors' stacks (the launcher's kill -QUIT) does not show them -- with its state (TH_WAIT 1, TH_SUSP 2, TH_RUN 4),
 * its priority, how long ago it last left a CPU, what it waits on (the event, and the continuation it goes on at), and
 * where it is in its own code: the PC, LR and frames up its frame pointers its last way into the kernel saved
 * ("dthreads:"). The process's images outside the shared cache, and the cache's slide, come once, as dprof's.
 */
#define THREADS_MAX     192
#define THREADS_FRAMES  14
static char threads_name[17];

static void
threads_line(vm_map_t map, thread_t th, uint64_t now)
{
	char line[640], tname[64];
	int at = 0;
	uint64_t ago = 0;

	bzero(tname, sizeof(tname));
	thread_get_thread_name(th, tname);
	if (th->last_run_time != 0 && now > th->last_run_time) {
		absolutetime_to_nanoseconds(now - th->last_run_time, &ago);
	}
	const processor_t runq = th->__runq.runq, last = th->last_processor;
	at += snprintf(line + at, sizeof(line) - (size_t)at, "dthreads: %s tid %llu '%s' state %x pri %d/%d bucket %d mode %d "
	    "flags %#x runq %d last %d ran %llu ms ago, waits on %#lx (%#lx)", threads_name, thread_tid(th), tname, th->state,
	    th->sched_pri, th->base_pri, (int)th->th_sched_bucket, (int)th->sched_mode, th->sched_flags,
	    runq != PROCESSOR_NULL ? runq->cpu_id : -1, last != PROCESSOR_NULL ? last->cpu_id : -1, ago / NSEC_PER_MSEC,
	    (unsigned long)th->wait_event, (unsigned long)VM_KERNEL_UNSLIDE(th->continuation));
	if (th->machine.upcb != NULL) {
		const arm_saved_state64_t *ss = saved_state64(th->machine.upcb);
		uint64_t fp = ss->fp;

		at += snprintf(line + at, sizeof(line) - (size_t)at, ": pc %#llx lr %#llx sp %#llx fp %#llx |",
		    ss->pc & 0x7fffffffffull, ss->lr & 0x7fffffffffull, ss->sp, fp);
		for (int k = 0; k < THREADS_FRAMES && fp != 0 && (fp & 7) == 0 && at < (int)sizeof(line) - 24; k++) {
			uint64_t frame[2];

			if (vm_map_read_user(map, (vm_map_address_t)(fp & 0x7fffffffffull), frame, sizeof(frame)) != KERN_SUCCESS) {
				break;
			}
			at += snprintf(line + at, sizeof(line) - (size_t)at, " %#llx", frame[1] & 0x7fffffffffull);
			if (frame[0] <= fp) {
				break;
			}
			fp = frame[0];
		}
	}
	darwin_tl("%s\n", line);
}

static void
threads_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t secs = 2;
	bool imaged = false;

	(void)PE_parse_boot_argn("darwin_threads_secs", &secs, sizeof(secs));
	if (secs == 0) {
		secs = 2;
	}
	for (;;) {
		static thread_t list[THREADS_MAX];
		task_t task = TASK_NULL, t;
		unsigned n = 0;

		delay_for_interval(secs * 1000, NSEC_PER_MSEC);
		lck_mtx_lock(&tasks_threads_lock);
		queue_iterate(&tasks, t, task_t, tasks) {
			void *p = get_bsdtask_info(t);

			if (p != NULL && strncmp(proc_name_address(p), threads_name, 16) == 0) {
				task_reference(t);
				task = t;
				break;
			}
		}
		lck_mtx_unlock(&tasks_threads_lock);
		if (task == TASK_NULL) {
			imaged = false;
			continue;
		}
		if (!imaged) {
			prof_images(task);
			imaged = true;
		}
		task_lock(task);
		thread_t th;
		queue_iterate(&task->threads, th, thread_t, task_threads) {
			if (n < THREADS_MAX) {
				thread_reference(th);
				list[n++] = th;
			}
		}
		task_unlock(task);
		vm_map_t map = get_task_map_reference(task);
		const uint64_t now = mach_absolute_time();
		darwin_tl("dthreads: %s: %u threads\n", threads_name, n);
		/* (and who is on each CPU as they are looked at: what a runnable thread of theirs waits behind) */
		for (int cpu = 0; cpu < PROF_CPUS && cpu <= ml_get_max_cpu_number(); cpu++) {
			cpu_data_t *cd = cpu_datap(cpu);
			processor_t pr = cpu_to_processor(cpu);
			thread_t a = cd != NULL ? cd->cpu_active_thread : THREAD_NULL;
			const char *who = "?";
			char own[17];

			if (a == THREAD_NULL || pr == PROCESSOR_NULL) {
				continue;
			}
			if (a == pr->idle_thread) {
				who = "idle";
			} else {
				task_t at = get_threadtask(a);
				void *p = at != TASK_NULL ? get_bsdtask_info(at) : NULL;

				if (at == kernel_task) {
					who = "kernel_task";
				} else if (p != NULL) {
					strlcpy(own, proc_name_address(p), sizeof(own));
					who = own;
				}
			}
			darwin_tl("dthreads: cpu %d (pset %d, state %d, its pri %d): %s tid %llu pri %d/%d bucket %d state %x\n", cpu,
			    (int)pr->processor_set->pset_id, (int)pr->state, pr->current_pri, who, thread_tid(a), a->sched_pri,
			    a->base_pri, (int)a->th_sched_bucket, a->state);
		}
		for (unsigned i = 0; i < n; i++) {
			if (map != VM_MAP_NULL) {
				threads_line(map, list[i], now);
			}
			thread_deallocate(list[i]);
		}
		if (map != VM_MAP_NULL) {
			vm_map_deallocate(map);
		}
		task_deallocate(task);
	}
}

void darwin_prof_start(void);

void
darwin_prof_start(void)
{
	thread_t thread;

	if (PE_parse_boot_arg_str("darwin_threads", threads_name, sizeof(threads_name)) && threads_name[0] != 0 &&
	    kernel_thread_start_priority(threads_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (!PE_parse_boot_arg_str("darwin_prof", prof_name, sizeof(prof_name)) || prof_name[0] == 0) {
		return;
	}
	if (strcmp(prof_name, "all") == 0) {
		if (kernel_thread_start_priority(prof_all_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	prof_pcs = kalloc_data(PROF_SLOTS * sizeof(prof_pcs[0]), Z_WAITOK | Z_ZERO);
	if (PE_parse_boot_argn("darwin_prof_stacks", &prof_stacks_on, sizeof(prof_stacks_on)) && prof_stacks_on != 0) {
		prof_stacks = kalloc_data(PROF_STACKS * sizeof(prof_stacks[0]), Z_WAITOK | Z_ZERO);
	}
	if (prof_pcs != NULL && kernel_thread_start_priority(prof_thread, NULL, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
