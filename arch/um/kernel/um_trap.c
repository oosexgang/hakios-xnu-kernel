/*
 * Darwin arch/um: the host's signals, which are this machine's exceptions (Documentation/um.md): a fault of the
 * kernel's (SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE) and a processor's interrupt (UM_SIG_IRQ, um_cpu.c). A
 * thread of the kernel takes them on the stack it is on, its kernel stack, which the host always has mapped
 * (um_mmu.c): the frame Linux pushes is the one the hardware's exception would.
 *
 * An interrupt that finds the kernel's code unmasked is taken here: the interrupted context saved as XNU saves
 * one, the handlers run (um_take_interrupts()), and the thread maybe preempted -- it then sleeps here, on its
 * own stack, as a thread preempted on a phone sleeps in its exception's frame. The way back is the signal's.
 */
#include <kern/thread.h>
#include <kern/misc_protos.h>
#include <mach/arm/thread_status.h>
#include <arm/cpu_data.h>
#include <arm/cpu_data_internal.h>
#include <arm64/proc_reg.h>
#include <mach/vm_param.h>

#include "um_boot.h"
#include "um_linux.h"
#include "um_cpu.h"
#include "um_idregs.h"

extern struct um_boot um_boot_info;
extern void um_restorer(void);
extern void sleh_synchronous(arm_context_t *context, uint64_t esr, vm_offset_t far, bool did_initiate_panic_lockdown);
extern uint32_t um_kernel_fsc(vm_map_address_t va, uint64_t *descp);
extern int um_prot_el1(uint64_t desc);
extern void um_kernel_pte(vm_map_address_t va, pt_entry_t pte, unsigned int count);

/* Linux's (arch/arm64/include/uapi/asm/sigcontext.h, ucontext.h, siginfo.h) */
struct lnx_sigcontext {
	uint64_t fault_address;
	uint64_t regs[31];
	uint64_t sp, pc, pstate;
	uint8_t reserved[4096] __attribute__((aligned(16)));
};

struct lnx_ucontext {
	uint64_t uc_flags;
	uint64_t uc_link;
	struct { uint64_t ss_sp; int32_t ss_flags; int32_t pad; uint64_t ss_size; } uc_stack;
	uint64_t uc_sigmask;
	uint8_t unused[1024 / 8 - 8];
	struct lnx_sigcontext uc_mcontext;
};

struct lnx_siginfo {
	int32_t si_signo, si_errno, si_code, pad;
	uint64_t si_addr;
};

struct lnx_sigaction {
	void *handler;
	uint64_t flags;
	void *restorer;
	uint64_t mask;
};

#define LNX_SIGQUIT     3
#define LNX_SIGILL      4
#define LNX_SIGTRAP     5
#define LNX_SIGBUS      7
#define LNX_SIGFPE      8
#define LNX_SIGSEGV     11
#define LNX_SA_SIGINFO  0x00000004
#define LNX_SA_RESTORER 0x04000000
#define LNX_SA_ONSTACK  0x08000000
#define LNX_SA_RESTART  0x10000000
#define LNX_SA_NODEFER  0x40000000
#define LNX_BUS_ADRALN  1
#define LNX_PROT_READ   0x1
#define LNX_PROT_WRITE  0x2
#define LNX_PROT_EXEC   0x4

/* the records in the signal's frame after the registers (arch/arm64/include/uapi/asm/sigcontext.h) */
#define LNX_ESR_MAGIC   0x45535201

/* the fault's syndrome, which Linux passes on for an abort (esr_context): 0 if there is none */
static uint64_t
um_fault_esr(const struct lnx_sigcontext *mc)
{
	for (size_t off = 0; off + 16 <= sizeof(mc->reserved);) {
		const uint32_t magic = *(const uint32_t *)&mc->reserved[off];
		const uint32_t size = *(const uint32_t *)&mc->reserved[off + 4];
		if (magic == 0 || size < 8 || (size & 7)) {
			break;
		}
		if (magic == LNX_ESR_MAGIC) {
			return *(const uint64_t *)&mc->reserved[off + 8];
		}
		off += size;
	}
	return 0;
}

static inline bool
um_kernel_pc(uint64_t pc)
{
	return pc >= VM_MIN_KERNEL_ADDRESS && pc <= VM_MAX_KERNEL_ADDRESS;
}

/* the interrupted context, as XNU keeps one */
static void
um_save_state(arm_saved_state_t *ss, const struct lnx_sigcontext *mc, bool masked)
{
	bzero(ss, sizeof(*ss));
	ss->ash.flavor = ARM_SAVED_STATE64;
	ss->ash.count = ARM_SAVED_STATE64_COUNT;
	arm_saved_state64_t *s = saved_state64(ss);
	for (int i = 0; i < 29; i++) {
		s->x[i] = mc->regs[i];
	}
	s->fp = mc->regs[29];
	s->lr = mc->regs[30];
	s->sp = mc->sp;
	s->pc = mc->pc;
	s->cpsr = (uint32_t)(PSR64_MODE_RW_64 | PSR64_MODE_EL1 | PSR64_MODE_SP0 | (masked ? DAIF_STANDARD_DISABLE : 0) |
	    (mc->pstate & 0xf0000000));
	s->far = mc->fault_address;
}

static __attribute__((noreturn)) void
um_fatal(int sig, struct lnx_siginfo *si, struct lnx_ucontext *uc)
{
	if (um_boot_info.fault_report != 0 && um_sys0(LNX_getpid) == um_boot_info.launcher_pid) {
		((void (*)(int, void *, void *))um_boot_info.fault_report)(sig, si, uc);
	}
	um_early_hex("fatal signal", (uint64_t)sig);
	um_early_hex("  pc", uc->uc_mcontext.pc);
	um_early_hex("  lr", uc->uc_mcontext.regs[30]);
	um_early_hex("  address", si->si_addr);
	um_early_hex("  esr", um_fault_esr(&uc->uc_mcontext));
	um_die("a fault the kernel cannot take");
}

/*
 * The syndrome of a fault of the kernel's, as the exception taken at EL1 would have it. What Linux passes on (an
 * abort's esr_context) is an EL0's, of the host's tables: the class becomes EL1's and the fault's status the
 * kernel's descriptor's (um_kernel_fsc()); of the access, a write or not, what the host saw holds. With no
 * syndrome (qemu-user passes none), a fault where the descriptor lets the kernel read was a write; and one at
 * the pc, the instruction's fetch.
 */
static uint64_t
um_kernel_esr(int sig, const struct lnx_siginfo *si, const struct lnx_sigcontext *mc, uint64_t *descp)
{
	const uint64_t host = um_fault_esr(mc);

	*descp = 0;
	switch (sig) {
	case LNX_SIGSEGV: {
		const uint32_t fsc = um_kernel_fsc(si->si_addr, descp);
		const bool exec = host != 0 ? ESR_EC(host) == ESR_EC_IABORT_EL0 : si->si_addr == mc->pc;
		if (exec) {
			return ((uint64_t)ESR_EC_IABORT_EL1 << ESR_EC_SHIFT) | ESR_IL | fsc;
		}
		const bool write = host != 0 ? (host & ISS_DA_WNR) != 0 :
		    (*descp != 0 && (um_prot_el1(*descp) & LNX_PROT_READ));
		return ((uint64_t)ESR_EC_DABORT_EL1 << ESR_EC_SHIFT) | ESR_IL | (write ? ISS_DA_WNR : 0) | fsc;
	}
	case LNX_SIGBUS:
		return ((uint64_t)ESR_EC_DABORT_EL1 << ESR_EC_SHIFT) | ESR_IL |
		       (si->si_code == LNX_BUS_ADRALN ? FSC_ALIGNMENT_FAULT : FSC_SYNC_EXT_ABORT);
	case LNX_SIGTRAP: {
		const uint32_t insn = *(const uint32_t *)mc->pc;
		if ((insn & 0xffe0001f) == 0xd4200000) {        /* brk #imm: the kernel's asserts, traps, ptrauth */
			return ((uint64_t)ESR_EC_BRK_AARCH64 << ESR_EC_SHIFT) | ESR_IL | ((insn >> 5) & 0xffff);
		}
		break;
	}
	default:
		break;
	}
	return ((uint64_t)ESR_EC_UNCATEGORIZED << ESR_EC_SHIFT) | ESR_IL;
}

/*
 * A fault of the kernel's, taken as a phone takes it: sleh_synchronous(), from the interrupted state, which comes
 * back as the handlers left it (a copyio's recovery, say). Unless the descriptor allows what faulted -- the host's
 * mapping behind the kernel's, which the hardware would have walked to: made again, and the access retried.
 */
static void
um_kernel_exception(int sig, struct lnx_siginfo *si, struct lnx_ucontext *uc)
{
	struct lnx_sigcontext *mc = &uc->uc_mcontext;
	uint64_t desc;
	const uint64_t esr = um_kernel_esr(sig, si, mc, &desc), far = si->si_addr;

	if (sig == LNX_SIGSEGV && ISS_DA_FSC(ESR_ISS(esr)) == FSC_PERMISSION_FAULT_L3 &&
	    (desc & ARM_TTE_TYPE_MASK) == ARM_TTE_TYPE_TABLE /* (an L3's page, not a block) */) {
		const int want = ESR_EC(esr) == ESR_EC_IABORT_EL1 ? LNX_PROT_EXEC :
		    (esr & ISS_DA_WNR) ? LNX_PROT_WRITE : LNX_PROT_READ;
		if ((um_prot_el1(desc) & want) == want) {
			um_kernel_pte(far & ~(vm_map_address_t)ARM_PGMASK, desc, 1);
			return;
		}
	}

	arm_context_t context;
	const bool masked = um_masked();
	um_save_state(&context.ss, mc, masked);
	saved_state64(&context.ss)->esr = esr;
	saved_state64(&context.ss)->far = far;
	bzero(&context.ns, sizeof(context.ns));
	context.ns.nsh.flavor = ARM_NEON_SAVED_STATE64;
	context.ns.nsh.count = ARM_NEON_SAVED_STATE64_COUNT;

	um_daif_set();          /* (an exception masks the interrupts; sleh_synchronous() unmasks, as it was) */
	sleh_synchronous(&context, esr, far, false);

	const arm_saved_state64_t *s = saved_state64(&context.ss);
	for (int i = 0; i < 29; i++) {
		mc->regs[i] = s->x[i];
	}
	mc->regs[29] = s->fp;
	mc->regs[30] = s->lr;
	mc->sp = s->sp;
	mc->pc = s->pc;
	mc->pstate = (mc->pstate & ~0xf0000000ULL) | (s->cpsr & 0xf0000000);
	um_daif_write(s->cpsr & DAIF_STANDARD_DISABLE);
}

/*
 * kill -QUIT: where each of the kernel's threads is -- its pc, lr and frames, one thread after another, as a
 * debugger's look at the processors would show. Linux gives the process's signal to any one of its threads;
 * that one passes it on to each of the others (/proc/self/task) and waits for its answer. (A thread that has
 * every signal blocked, the timer's or one that has gone to sleep for good, does not answer.)
 */
#define LNX_SI_TKILL    (-6)
#define LNX_AT_FDCWD    (-100)
#define LNX_O_DIRECTORY 0x4000
#define LNX_getdents64  61

extern void um_print_frames(uint64_t fp);
extern uint64_t mmu_kvtop(vm_offset_t va);
extern void *get_bsdtask_info(task_t t);
struct proc;
extern char *proc_best_name(struct proc *p);
extern int proc_pid(struct proc *p);
static volatile uint32_t um_dump_answered;

static void
um_dump_self(const struct lnx_sigcontext *mc)
{
	const uint64_t fp = mc->regs[29];

	/*
	 * (TPIDR_EL0 is an XNU thread's only in the kernel's own Linux threads; in the launcher's others -- the
	 * display's, the timer's -- it is the C library's, outside the kernel's memory: no thread to look at)
	 */
	thread_t th = current_thread();
	if ((uint64_t)th < UM_KERNEL_BASE || (uint64_t)th >= UM_KERNEL_END) {
		th = THREAD_NULL;
	}
	um_early_hex("um: thread", (uint64_t)um_sys0(LNX_gettid));
	um_early_hex("   xnu thread", (uint64_t)th);
	/*
	 * A stack's Linux thread asleep on it keeps the thread register of the thread that last ran there, which
	 * may since have handed the stack over or freed it, and be gone itself, its memory unmapped: a fault here.
	 * So the thread is looked at only if the stack this Linux thread is on is its.
	 */
	if (th != THREAD_NULL && (mmu_kvtop((vm_offset_t)&th->kernel_stack) == 0 ||
	    mc->sp - th->kernel_stack >= kernel_stack_size)) {
		um_early_puts("um:    (the last to run on the stack, which is no longer its)\n");
		th = THREAD_NULL;
	}
	/* (whose: its process, and whether it waits or is runnable -- TH_WAIT 1, TH_RUN 4 -- at which priority) */
	if (th != THREAD_NULL) {
		task_t task = get_threadtask(th);
		struct proc *bsd = task != TASK_NULL ? get_bsdtask_info(task) : NULL;
		if (bsd != NULL) {
			um_early_puts("um:    proc ");
			um_early_puts(proc_best_name(bsd));
			um_early_puts("\n");
			um_early_hex("   pid", (uint64_t)proc_pid(bsd));
		}
		um_early_hex("   state", (uint64_t)th->state);
		um_early_hex("   sched_pri, base_pri", ((uint64_t)(uint16_t)th->sched_pri << 16) | (uint16_t)th->base_pri);
		um_early_hex("   wait_event", (uint64_t)th->wait_event);
	}
	um_early_hex("   pc", mc->pc);
	um_early_hex("   lr", mc->regs[30]);
	um_early_hex("   sp", mc->sp);
	if (fp >= mc->sp && fp - mc->sp < (64u << 10)) {
		um_print_frames(fp);
	}
}

static void
um_dump(const struct lnx_siginfo *si, const struct lnx_ucontext *uc)
{
	const int64_t self = um_sys0(LNX_gettid), tgid = um_sys0(LNX_getpid);
	char buf[1024];
	int64_t fd, n;

	um_dump_self(&uc->uc_mcontext);
	if (si->si_code == LNX_SI_TKILL) {
		os_atomic_store(&um_dump_answered, 1, release);
		return;
	}
	extern void um_cpu_dump(void);
	um_cpu_dump();
	fd = um_sys4(LNX_openat, LNX_AT_FDCWD, "/proc/self/task", LNX_O_DIRECTORY, 0);
	if (fd < 0) {
		return;
	}
	while ((n = um_sys3(LNX_getdents64, fd, buf, sizeof(buf))) > 0) {
		for (int64_t off = 0; off < n;) {
			const uint16_t reclen = *(const uint16_t *)&buf[off + 16];
			const char *name = &buf[off + 19];
			int64_t tid = 0;

			for (; *name >= '0' && *name <= '9'; name++) {
				tid = tid * 10 + (*name - '0');
			}
			off += reclen;
			if (tid == 0 || tid == self) {
				continue;
			}
			os_atomic_store(&um_dump_answered, 0, release);
			if (um_sys3(LNX_tgkill, tgid, tid, LNX_SIGQUIT) != 0) {
				continue;
			}
			for (int i = 0; i < 2000 && !os_atomic_load(&um_dump_answered, acquire); i++) {
				struct lnx_timespec ts = { .tv_sec = 0, .tv_nsec = 100000 };
				um_sys2(LNX_nanosleep, &ts, 0);
			}
			if (!os_atomic_load(&um_dump_answered, acquire)) {
				um_early_hex("um: no answer from thread", (uint64_t)tid);
			}
		}
	}
	um_sys1(LNX_close, fd);
}

/*
 * An MRS of an ID register, which Linux before 4.11 does not answer a process (an undefined instruction there: the
 * phones of ARMv8.0 cores mostly have Linux 4.4): the register made of AT_HWCAP (um_idregs.h), and the next one.
 */
static bool
um_id_register(struct lnx_sigcontext *mc)
{
	static bool said;
	uint64_t value;
	const uint32_t insn = *(const uint32_t *)mc->pc;

	if (!um_idreg_mrs(insn, um_boot_info.hwcap, um_boot_info.midr, &value)) {
		return false;
	}
	if (!said) {
		said = true;
		um_early_puts("um: Linux does not answer the processors' ID registers (before 4.11): made of AT_HWCAP\n");
	}
	if ((insn & 31) != 31) {
		mc->regs[insn & 31] = value;
	}
	mc->pc += 4;
	return true;
}

static void
um_signal(int sig, struct lnx_siginfo *si, struct lnx_ucontext *uc)
{
	struct lnx_sigcontext *mc = &uc->uc_mcontext;
	bool kernel = um_kernel_pc(mc->pc);

	if (sig == LNX_SIGQUIT) {
		um_dump(si, uc);
		return;
	}

	if (sig == UM_SIG_IRQ) {
		thread_t self = current_thread();
		/*
		 * (a processor's interrupt that came to a Linux thread no longer running there, or not yet -- one
		 * that sleeps, handing the processor over: the one that runs there now takes it, its um_pending's)
		 */
		if (self == THREAD_NULL || self->machine.CpuDatap == NULL ||
		    self->machine.CpuDatap->um_tid != (int32_t)um_sys0(LNX_gettid)) {
			return;
		}
		if (!kernel || um_masked()) {
			/* (masked: left pending, for when the code unmasks; in user code: the user's trap path's) */
			return;
		}
		arm_saved_state_t ss;
		um_save_state(&ss, mc, false);
		um_daif_set();
		um_take_interrupts(&ss);
		*(volatile uint32_t *)&current_thread()->machine.um_masked = 0;
		return;
	}
	if (sig == LNX_SIGILL && kernel && um_id_register(mc)) {
		return;
	}
	if (kernel && current_thread() != THREAD_NULL) {
		um_kernel_exception(sig, si, uc);
		return;
	}
	um_fatal(sig, si, uc);
}

static void
um_handle(int sig, bool nodefer)
{
	struct lnx_sigaction sa = {
		.handler = (void *)um_signal,
		.flags = LNX_SA_SIGINFO | LNX_SA_RESTORER | LNX_SA_RESTART | (nodefer ? LNX_SA_NODEFER : 0),
		.restorer = (void *)um_restorer,
		/* (an interrupt's handler is not interrupted by the next: they come one at a time) */
		.mask = 1ULL << (UM_SIG_IRQ - 1),
	};

	if (um_sys4(LNX_rt_sigaction, sig, &sa, 0, 8) != 0) {
		um_die("rt_sigaction");
	}
}

/*
 * (um_start(), the first thing: an MRS of MIDR_EL1 or an ID register is made long before the rest is ready --
 * cpu_init()'s machine_read_midr() -- and where Linux does not answer it that is a SIGILL. Until the first thread the
 * kernel's thread pointer is 0, so um_signal() takes nothing else: the rest is um_fatal()'s.)
 */
void
um_traps_early(void)
{
	um_handle(LNX_SIGILL, true);
}

void
um_traps_init(void)
{
	um_handle(LNX_SIGSEGV, true);
	um_handle(LNX_SIGBUS, true);
	um_handle(LNX_SIGILL, true);
	um_handle(LNX_SIGTRAP, true);
	um_handle(LNX_SIGFPE, true);
	um_handle(UM_SIG_IRQ, false);
	um_handle(LNX_SIGQUIT, false);
}
