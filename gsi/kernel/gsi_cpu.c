/*
 * Darwin GSI: a processor's interrupts, timer and idle (doc/gsi/gsi-internals.md).
 *
 * The mask (PSTATE.{A,I,F}) is the running context's, as on the hardware: the thread's while it is in the kernel
 * (thread->machine.gsi_masked), before the first thread a word of the boot's. What is raised on a processor
 * (the timer's interrupt, a signal from another processor) is a bit of its cpu_data's gsi_pending, and the Linux
 * thread that runs on it then is told: with a futex if it is idle (machine_idle()), with GSI_SIG_IRQ if it is not.
 * A thread takes what is pending when it unmasks (gsi_daif_clr()) or, unmasked, when the signal comes
 * (gsi_trap.c). Taking it is the hardware's interrupt without the hardware: sleh_irq() runs the processor's
 * handler (gsi_irq_handler(): rtclock_intr() for the timer, cpu_signal_handler() for the other processors'), and
 * an urgent AST then preempts the thread as return_to_kernel would.
 *
 * The timer is a thread of the launcher's process (gsi_timer_main()) that sleeps until the soonest of the
 * processors' deadlines, the decrementer's (gsi_set_decrementer()), and raises the interrupt where one passes.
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

#include "gsi_boot.h"
#include "gsi_linux.h"
#include "gsi_cpu.h"
#include "gsi_user.h"

extern void sleh_irq(arm_saved_state_t *state);
extern void cpu_signal_handler(void);
extern void ast_taken_kernel(void);

/* the mask before the first thread (gsi_start() until machine_set_current_thread()) */
static uint32_t gsi_boot_masked = 1;

static inline thread_t
gsi_thread(void)
{
	thread_t t;

	__asm__ volatile ("mrs %0, TPIDR_EL0" : "=r"(t));
	return t;
}

static inline uint32_t *
gsi_mask_word(void)
{
	thread_t t = gsi_thread();

	return t != THREAD_NULL ? &t->machine.gsi_masked : &gsi_boot_masked;
}

uint64_t
gsi_timebase(void)
{
	uint64_t t;

	/* (a newline between the two: to Apple's assembler a ';' begins a comment, and the mrs would be lost) */
	__asm__ volatile ("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t) :: "memory");
	return t;
}

/* --- the mask --------------------------------------------------------------------------- */

uint64_t
gsi_daif_read(void)
{
	return (*(volatile uint32_t *)gsi_mask_word() ? DAIF_STANDARD_DISABLE : 0) | DAIF_DEBUGF;
}

void
gsi_daif_set(void)
{
	*(volatile uint32_t *)gsi_mask_word() = 1;
	__asm__ volatile ("" ::: "memory");
}

/*
 * Unmasked, with what was raised meanwhile taken first. (A signal that comes after the mask is lifted finds it
 * lifted, and takes the interrupt itself; one that came before found it on, and left the bit for here.)
 */
void
gsi_daif_clr(void)
{
	for (;;) {
		__asm__ volatile ("" ::: "memory");
		*(volatile uint32_t *)gsi_mask_word() = 0;
		__asm__ volatile ("dmb ish" ::: "memory");
		thread_t t = gsi_thread();
		if (t == THREAD_NULL || t->machine.CpuDatap == NULL ||
		    os_atomic_load(&t->machine.CpuDatap->gsi_pending, relaxed) == 0) {
			return;
		}
		*(volatile uint32_t *)gsi_mask_word() = 1;
		gsi_take_interrupts(NULL);
	}
}

void
gsi_daif_write(uint64_t daif)
{
	if (daif & DAIF_IRQF) {
		gsi_daif_set();
	} else {
		gsi_daif_clr();
	}
}

boolean_t
gsi_masked(void)
{
	return *(volatile uint32_t *)gsi_mask_word() != 0;
}

/* --- raising and taking -------------------------------------------------------------- */

void
gsi_cpu_raise(cpu_data_t *cdp, uint32_t bits)
{
	os_atomic_or(&cdp->gsi_pending, bits, seq_cst);
	if (os_atomic_load(&cdp->gsi_idle, seq_cst)) {
		gsi_sys6(LNX_futex, &cdp->gsi_pending, LNX_FUTEX_WAKE, 1, 0, 0, 0);
		return;
	}
	/* (a processor whose thread is in user mode: that thread, in its process, comes back for it, gsi_user.c) */
	uint64_t user = os_atomic_load(&cdp->gsi_user, seq_cst);
	if (user != 0) {
		gsi_sys3(LNX_tgkill, (int32_t)(user >> 32), (int32_t)(uint32_t)user, GSI_SIG_KICK);
		return;
	}
	thread_t self = gsi_thread();
	if (self != THREAD_NULL && self->machine.CpuDatap == cdp) {
		/* (its own: taken when it unmasks, or now if it is not masked) */
		if (!gsi_masked()) {
			gsi_daif_set();
			gsi_daif_clr();
		}
		return;
	}
	int32_t tid = os_atomic_load(&cdp->gsi_tid, relaxed), tgid = os_atomic_load(&cdp->gsi_tgid, relaxed);
	if (tid > 0) {
		gsi_sys3(LNX_tgkill, tgid, tid, GSI_SIG_IRQ);
	}
}

/* (for what is not osfmk's: bsd/dev/gsi/gsi_input.c's thread) the first processor's */
void gsi_cpu_raise_master(uint32_t bits);
void
gsi_cpu_raise_master(uint32_t bits)
{
	gsi_cpu_raise(cpu_datap(0), bits);
}

boolean_t
gsi_interrupt_pending(void)
{
	return os_atomic_load(&getCpuDatap()->gsi_pending, relaxed) != 0;
}

boolean_t
gsi_timer_pending(void)
{
	return (getCpuDatap()->gsi_taking & GSI_IRQ_TIMER) != 0;
}

/*
 * What is pending on this processor, taken: masked on entry, and on return, maybe on another processor (a
 * preemption). from: the context the interrupt came in, a signal's (gsi_trap.c), or NULL for the code that
 * unmasked.
 */
void
gsi_take_interrupts(arm_saved_state_t *from)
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
		uint32_t bits = os_atomic_xchg(&cdp->gsi_pending, 0, acquire);

		if (bits != 0) {
			cdp->gsi_taking = bits;
			cdp->cpu_int_state = from;
			cdp->cpu_stat.irq_ex_cnt++;
			cdp->cpu_stat.irq_ex_cnt_wake++;
			sleh_irq(from);
			cdp->cpu_int_state = NULL;
			cdp->gsi_taking = 0;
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
gsi_irq_handler(__unused void *target, __unused void *refCon, __unused void *nub, __unused int source)
{
	cpu_data_t *cdp = getCpuDatap();
	uint32_t bits = cdp->gsi_taking;

	if (bits & GSI_IRQ_TIMER) {
		/* as sleh_fiq() */
		cdp->cpu_decrementer = -1;
		rtclock_intr(TRUE);
	}
	if (bits & GSI_IRQ_IPI) {
		cdp->cpu_stat.ipi_cnt++;
		cdp->cpu_stat.ipi_cnt_wake++;
		cpu_signal_handler();
	}
	if (bits & GSI_IRQ_INPUT) {
		gsi_input_irq();
	}
	if (bits & GSI_IRQ_GPU) {
		gsi_gpu_irq();
	}
	if (bits & GSI_IRQ_WIFI) {
		gsi_wifi_irq();
	}
	if (bits & GSI_IRQ_BT) {
		gsi_bt_irq();
	}
	if (bits & GSI_IRQ_MODEM) {
		gsi_modem_irq();
	}
}

/* --- idle -------------------------------------------------------------------------------- */

/* Until something is pending here (masked: the caller takes it, machine_idle()). */
void
gsi_cpu_idle(void)
{
	cpu_data_t *cdp = getCpuDatap();

	os_atomic_store(&cdp->gsi_idle, 1, seq_cst);
	while (os_atomic_load(&cdp->gsi_pending, seq_cst) == 0) {
		gsi_sys6(LNX_futex, &cdp->gsi_pending, LNX_FUTEX_WAIT, 0, 0, 0, 0);
	}
	os_atomic_store(&cdp->gsi_idle, 0, seq_cst);
}

/* --- delays ------------------------------------------------------------------------------ */

/*
 * A long enough delay_for_interval(), slept in Linux. The phones wait in wfe (machine_delay_until()), which takes nothing
 * anyone wants. Here a processor is a Linux thread, and Linux leaves a thread in wfe on its core: each wait for the GPU or
 * the display held a core of the phone's that gpud and the other processors wanted. An interrupt (a signal) ends the
 * sleep early, and machine_delay_until() looks at the time again.
 */
void gsi_delay_sleep(uint64_t nanoseconds);
void
gsi_delay_sleep(uint64_t nanoseconds)
{
	struct lnx_timespec ts = {
		.tv_sec = (int64_t)(nanoseconds / 1000000000ULL),
		.tv_nsec = (int64_t)(nanoseconds % 1000000000ULL),
	};

	gsi_sys6(LNX_nanosleep, &ts, 0, 0, 0, 0, 0);
}

/* --- spin locks -------------------------------------------------------------------------- */

#define GSI_LOCK_NAP_NS         20000

/*
 * osfmk/kern/locks.c: a waiter of a spin lock that has looked long enough. Its holder is off its core, often for this
 * very waiter: the holder woke the waiter's processor with the lock still held, and Linux ran that one at once. First
 * the core is given to whoever is ready on it; a lock still held after that, a short sleep.
 */
void gsi_lock_backoff(uint32_t round);
void
gsi_lock_backoff(uint32_t round)
{
	if (round == 0) {
		gsi_sys0(LNX_sched_yield);
	} else {
		gsi_delay_sleep(GSI_LOCK_NAP_NS);
	}
}

/* --- ticket locks ------------------------------------------------------------------------ */

#define GSI_FUTEX_WAIT_BITSET   9
#define GSI_FUTEX_WAKE_BITSET   10
#define GSI_TICKET_SLEEP_NS     1000000 /* (a wake that went missing costs this much once) */

/* osfmk/kern/lock_ticket.c: a waiter asleep while the lock's word stays VALUE, until the wake of BIT, its turn's. */
void gsi_ticket_sleep(const uint32_t *word, uint32_t value, uint32_t bit);
void
gsi_ticket_sleep(const uint32_t *word, uint32_t value, uint32_t bit)
{
	struct lnx_timespec until;      /* (the time the sleep ends, not its length) */

	gsi_sys2(LNX_clock_gettime, LNX_CLOCK_MONOTONIC, &until);
	until.tv_nsec += GSI_TICKET_SLEEP_NS;
	if (until.tv_nsec >= 1000000000) {
		until.tv_nsec -= 1000000000;
		until.tv_sec++;
	}
	gsi_sys6(LNX_futex, word, GSI_FUTEX_WAIT_BITSET | LNX_FUTEX_PRIVATE, value, &until, 0, bit);
}

void gsi_ticket_wake(const uint32_t *word, uint32_t bit);
void
gsi_ticket_wake(const uint32_t *word, uint32_t bit)
{
	gsi_sys6(LNX_futex, word, GSI_FUTEX_WAKE_BITSET | LNX_FUTEX_PRIVATE, INT32_MAX, 0, 0, bit);
}

/* --- the timer --------------------------------------------------------------------------- */

static volatile uint32_t gsi_timer_seq;         /* changes when a deadline does: the timer's futex */
static volatile uint64_t gsi_timer_next = UINT64_MAX;   /* the deadline the timer sleeps until */
static uint64_t gsi_timer_hz;
static uint8_t gsi_timer_stack[64 * 1024] __attribute__((aligned(16)));

static void
gsi_timer_poke(uint64_t deadline)
{
	if (deadline < os_atomic_load(&gsi_timer_next, relaxed)) {
		os_atomic_inc(&gsi_timer_seq, relaxed);
		gsi_sys6(LNX_futex, &gsi_timer_seq, LNX_FUTEX_WAKE, 1, 0, 0, 0);
	}
}

void gsi_set_decrementer(uint32_t dec);
void
gsi_set_decrementer(uint32_t dec)
{
	cpu_data_t *cdp = getCpuDatap();
	uint64_t deadline = gsi_timebase() + dec;

	os_atomic_store(&cdp->gsi_deadline, deadline, release);
	gsi_timer_poke(deadline);
}

uint32_t gsi_get_decrementer(void);
uint32_t
gsi_get_decrementer(void)
{
	int64_t left = (int64_t)(os_atomic_load(&getCpuDatap()->gsi_deadline, relaxed) - gsi_timebase());

	if (left < 0) {
		return 0;
	}
	return left > INT32_MAX ? INT32_MAX : (uint32_t)left;
}

static void
gsi_timer_main(__unused void *arg)
{
	uint64_t all = ~0ULL;

	gsi_sys4(LNX_rt_sigprocmask, 0 /* SIG_BLOCK */, &all, 0, 8);
	for (;;) {
		uint32_t seq = os_atomic_load(&gsi_timer_seq, acquire);
		uint64_t now = gsi_timebase(), next = UINT64_MAX;

		for (int i = 0; i <= ml_get_max_cpu_number(); i++) {
			cpu_data_t *cdp = cpu_datap(i);
			if (cdp == NULL) {
				continue;
			}
			uint64_t d = os_atomic_load(&cdp->gsi_deadline, acquire);
			if (d <= now) {
				if (os_atomic_cmpxchg(&cdp->gsi_deadline, d, UINT64_MAX, acq_rel)) {
					gsi_cpu_raise(cdp, GSI_IRQ_TIMER);
				}
			} else if (d < next) {
				next = d;
			}
		}
		os_atomic_store(&gsi_timer_next, next, release);
		if (os_atomic_load(&gsi_timer_seq, acquire) != seq) {
			continue;
		}
		if (next == UINT64_MAX) {
			gsi_sys6(LNX_futex, &gsi_timer_seq, LNX_FUTEX_WAIT, seq, 0, 0, 0);
		} else {
			uint64_t ticks = next - now;
			struct lnx_timespec ts = {
				.tv_sec = (int64_t)(ticks / gsi_timer_hz),
				.tv_nsec = (int64_t)((ticks % gsi_timer_hz) * 1000000000ULL / gsi_timer_hz),
			};
			gsi_sys6(LNX_futex, &gsi_timer_seq, LNX_FUTEX_WAIT, seq, &ts, 0, 0);
		}
	}
}

/* (kill -QUIT, gsi_trap.c: the time, the timer's and each processor's state) */
void
gsi_cpu_dump(void)
{
	gsi_early_hex("gsi: now", gsi_timebase());
	gsi_early_hex("gsi: the timer sleeps until", os_atomic_load(&gsi_timer_next, relaxed));
	for (int i = 0; i <= ml_get_max_cpu_number(); i++) {
		cpu_data_t *cdp = cpu_datap(i);
		if (cdp == NULL) {
			continue;
		}
		gsi_early_hex("gsi: cpu", (uint64_t)i);
		gsi_early_hex("   deadline", os_atomic_load(&cdp->gsi_deadline, relaxed));
		gsi_early_hex("   pending", os_atomic_load(&cdp->gsi_pending, relaxed));
		gsi_early_hex("   idle", os_atomic_load(&cdp->gsi_idle, relaxed));
		gsi_early_hex("   tid", (uint64_t)(uint32_t)os_atomic_load(&cdp->gsi_tid, relaxed));
		gsi_early_hex("   rtcPop", cdp->rtcPop);
		gsi_early_hex("   active thread", (uint64_t)cdp->cpu_active_thread);
	}
}

/* --- the processor's interrupts set up (pe_init_fiq(), PE_init_cpu(): on each processor) ---------------- */

void
gsi_irq_cpu_init(void)
{
	cpu_data_t *cdp = getCpuDatap();

	cdp->cpu_set_decrementer_func = gsi_set_decrementer;
	cdp->cpu_get_decrementer_func = gsi_get_decrementer;
	if (os_atomic_load(&cdp->gsi_deadline, relaxed) == 0) {
		os_atomic_store(&cdp->gsi_deadline, UINT64_MAX, relaxed);
	}
	ml_install_interrupt_handler(NULL, 0, NULL, gsi_irq_handler, NULL);

	static bool started;
	if (!started) {
		started = true;
		__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(gsi_timer_hz));
		long tid = gsi_clone_thread(gsi_timer_stack + sizeof(gsi_timer_stack), gsi_timer_main, NULL);
		if (tid < 0) {
			gsi_die("the timer's thread did not start");
		}
	}
}

/* --- what a processor is ----------------------------------------------------------------------- */

uint32_t
gsi_cpu_phys_id(void)
{
	thread_t t = gsi_thread();

	return t != THREAD_NULL && t->machine.CpuDatap != NULL ? t->machine.CpuDatap->cpu_phys_id : 0;
}

vm_offset_t
gsi_exception_stack_pointer(void)
{
	return getCpuDatap()->excepstack_top;
}
