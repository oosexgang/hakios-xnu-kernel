/*
 * The stub: a freestanding static program that a guest process starts as. It maps the shared state, installs its
 * signal handlers and a seccomp filter that lets only its own code make system calls, and then hands the thread to
 * the guest. Everything the guest does that needs the kernel arrives here as a signal.
 */
#include <stdint.h>
#include <stddef.h>
#include "gsi_spike.h"

#define NR_close 57
#define NR_exit 93
#define NR_futex 98
#define NR_rt_sigaction 134
#define NR_sigaltstack 132
#define NR_rt_sigreturn 139
#define NR_prctl 167
#define NR_munmap 215
#define NR_mmap 222
#define NR_mprotect 226
#define NR_seccomp 277

#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FIXED 0x10
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

#define SIGILL 4
#define SIGTRAP 5
#define SIGBUS 7
#define SIGFPE 8
#define SIGSEGV 11
#define SIGSYS 31
#define SA_SIGINFO 4
#define SA_ONSTACK 0x08000000
#define SA_RESTORER 0x04000000
#define SA_NODEFER 0x40000000

#define PR_SET_NO_NEW_PRIVS 38
#define SECCOMP_SET_MODE_FILTER 1
#define SECCOMP_RET_TRAP 0x00030000U
#define SECCOMP_RET_ALLOW 0x7fff0000U
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#define AUDIT_ARCH_AARCH64 0xC00000B7U

static long sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;
	__asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
	return x0;
}
#define sys(n, a, b, c) sys6(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)

/* the kernel's view of the signal frame (arch/arm64/include/uapi/asm/sigcontext.h, asm-generic/ucontext.h) */
struct k_sigcontext {
	uint64_t fault_address;
	uint64_t regs[31];
	uint64_t sp, pc, pstate;
	uint8_t reserved[4096] __attribute__((aligned(16)));
};
struct k_ucontext {
	unsigned long uc_flags;
	void *uc_link;
	struct { void *ss_sp; int ss_flags; int pad; size_t ss_size; } uc_stack;
	uint64_t uc_sigmask;
	uint8_t unused[1024 / 8 - 8];
	struct k_sigcontext uc_mcontext;
};
struct ctx_head { uint32_t magic, size; };
#define ESR_MAGIC 0x45535201
#define TPIDR2_MAGIC 0x54504902
struct k_siginfo { int si_signo, si_errno, si_code, pad; uint64_t si_addr; };

struct k_sigaction { void *handler; unsigned long flags; void *restorer; uint64_t mask; };

struct sock_filter { uint16_t code; uint8_t jt, jf; uint32_t k; };
struct sock_fprog { unsigned short len; struct sock_filter *filter; };
#define BPF_LD_W_ABS 0x20
#define BPF_JEQ_K 0x15
#define BPF_JGE_K 0x35
#define BPF_RET_K 0x06

void gsi_restorer(void);
__asm__(".text\n.globl gsi_restorer\ngsi_restorer:\n mov x8, #139\n svc #0\n");

static struct gsi_thread *const T = (struct gsi_thread *)GSI_CTL_BASE;
static uint8_t altstack[65536] __attribute__((aligned(16)));

static inline uint64_t read_tpidr(void) { uint64_t v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return v; }
static inline void write_tpidr(uint64_t v) { __asm__ volatile("msr tpidr_el0, %0" :: "r"(v)); }

static void handler(int sig, struct k_siginfo *si, void *uc_)
{
	struct k_ucontext *uc = uc_;
	struct k_sigcontext *mc = &uc->uc_mcontext;
	uint32_t trap;

	switch (sig) {
	case SIGSYS: trap = GSI_TRAP_SYSCALL; break;
	case SIGSEGV: case SIGBUS: trap = GSI_TRAP_FAULT; break;
	case SIGILL: trap = GSI_TRAP_UNDEF; break;
	default: trap = GSI_TRAP_BRK; break;
	}
	if (T->state == GSI_READY)
		trap = GSI_TRAP_START;
	else if (T->fast && trap == GSI_TRAP_SYSCALL && mc->regs[16] == 20) {
		mc->regs[0] = 1;
		mc->pstate &= ~(1ULL << 29);
		T->traps++;
		return;
	}
	T->trap = trap;
	T->signo = sig;
	T->code = si->si_code;
	T->fault_addr = si->si_addr;
	T->esr = 0;
	for (struct ctx_head *h = (struct ctx_head *)mc->reserved; h->magic && h->size; h = (struct ctx_head *)((uint8_t *)h + h->size)) {
		if (h->magic == ESR_MAGIC) {
			T->esr = *(uint64_t *)(h + 1);
			break;
		}
		if ((uint8_t *)h - mc->reserved > 4000)
			break;
	}
	for (int i = 0; i < 31; i++)
		T->regs.x[i] = mc->regs[i];
	T->regs.sp = mc->sp;
	T->regs.pc = mc->pc;
	T->regs.pstate = mc->pstate;
	T->regs.tpidr = read_tpidr();
	T->traps++;

	__atomic_store_n(&T->state, GSI_TRAPPED, __ATOMIC_RELEASE);
	sys(NR_futex, &T->state, FUTEX_WAKE, 1);
	while (__atomic_load_n(&T->state, __ATOMIC_ACQUIRE) != GSI_RESUME)
		sys6(NR_futex, (long)&T->state, FUTEX_WAIT, GSI_TRAPPED, 0, 0, 0);

	for (uint32_t i = 0; i < T->nops && i < GSI_MAX_OPS; i++) {
		struct gsi_op *op = &T->ops[i];
		if (op->kind == GSI_OP_MAP)
			op->kind = (uint32_t)sys6(NR_mmap, op->va, op->len, op->prot, MAP_SHARED | MAP_FIXED, GSI_FD_PHYS, op->off) == op->va ? 0 : 0xffffffff;
		else if (op->kind == GSI_OP_UNMAP)
			op->kind = (uint32_t)sys(NR_munmap, op->va, op->len, 0);
		else if (op->kind == GSI_OP_PROTECT)
			op->kind = (uint32_t)sys(NR_mprotect, op->va, op->len, op->prot);
	}
	T->nops = 0;

	for (int i = 0; i < 31; i++)
		mc->regs[i] = T->regs.x[i];
	mc->sp = T->regs.sp;
	mc->pc = T->regs.pc;
	mc->pstate = T->regs.pstate;
	/* TPIDR_EL0 is the thread's own register, restored by the kernel from the task, not from the frame */
	write_tpidr(T->regs.tpidr);
	__atomic_store_n(&T->state, GSI_RUNNING, __ATOMIC_RELEASE);
}

void stub_main(void) __attribute__((noreturn));
void stub_main(void)
{
	if (sys6(NR_mmap, GSI_CTL_BASE, GSI_CTL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, GSI_FD_CTL, 0) != (long)GSI_CTL_BASE)
		sys(NR_exit, 101, 0, 0);

	struct { void *sp; int flags; int pad; size_t size; } ss = { altstack, 0, 0, sizeof altstack };
	sys(NR_sigaltstack, &ss, 0, 0);
	static const int sigs[] = { SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE };
	for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
		struct k_sigaction sa = { (void *)handler, SA_SIGINFO | SA_ONSTACK | SA_RESTORER | SA_NODEFER, (void *)gsi_restorer, 0 };
		if (sys6(NR_rt_sigaction, sigs[i], (long)&sa, 0, 8, 0, 0) != 0)
			sys(NR_exit, 102, 0, 0);
	}

	/* only the stub's own code may make system calls; every other svc is the guest's and traps */
	struct sock_filter f[] = {
		{ BPF_LD_W_ABS, 0, 0, 4 },                                   /* arch */
		{ BPF_JEQ_K, 1, 0, AUDIT_ARCH_AARCH64 },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_KILL_PROCESS },
		{ BPF_LD_W_ABS, 0, 0, 12 },                                  /* instruction_pointer, high word */
		{ BPF_JEQ_K, 1, 0, (uint32_t)(GSI_STUB_TEXT >> 32) },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_TRAP },
		{ BPF_LD_W_ABS, 0, 0, 8 },                                   /* low word */
		{ BPF_JGE_K, 1, 0, (uint32_t)GSI_STUB_TEXT },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_TRAP },
		{ BPF_JGE_K, 0, 1, (uint32_t)GSI_STUB_TEXT_END },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_TRAP },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_ALLOW },
	};
	struct sock_fprog prog = { sizeof f / sizeof f[0], f };
	if (sys(NR_prctl, PR_SET_NO_NEW_PRIVS, 1, 0) != 0 || sys(NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) != 0)
		sys(NR_exit, 103, 0, 0);

	T->state = GSI_READY;
	/* the first trap: the host answers it with the guest's registers, and the handler's return enters the guest */
	__asm__ volatile("brk #0");
	sys(NR_exit, 104, 0, 0);
	for (;;) ;
}

__asm__(".text\n.globl _start\n_start:\n mov x29, #0\n mov x30, #0\n bl stub_main\n");
