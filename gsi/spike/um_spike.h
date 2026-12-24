/*
 * The first look at running Darwin's code in a Linux process (arch/um): the stub and the host share one page of
 * state per guest thread; what the guest traps on (svc #0x80, a fault, an undefined instruction) is written there by
 * the stub's signal handler, which then waits until the host answers. Not the kernel yet: a test of the mechanism and
 * of what one round trip costs on a phone.
 */
#ifndef UM_SPIKE_H
#define UM_SPIKE_H

#include <stdint.h>

/* Where the stub lives in every guest process: above Darwin's user range (MACH_VM_MAX_ADDRESS 0xFC0000000) and
 * below the top of a 39-bit address space, so it fits on every Android kernel. */
#define UM_STUB_TEXT    0x7e00000000ULL     /* the stub's code: the only place its system calls may come from */
#define UM_STUB_TEXT_END 0x7e00100000ULL
#define UM_CTL_BASE     0x7e10000000ULL     /* the shared state (fd 3) */
#define UM_CTL_SIZE     0x10000ULL

#define UM_FD_CTL       3                   /* the shared state */
#define UM_FD_PHYS      4                   /* the guest's "physical" memory */

/* thread states */
#define UM_RUNNING      0   /* the guest runs; the host waits */
#define UM_TRAPPED      1   /* the stub wrote a trap; the host's turn */
#define UM_RESUME       2   /* the host answered; the stub applies the map ops and returns to the guest */
#define UM_READY        3   /* the stub is up and waits for its first registers */

/* what trapped */
#define UM_TRAP_SYSCALL 1   /* svc from the guest (SIGSYS from seccomp) */
#define UM_TRAP_FAULT   2   /* SIGSEGV / SIGBUS */
#define UM_TRAP_UNDEF   3   /* SIGILL */
#define UM_TRAP_BRK     4   /* SIGTRAP */
#define UM_TRAP_START   5   /* the stub's own first trap: it wants registers */

/* map operations the stub carries out in its own address space before it resumes */
#define UM_OP_MAP       1   /* mmap(va, len, prot, MAP_SHARED|MAP_FIXED, PHYS, off) */
#define UM_OP_UNMAP     2
#define UM_OP_PROTECT   3

struct um_op {
	uint32_t kind, prot;
	uint64_t va, len, off;
};

#define UM_MAX_OPS 32

struct um_regs {
	uint64_t x[31];
	uint64_t sp, pc, pstate;
	uint64_t tpidr;          /* TPIDR_EL0 as the guest had it */
};

struct um_thread {
	volatile uint32_t state;     /* futex word, shared between the two processes */
	uint32_t trap;               /* UM_TRAP_* */
	uint32_t signo, code;
	uint64_t fault_addr;
	uint64_t esr;                /* from the signal frame's esr_context, when the kernel gives one */
	struct um_regs regs;
	uint32_t nops;
	uint32_t fast;               /* answer getpid in the stub itself: the cost of the signal alone */
	struct um_op ops[UM_MAX_OPS];
	uint64_t traps;              /* counted by the stub */
};

#endif
