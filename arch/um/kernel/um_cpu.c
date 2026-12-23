/*
 * Darwin arch/um: a processor's interrupts, timer and idle (Documentation/um.md).
 *
 * The mask (PSTATE.{A,I,F}) is the running context's, as on the hardware: the thread's while it is in the kernel
 * (thread->machine.um_masked), before the first thread a word of the boot's. What is raised on a processor
 * (the timer's interrupt, a signal from another processor) is a bit of its cpu_data's um_pending, and the Linux
 * thread that runs on it then is told: with a futex if it is idle (machine_idle()), with UM_SIG_IRQ if it is not.
 * A thread takes what is pending when it unmasks (um_daif_clr()) or, unmasked, when the signal comes
 * (um_trap.c). Taking it is the hardware's interrupt without the hardware: sleh_irq() runs the processor's
 * handler (um_irq_handler(): rtclock_intr() for the timer, cpu_signal_handler() for the other processors'), and
 * an urgent AST then preempts the thread as return_to_kernel would.
 *
 * The timer is a thread of the launcher's process (um_timer_main()) that sleeps until the soonest of the
 * processors' deadlines, the decrementer's (um_set_decrementer()), and raises the interrupt where one passes.
 * The time is the host's counter, CNTVCT_EL0, which Linux lets every process read.
 */
#include <kern/thread.h>
#include <kern/processor.h>
#include <kern/misc_protos.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/rtclock.h>
#include <arm64/proc_reg.h>
#include <mach/arm/thread_status.h>
#include <arm/thread.h>

#include "um_boot.h"
#include "um_linux.h"
#include "um_cpu.h"
#include "um_user.h"

extern void sleh_irq(arm_saved_state_t *state);
extern void cpu_signal_handler(void);
extern void ast_taken_kernel(void);

/* the mask before the first thread (um_start() until machine_set_current_thread()) */
static uint32_t um_boot_masked = 1;

static inline thread_t
um_thread(void)
{
	thread_t t;

	__asm__ volatile ("mrs %0, TPIDR_EL0" : "=r"(t));
	return t;
}

static inline uint32_t *
um_mask_word(void)
{
	thread_t t = um_thread();

	return t != THREAD_NULL ? &t->machine.um_masked : &um_boot_masked;
}

uint64_t
um_timebase(void)
{
	uint64_t t;

	/* (a newline between the two: to Apple's assembler a ';' begins a comment, and the mrs would be lost) */
	__asm__ volatile ("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t) :: "memory");
	return t;
}

/* --- the mask --------------------------------------------------------------------------- */

uint64_t
um_daif_read(void)
{
	return (*(volatile uint32_t *)um_mask_word() ? DAIF_STANDARD_DISABLE : 0) | DAIF_DEBUGF;
}

void
um_daif_set(void)
{
	*(volatile uint32_t *)um_mask_word() = 1;
	__asm__ volatile ("" ::: "memory");
}

/*
 * Unmasked, with what was raised meanwhile taken first. (A signal that comes after the mask is lifted finds it
 * lifted, and takes the interrupt itself; one that came before found it on, and left the bit for here.)
 */
void
um_daif_clr(void)
{
	for (;;) {
		__asm__ volatile ("" ::: "memory");
		*(volatile uint32_t *)um_mask_word() = 0;
		__asm__ volatile ("dmb ish" ::: "memory");
		thread_t t = um_thread();
		if (t == THREAD_NULL || t->machine.CpuDatap == NULL ||
		    os_atomic_load(&t->machine.CpuDatap->um_pending, relaxed) == 0) {
			return;
		}
		*(volatile uint32_t *)um_mask_word() = 1;
		um_take_interrupts(NULL);
	}
}

void
um_daif_write(uint64_t daif)
{
	if (daif & DAIF_IRQF) {
		um_daif_set();
	} else {
		um_daif_clr();
	}
}

boolean_t
um_masked(void)
{
	return *(volatile uint32_t *)um_mask_word() != 0;
}

/* --- raising and taking -------------------------------------------------------------- */

void
um_cpu_raise(cpu_data_t *cdp, uint32_t bits)
{
	os_atomic_or(&cdp->um_pending, bits, seq_cst);
	if (os_atomic_load(&cdp->um_idle, seq_cst)) {
		um_sys6(LNX_futex, &cdp->um_pending, LNX_FUTEX_WAKE, 1, 0, 0, 0);
		return;
	}
	/* (a processor whose thread is in user mode: that thread, in its process, comes back for it, um_user.c) */
	uint64_t user = os_atomic_load(&cdp->um_user, seq_cst);
	if (user != 0) {
		um_sys3(LNX_tgkill, (int32_t)(user >> 32), (int32_t)(uint32_t)user, UM_SIG_KICK);
		return;
	}
	thread_t self = um_thread();
	if (self != THREAD_NULL && self->machine.CpuDatap == cdp) {
		/* (its own: taken when it unmasks, or now if it is not masked) */
		if (!um_masked()) {
			um_daif_set();
			um_daif_clr();
		}
		return;
	}
	int32_t tid = os_atomic_load(&cdp->um_tid, relaxed), tgid = os_atomic_load(&cdp->um_tgid, relaxed);
	if (tid > 0) {
		um_sys3(LNX_tgkill, tgid, tid, UM_SIG_IRQ);
	}
}

/* (for what is not osfmk's: bsd/dev/um/um_input.c's thread) the first processor's */
void um_cpu_raise_master(uint32_t bits);
void
um_cpu_raise_master(uint32_t bits)
{
	um_cpu_raise(cpu_datap(0), bits);
}

boolean_t
um_interrupt_pending(void)
{
	return os_atomic_load(&getCpuDatap()->um_pending, relaxed) != 0;
}

boolean_t
um_timer_pending(void)
{
	return (getCpuDatap()->um_taking & UM_IRQ_TIMER) != 0;
}

/*
 * What is pending on this processor, taken: masked on entry, and on return, maybe on another processor (a
 * preemption). from: the context the interrupt came in, a signal's (um_trap.c), or NULL for the code that
 * unmasked.
 */
void
um_take_interrupts(arm_saved_state_t *from)
{
	arm_saved_state_t here;

	if (from == NULL) {
		bzero(&here, sizeof(here));
		here.ash.flavor = ARM_SAVED_STATE64;
		here.ash.count = ARM_SAVED_STATE64_COUNT;
		saved_state64(&here)->pc = (uint64_t)__builtin_return_address(0);
		saved_state64(&here)->cpsr = PSR64_KERNEL_STANDARD;
		saved_state64(&here)->fp = (uint64_t)__builtin_frame_address(0);
		from = &here;
	}
	for (;;) {
		cpu_data_t *cdp = getCpuDatap();
		uint32_t bits = os_atomic_xchg(&cdp->um_pending, 0, acquire);

		if (bits != 0) {
			cdp->um_taking = bits;
			cdp->cpu_int_state = from;
			cdp->cpu_stat.irq_ex_cnt++;
			cdp->cpu_stat.irq_ex_cnt_wake++;
			sleh_irq(from);
			cdp->cpu_int_state = NULL;
			cdp->um_taking = 0;
			continue;
		}
		/* (return_to_kernel: an urgent AST preempts, unless preemption is off) */
		if (get_preemption_level() == 0 && (cdp->cpu_pending_ast & AST_URGENT)) {
			ast_taken_kernel();
			continue;
		}
		return;
	}
}

/* the processor's handler (ml_install_interrupt_handler()), from sleh_irq() */
static void
um_irq_handler(__unused void *target, __unused void *refCon, __unused void *nub, __unused int source)
{
	cpu_data_t *cdp = getCpuDatap();
	uint32_t bits = cdp->um_taking;

	if (bits & UM_IRQ_TIMER) {
		/* as sleh_fiq() */
		cdp->cpu_decrementer = -1;
		rtclock_intr(TRUE);
	}
	if (bits & UM_IRQ_IPI) {
		cdp->cpu_stat.ipi_cnt++;
		cdp->cpu_stat.ipi_cnt_wake++;
		cpu_signal_handler();
	}
	if (bits & UM_IRQ_INPUT) {
		um_input_irq();
	}
	if (bits & UM_IRQ_GPU) {
		um_gpu_irq();
	}
	if (bits & UM_IRQ_WIFI) {
		um_wifi_irq();
	}
	if (bits & UM_IRQ_BT) {
		um_bt_irq();
	}
}

/* --- idle -------------------------------------------------------------------------------- */

/* Until something is pending here (masked: the caller takes it, machine_idle()). */
void
um_cpu_idle(void)
{
	cpu_data_t *cdp = getCpuDatap();

	os_atomic_store(&cdp->um_idle, 1, seq_cst);
	while (os_atomic_load(&cdp->um_pending, seq_cst) == 0) {
		um_sys6(LNX_futex, &cdp->um_pending, LNX_FUTEX_WAIT, 0, 0, 0, 0);
	}
	os_atomic_store(&cdp->um_idle, 0, seq_cst);
}

/* --- the timer --------------------------------------------------------------------------- */

static volatile uint32_t um_timer_seq;          /* changes when a deadline does: the timer's futex */
static volatile uint64_t um_timer_next = UINT64_MAX;    /* the deadline the timer sleeps until */
static uint64_t um_timer_hz;
static uint8_t um_timer_stack[64 * 1024] __attribute__((aligned(16)));

static void
um_timer_poke(uint64_t deadline)
{
	if (deadline < os_atomic_load(&um_timer_next, relaxed)) {
		os_atomic_inc(&um_timer_seq, relaxed);
		um_sys6(LNX_futex, &um_timer_seq, LNX_FUTEX_WAKE, 1, 0, 0, 0);
	}
}

void um_set_decrementer(uint32_t dec);
void
um_set_decrementer(uint32_t dec)
{
	cpu_data_t *cdp = getCpuDatap();
	uint64_t deadline = um_timebase() + dec;

	os_atomic_store(&cdp->um_deadline, deadline, release);
	um_timer_poke(deadline);
}

uint32_t um_get_decrementer(void);
uint32_t
um_get_decrementer(void)
{
	int64_t left = (int64_t)(os_atomic_load(&getCpuDatap()->um_deadline, relaxed) - um_timebase());

	if (left < 0) {
		return 0;
	}
	return left > INT32_MAX ? INT32_MAX : (uint32_t)left;
}

static void
um_timer_main(__unused void *arg)
{
	uint64_t all = ~0ULL;

	um_sys4(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, &all, 0, 8);
	for (;;) {
		uint32_t seq = os_atomic_load(&um_timer_seq, acquire);
		uint64_t now = um_timebase(), next = UINT64_MAX;

		for (int i = 0; i <= ml_get_max_cpu_number(); i++) {
			cpu_data_t *cdp = cpu_datap(i);
			if (cdp == NULL) {
				continue;
			}
			uint64_t d = os_atomic_load(&cdp->um_deadline, acquire);
			if (d <= now) {
				if (os_atomic_cmpxchg(&cdp->um_deadline, d, UINT64_MAX, acq_rel)) {
					um_cpu_raise(cdp, UM_IRQ_TIMER);
				}
			} else if (d < next) {
				next = d;
			}
		}
		os_atomic_store(&um_timer_next, next, release);
		if (os_atomic_load(&um_timer_seq, acquire) != seq) {
			continue;
		}
		if (next == UINT64_MAX) {
			um_sys6(LNX_futex, &um_timer_seq, LNX_FUTEX_WAIT, seq, 0, 0, 0);
		} else {
			uint64_t ticks = next - now;
			struct lnx_timespec ts = {
				.tv_sec = (int64_t)(ticks / um_timer_hz),
				.tv_nsec = (int64_t)((ticks % um_timer_hz) * 1000000000ULL / um_timer_hz),
			};
			um_sys6(LNX_futex, &um_timer_seq, LNX_FUTEX_WAIT, seq, &ts, 0, 0);
		}
	}
}

/* (kill -QUIT, um_trap.c: the time, the timer's and each processor's state) */
void
um_cpu_dump(void)
{
	um_early_hex("um: now", um_timebase());
	um_early_hex("um: the timer sleeps until", os_atomic_load(&um_timer_next, relaxed));
	for (int i = 0; i <= ml_get_max_cpu_number(); i++) {
		cpu_data_t *cdp = cpu_datap(i);
		if (cdp == NULL) {
			continue;
		}
		um_early_hex("um: cpu", (uint64_t)i);
		um_early_hex("   deadline", os_atomic_load(&cdp->um_deadline, relaxed));
		um_early_hex("   pending", os_atomic_load(&cdp->um_pending, relaxed));
		um_early_hex("   idle", os_atomic_load(&cdp->um_idle, relaxed));
		um_early_hex("   tid", (uint64_t)(uint32_t)os_atomic_load(&cdp->um_tid, relaxed));
		um_early_hex("   rtcPop", cdp->rtcPop);
		um_early_hex("   active thread", (uint64_t)cdp->cpu_active_thread);
	}
}

/* --- the processor's interrupts set up (pe_init_fiq(), PE_init_cpu(): on each processor) ---------------- */

void
um_irq_cpu_init(void)
{
	cpu_data_t *cdp = getCpuDatap();

	cdp->cpu_set_decrementer_func = um_set_decrementer;
	cdp->cpu_get_decrementer_func = um_get_decrementer;
	if (os_atomic_load(&cdp->um_deadline, relaxed) == 0) {
		os_atomic_store(&cdp->um_deadline, UINT64_MAX, relaxed);
	}
	ml_install_interrupt_handler(NULL, 0, NULL, um_irq_handler, NULL);

	static bool started;
	if (!started) {
		started = true;
		__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(um_timer_hz));
		long tid = um_clone_thread(um_timer_stack + sizeof(um_timer_stack), um_timer_main, NULL);
		if (tid < 0) {
			um_die("the timer's thread did not start");
		}
	}
}

/* --- what a processor is ----------------------------------------------------------------------- */

uint32_t
um_cpu_phys_id(void)
{
	thread_t t = um_thread();

	return t != THREAD_NULL && t->machine.CpuDatap != NULL ? t->machine.CpuDatap->cpu_phys_id : 0;
}

vm_offset_t
um_exception_stack_pointer(void)
{
	return getCpuDatap()->excepstack_top;
}
