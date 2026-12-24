/*
 * Darwin GSI: what a process of the system and the kernel share (Documentation/gsi-internals.md). A process of the
 * system is a Linux process that runs the stub (gsi/stub/stub.c) and the process's own code, nothing of the kernel's,
 * which is in the launcher's process alone (osfmk/gsi/gsi_user.c). They talk through pages of the memory file that
 * both map: the process's (struct gsi_uproc), which the stub's first thread -- its service thread -- serves, and one
 * per thread (struct gsi_uthread), whose Linux thread is the thread's in user mode. Each word they wait on is a futex
 * of both processes (the same page of the same file), never a private one.
 *
 * Everything the process's code does that is the kernel's to answer arrives in the stub as a signal: svc #0x80 as
 * SIGSYS (a seccomp filter lets only the stub's own code make Linux's system calls), a fault as SIGSEGV or SIGBUS,
 * an instruction the processor lacks as SIGILL, brk as SIGTRAP; and an interrupt of the processor the thread is on
 * as GSI_SIG_KICK, from the kernel. The handler writes the thread's registers to its page, wakes the kernel and
 * waits; the kernel answers with the registers to go back with and what to map first, and the handler's return
 * (rt_sigreturn) is the processor's eret. The shared cache's svc come without a signal once the kernel has made
 * them trampolines (GSI_SVC_*, below).
 *
 * Shared by the stub and the kernel: plain C, no header of either.
 */
#ifndef _GSI_USER_H_
#define _GSI_USER_H_

#include <stdint.h>

/* where the stub keeps things in every process: above Darwin's user range, below the top of a 39-bit space */
#define GSI_USER_END            0x1000000000ULL         /* Darwin's user range is 0 .. this (with the commpage, 0xFFFFFC000) */
#define GSI_STUB_TEXT           0x7e00000000ULL         /* the stub's image: the only code allowed Linux's system calls */
#define GSI_STUB_TEXT_END       0x7e00100000ULL
#define GSI_STUB_CTL            0x7e10000000ULL         /* the process's page (struct gsi_uproc) */
#define GSI_STUB_THREADS        0x7e20000000ULL         /* thread n's page (struct gsi_uthread): + n * GSI_PAGE */
#define GSI_STUB_STACKS         0x7e40000000ULL         /* thread n's stack for the signals: + n * GSI_STUB_STACK_SIZE */
#define GSI_STUB_STACK_SIZE     0x10000ULL
#define GSI_PAGE                0x4000ULL               /* a shared page's size and alignment (a host's page divides it) */
#define GSI_THREADS_MAX         1024                    /* threads of one process alive at once */

#define GSI_SIG_KICK            42                      /* the kernel to a thread of a process: an interrupt, come back */
#define GSI_SIG_FINISH          43                      /* a thread's stub to itself: its way back through a frame */
#define GSI_STUB_EXIT_BAD       111                     /* the stub's exit status when it cannot start */

/* a thread's state, gsi_uthread.state */
#define GSI_U_NEW               0                       /* made; it has not come yet */
#define GSI_U_RUN               1                       /* the process's code runs */
#define GSI_U_TRAP              2                       /* the stub wrote a trap: the kernel's turn */
#define GSI_U_RESUME            3                       /* the kernel answered: the stub's turn */
#define GSI_U_EXIT              4                       /* the thread is to end */
/*
 * the kernel's turn still, and its thread off its processor (blocked, or preempted): the answer is not near, and the
 * stub sleeps at once instead of waiting awake (gsi_user_off_cpu()); the kernel answers with GSI_U_RESUME as from TRAP
 */
#define GSI_U_BLOCKED           5

/* what came, gsi_uthread.trap */
#define GSI_T_START             1                       /* the thread is new: it waits for its first registers */
#define GSI_T_SVC               2                       /* svc */
#define GSI_T_FAULT             3                       /* SIGSEGV, SIGBUS */
#define GSI_T_UNDEF             4                       /* SIGILL */
#define GSI_T_BRK               5                       /* SIGTRAP */
#define GSI_T_FPE               6                       /* SIGFPE */
#define GSI_T_KICK              7                       /* GSI_SIG_KICK */

/*
 * A system call without a signal. Linux's delivery of SIGSYS and its rt_sigreturn cost tens of microseconds on some
 * phones' kernels (the Galaxy M21's: 60 on its big cores, 85 on its little ones -- software PAN, the hypervisor's
 * watch of the tables), and a process makes thousands of calls a second. So the kernel puts a branch to a
 * trampoline in the place of each svc #0x80 of the shared cache that ran (the stub tells it where, gsi_uproc.learn,
 * as it does the timer's reads), and the trampoline goes to the stub's code (gsi_uproc.svc_entry) without the
 * kernel: the stub hands the registers over as the handler does a SIGSYS's, and comes back by the trampoline.
 *
 *   T+0   sub sp, sp, #GSI_SVC_FRAME      (below the red zone: a signal on the way goes below what it keeps)
 *   T+4   stp x16, x17, [sp]
 *   T+8   ldr x17, T+48                    (the stub's entry)
 *   T+12  adr x16, T
 *   T+16  br x17
 *   T+20  ldp x16, x17, [sp]               (GSI_SVC_TAIL: the way back; the kernel's x16 and x17, written there)
 *   T+24  add sp, sp, #GSI_SVC_FRAME
 *   T+28  b site+4
 *   T+32  ldp x16, x17, [sp]               (GSI_SVC_FALLBACK: the stub would not -- the svc as it was, a SIGSYS)
 *   T+36  add sp, sp, #GSI_SVC_FRAME
 *   T+40  svc #0x80
 *   T+44  b site+4
 *   T+48  the stub's entry, 8 bytes; T+56 (GSI_SVC_SITE) site+4, 8 bytes
 *
 * The stub knows the thread by TPIDR_EL0's bits 32-47, which it sets at each return to the process's code: the
 * slot + 1 in 32-41, GSI_TPIDR_MAGIC in 42-47 (Darwin's code keeps those bits as they are, and none of its reads of
 * the register looks at them: the cache's 58 take bits 0-31 or bit 48). Without them, the fallback.
 */
#define GSI_SVC_INSN            0xd4001001u             /* svc #0x80 */
#define GSI_SVC_FRAME           144
#define GSI_SVC_TAIL            20
#define GSI_SVC_FALLBACK        32
#define GSI_SVC_SITE            56
#define GSI_SVC_WORDS           16
#define GSI_TPIDR_MINE          0x0000ffff00000000ULL
#define GSI_TPIDR_MAGIC         (0x3fULL << 42)
#define GSI_TPIDR_SLOT_SHIFT    32

/* what the stub does to its address space: before a thread goes back (a fill), or when told (a flush) */
#define GSI_OP_MAP              1                       /* mmap(va, len, prot, MAP_SHARED | MAP_FIXED, the memory, off) */
#define GSI_OP_UNMAP            2                       /* munmap(va, len) */
#define GSI_OFF_GPU             (1ULL << 62)            /* (GSI_OP_MAP's off) the GPU's region, GSI_FD_GPU, not the memory */
#define GSI_OFF_SCANOUT         (1ULL << 61)            /* (GSI_OP_MAP's off) the display's memory, GSI_FD_SCANOUT */

/*
 * A process's own reads of the generic timer, which Linux lets it make: the kernel's time is not the host counter's
 * (24 MHz over any host's rate, pexpert/arm/pe_identify_machine.c), so they are made udf #(0xC000 | kind << 5 | t)
 * when the page becomes executable (gsi_user_patch_text()), and the stub answers them itself, without the kernel:
 * floor(counter * tb_num / tb_den) for CNTVCT/CNTPCT (and their SS forms), tb_freq for CNTFRQ.
 */
#define GSI_UDF_COUNTER         0x0000C000u
#define GSI_UDF_COUNTER_MASK    0xFFFFF000u
#define GSI_COUNTER_VCT         0
#define GSI_COUNTER_PCT         1
#define GSI_COUNTER_FRQ         2

/* PROT_* as Linux has them */
#define GSI_PROT_READ           1
#define GSI_PROT_WRITE          2
#define GSI_PROT_EXEC           4

struct gsi_op {
	uint32_t        kind, prot;
	uint64_t        va, len, off;
};

#define GSI_FILL_OPS            16
#define GSI_LEARN_RING          16
#define GSI_ST_COUNTER          0       /* a read of the timer */
#define GSI_ST_FP16             1       /* half precision, FMLAL (a64fp16.h) */
#define GSI_ST_SIMD             2       /* FCMA, the dot product, RDM, SHA-512, SHA-3 (a64simd.h) */
#define GSI_ST_V80              3       /* LSE's atomics, LRCPC's loads, FJCVTZS (a64v80.h) */
#define GSI_ST_KINDS            4
#define GSI_FLUSH_OPS           64

struct gsi_uthread {
	volatile uint32_t state;        /* GSI_U_*, the futex both wait on */
	uint32_t        trap;           /* GSI_T_* */
	int32_t         signo, code;    /* the signal's, and its si_code */
	int32_t         tid;            /* the Linux thread's */
	volatile uint32_t sleepers;     /* the halves asleep on state (a futex): its change wakes them only if there are */
	uint64_t        addr;           /* si_addr */
	uint64_t        esr;            /* the frame's esr_context, 0 if it had none */
	uint64_t        x[31];
	uint64_t        sp, pc, pstate;
	uint64_t        tpidr;          /* TPIDR_EL0 */
	uint32_t        fpsr, fpcr;
	uint64_t        trap_at;        /* the host's counter (CNTVCT) as the stub wrote the trap: how long the code ran */
	__uint128_t     v[32];
	/* the fills to make before going back, and gsi_uproc.flush_begin as it was when they were read from the tables:
	 * if a flush began since, they are undone (the flush may have run before them) */
	uint64_t        fill_seq;
	uint32_t        nfills, reserved2;
	struct gsi_op   fills[GSI_FILL_OPS];
};

/* the requests to the service thread */
#define GSI_R_FLUSH             1                       /* do ops[] */
#define GSI_R_THREAD            2                       /* start a thread: slot, page_off */
#define GSI_R_EXIT              3                       /* end the process */

struct gsi_uproc {
	volatile uint32_t ready;        /* 1 when the stub is up (a futex) */
	volatile uint32_t req;          /* the kernel's requests, counted (a futex) */
	volatile uint32_t done;         /* the stub's answers, counted (a futex) */
	uint32_t        kind;           /* GSI_R_* */
	volatile uint64_t flush_begin;  /* the flushes the kernel has begun */
	int32_t         tgid;           /* the stub's process */
	uint32_t        slot;           /* GSI_R_THREAD: the thread's */
	uint64_t        page_off;       /* GSI_R_THREAD: its page's place in the memory file */
	int64_t         result;         /* the answer: GSI_R_THREAD, the thread's id or -errno */
	uint64_t        tb_num, tb_den; /* the kernel's time: floor(counter * tb_num / tb_den) (GSI_UDF_COUNTER) */
	uint64_t        tb_freq;        /* and its rate, CNTFRQ's answer */
	uint64_t        svc_entry;      /* the stub's way in for a system call without a signal (GSI_SVC_*), 0 if none */
	uint32_t        nops;
	uint32_t        spin;           /* how long a thread waits for the kernel's answer awake: host counter ticks */
	char            name[16];       /* the Darwin process's (p_comm), the stub's threads' name in Linux: ps, perf */
	/*
	 * The shared cache's half-precision instructions, reads of the timer and svc the stub did, trapped, where they were:
	 * the kernel's to put trampolines in their place (gsi_lse_learn()) -- of those only that ran, for the cache's code
	 * sections have data with the same encodings. A ring any thread writes into, its slot taken by counting learn_n;
	 * the kernel takes each address out (0 left), as a thread of the process traps.
	 */
	volatile uint32_t learn_n;
	uint32_t        reserved3;
	volatile uint64_t learn[GSI_LEARN_RING];
	/* the traps the stub answered by itself, counted (GSI_ST_*; the kernel takes them, boot-arg gsi_trapstat) */
	volatile uint32_t stub_traps[GSI_ST_KINDS];
	struct gsi_op   ops[GSI_FLUSH_OPS];
};

/*
 * A thread's two halves hand each other its state (gsi_uthread.state), and the answer to a trap often comes within
 * microseconds. Asleep on a futex, each hand-over was Linux's wake-up of a thread on another processor, which then
 * left its idle state: two of them a system call. So a half waits for the other awake first, for up to TICKS of the
 * host's counter, and sleeps only after; and the one that changes the state makes the futex's system call only when
 * the other sleeps (sleepers, counted around the futex's wait). Awake is wfe with the word in the exclusive monitor:
 * another processor's store to it ends the wfe at once, and the timer's event stream (Linux's, 10 kHz) otherwise.
 * Not 0 if the word is no longer OLD.
 */
static inline int
gsi_spin_change(volatile uint32_t *word, uint32_t old, uint64_t ticks)
{
	uint64_t start, now;
	uint32_t v;

	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(start) :: "memory");
	for (;;) {
		__asm__ volatile ("ldaxr %w0, [%1]" : "=&r"(v) : "r"(word) : "memory");
		if (v != old) {
			__asm__ volatile ("clrex" ::: "memory");
			return 1;
		}
		__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
		if (now - start >= ticks) {
			__asm__ volatile ("clrex" ::: "memory");
			return 0;
		}
		__asm__ volatile ("wfe" ::: "memory");
	}
}

#endif /* _GSI_USER_H_ */
