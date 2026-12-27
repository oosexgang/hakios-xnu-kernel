/*
 * Darwin GSI: the kernel's threads (doc/gsi/gsi-internals.md).
 *
 * A kernel stack is a Linux thread of the launcher's process, which runs on it whatever thread of the kernel's
 * has the stack. When the scheduler switches a processor from one thread to another (Switch_context()), the
 * one stack's Linux thread wakes the other's and sleeps, a futex each; when it hands its stack over
 * (stack_handoff()), the Linux thread goes with it, as a stack's registers go with it on a phone. A stack
 * attached to a thread since it last ran (machine_stack_attach()) starts afresh: its Linux thread, wherever it
 * slept on the stack's old frames, starts over at the stack's top, at thread_continue(). The first time a
 * stack runs, its Linux thread is made; when the stack is freed, the thread ends (gsi_kstack_retire()).
 *
 * The rest -- pcb.c, the scheduler, the continuations -- is a phone's: what is here is its cswitch.s.
 */
#include <kern/thread.h>
#include <kern/misc_protos.h>
#include <kern/sched_prim.h>
#include <arm/cpu_data_internal.h>
#include <arm/misc_protos.h>
#include <mach/arm/thread_status.h>

#include "gsi_linux.h"
#include "gsi_cpu.h"

#define GSI_KS_RESUME   1       /* go on from where it slept, as the thread it is handed: Switch_context() returns */
#define GSI_KS_START    2       /* start afresh at the stack's top: thread_continue() */
#define GSI_KS_EXIT     3       /* the stack is being freed: end */

/* (gsi_gate.s) */
extern void gsi_run_on(vm_offset_t sp, const void *fn, uint64_t a, uint64_t b, uint64_t c, uint64_t d) __dead2;
extern void gsi_kstack_exit(uint32_t *gone) __dead2;

static inline struct gsi_kstack *
gsi_kstack_at(vm_offset_t kstackptr)
{
	return &((thread_kernel_state_t)kstackptr)->machine.gsi;
}

static inline vm_offset_t
gsi_kstack_top(struct gsi_kstack *ks)
{
	return (vm_offset_t)ks - __builtin_offsetof(struct thread_kernel_state, machine.gsi);
}

static void
gsi_futex_wait(uint32_t *word, uint32_t val)
{
	gsi_sys4(LNX_futex, word, LNX_FUTEX_WAIT | LNX_FUTEX_PRIVATE, val, NULL);
}

static void
gsi_futex_wake(uint32_t *word)
{
	gsi_sys3(LNX_futex, word, LNX_FUTEX_WAKE | LNX_FUTEX_PRIVATE, 1);
}

/* (cswitch.s's set_thread_registers: the thread register, and the processor's active thread) */
static void
gsi_set_thread(thread_t thread)
{
	__asm__ volatile ("msr TPIDR_EL0, %0" :: "r"(thread));
	if (thread->machine.CpuDatap != NULL) {
		thread->machine.CpuDatap->cpu_active_thread = thread;
	}
}

/*
 * The processor's thread is another (the first, at the boot; a stack's handoff): the interrupts' mask, the
 * processor's, goes with it -- from the thread it was, or the boot's word (gsi_cpu.c).
 */
void
machine_set_current_thread(thread_t thread)
{
	thread->machine.gsi_masked = gsi_masked() ? 1 : 0;
	gsi_set_thread(thread);
}

/*
 * The processor's interrupts come to this Linux thread from here on (gsi_cpu.c). Said by the thread that was
 * woken, not by the one that woke it: the waker may be off its core by then, and say it after this thread has
 * handed the processor on, or after it has ended and its stack's memory -- where its id is -- is freed (a data
 * abort in gsi_kstack_run(): a panic). Interrupts are masked here, so what arrived is taken at the unmask.
 */
static void
gsi_take_processor(const struct gsi_kstack *ks)
{
	os_atomic_store(&((thread_t)ks->to)->machine.CpuDatap->gsi_tid, ks->tid, seq_cst);
}

static void __dead2
gsi_kstack_begin(struct gsi_kstack *ks)
{
	gsi_set_thread((thread_t)ks->to);
	gsi_take_processor(ks);
	thread_continue((thread_t)ks->from);
}

/* what the stack's thread does, woken: Switch_context()'s return, or a new start, or its end */
static thread_t
gsi_kstack_sleep(struct gsi_kstack *ks)
{
	for (;;) {
		while (os_atomic_load(&ks->wake, acquire) == 0) {
			gsi_futex_wait(&ks->wake, 0);
		}
		os_atomic_store(&ks->wake, 0, relaxed);
		switch (ks->action) {
		case GSI_KS_RESUME:
			/* (the mask, the one it was handed: Switch_context()) */
			gsi_set_thread((thread_t)ks->to);
			gsi_take_processor(ks);
			return (thread_t)ks->from;
		case GSI_KS_START:
			gsi_run_on(gsi_kstack_top(ks), (const void *)gsi_kstack_begin, (uint64_t)ks, 0, 0, 0);
		case GSI_KS_EXIT:
			gsi_kstack_exit(&ks->gone);
		default:
			panic("gsi: a kernel stack's thread woken to do %u", ks->action);
		}
	}
}

static void
gsi_kstack_main(void *arg)
{
	struct gsi_kstack *ks = arg;

	ks->tid = (int32_t)gsi_sys0(LNX_gettid);
	(void)gsi_kstack_sleep(ks);
}

/* hand the processor over to new: its stack's thread goes on, or starts afresh; or is made, for a new stack */
static void
gsi_kstack_run(thread_t new, thread_t from)
{
	struct gsi_kstack *ks = gsi_kstack_at((vm_offset_t)new->machine.kstackptr);

	ks->from = (uint64_t)from;
	ks->to = (uint64_t)new;
	ks->action = ks->fresh ? GSI_KS_START : GSI_KS_RESUME;
	ks->fresh = 0;
	if (ks->tid == 0) {
		if (ks->action != GSI_KS_START) {
			panic("gsi: a stack that never ran, to go on from where it was (thread %p)", new);
		}
		ks->wake = 1;
		long tid = gsi_clone_thread((void *)new->machine.kstackptr, gsi_kstack_main, ks);
		if (tid < 0) {
			panic("gsi: no Linux thread for a kernel stack (%ld)", tid);
		}
	} else {
		/* (from here on the stack is the other thread's: nothing of it is read or written) */
		os_atomic_store(&ks->wake, 1, release);
		gsi_futex_wake(&ks->wake);
	}
}

thread_t
Switch_context(thread_t old, thread_continue_t cont, thread_t new)
{
	struct gsi_kstack *ks = gsi_kstack_at((vm_offset_t)old->machine.kstackptr);

	if (cont == NULL) {
		/* (where old sleeps, for a backtrace of it while it does: cswitch.s's save_general_registers) */
		struct arm_kernel_saved_state *ss = &((thread_kernel_state_t)old->machine.kstackptr)->machine.ss;
		ss->fp = (uint64_t)__builtin_frame_address(0);
		ss->lr = (uint64_t)__builtin_return_address(0);
		__asm__ volatile ("mov %0, sp" : "=r"(ss->sp));
	}
	/* (DAIF is the processor's, and goes with it) */
	new->machine.gsi_masked = old->machine.gsi_masked;
	gsi_kstack_run(new, old);
	return gsi_kstack_sleep(ks);
}

/*
 * The first thread on a processor (cswitch.s's machine_load_context()), from a Linux thread that is no
 * stack's: the launcher's first, or a processor's start. It hands the processor over, and is done.
 */
void
machine_load_context(thread_t thread)
{
	uint64_t all = ~0ULL;

	thread->machine.gsi_masked = 1;
	gsi_kstack_run(thread, THREAD_NULL);

	/* (a processor's start thread, gsi_smp.c's, has done its part; the launcher's main thread stays, for the process) */
	if (gsi_sys0(LNX_gettid) != gsi_sys0(LNX_getpid)) {
		gsi_sys1(LNX_exit, 0);
	}

	gsi_sys4(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, &all, NULL, 8);
	for (uint32_t never = 0;;) {
		gsi_futex_wait(&never, 0);
	}
}

/*
 * A processor's first thread, on the Linux thread that starts the processor (gsi_start_cpu()): masked, as a core
 * comes out of reset. (That thread was cloned from another's, whose thread pointer it has until now.)
 */
void
gsi_first_thread(thread_t thread)
{
	thread->machine.gsi_masked = 1;
	gsi_set_thread(thread);
}

/* (cswitch.s's Call_continuation(): at the top of the thread's stack, with nothing of what ran before) */
static void __dead2
gsi_continue(thread_continue_t continuation, void *parameter, wait_result_t wresult, boolean_t enable_interrupts)
{
	if (enable_interrupts) {
		(void)ml_set_interrupts_enabled(TRUE);
	}
	continuation(parameter, wresult);
	thread_terminate(current_thread());
	panic("gsi: a terminated thread's continuation returned");
}

void
Call_continuation(thread_continue_t continuation, void *parameter, wait_result_t wresult, boolean_t enable_interrupts)
{
	gsi_run_on((vm_offset_t)current_thread()->machine.kstackptr, (const void *)gsi_continue, (uint64_t)continuation,
	    (uint64_t)parameter, (uint64_t)wresult, (uint64_t)enable_interrupts);
}

/*
 * A kernel stack freed for good (stack_collect()): its Linux thread, asleep on it, ends -- and is gone before
 * the memory is the VM's again.
 */
void
gsi_kstack_retire(vm_offset_t stack)
{
	struct gsi_kstack *ks = gsi_kstack_at(stack + kernel_stack_size - sizeof(struct thread_kernel_state));

	if (ks->tid == 0) {
		return;
	}
	ks->action = GSI_KS_EXIT;
	os_atomic_store(&ks->wake, 1, release);
	gsi_futex_wake(&ks->wake);
	while (os_atomic_load(&ks->gone, acquire) == 0) {
		gsi_sys0(LNX_sched_yield);
	}
}

/* (the processor's debug registers are EL1's: pcb.c's arm_debug_set*() have none to set) */
bool
gsi_has_debug_registers(void)
{
	return false;
}

/* (MDSCR_EL1, the same: machine_routines_asm.s's, which arm_debug_set*() would call) */
unsigned long
update_mdscr(unsigned long clear __unused, unsigned long set __unused)
{
	return 0;
}
