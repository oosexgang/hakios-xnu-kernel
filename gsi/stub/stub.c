/*
 * Darwin GSI: the stub (Documentation/gsi-internals.md, osfmk/gsi/gsi_user.h). Every process of the system starts as
 * this program, from the kernel (osfmk/gsi/gsi_user.c: gsi_spawn()), and then runs the process's code -- nothing of it
 * is the stub's but its address space. Freestanding and static, at GSI_STUB_TEXT: no libc, no loader.
 *
 *   darwin-stub CTL-OFFSET          (in hex: the process's page in the memory file, GSI_FD_RAM)
 *
 * The first thread is the service thread: it does what the kernel asks of the process as a whole (gsi_uproc) --
 * starts a thread, takes mappings away (the TLB's invalidation), ends the process. Every other thread is a thread
 * of the process's own: what it does that is the kernel's to answer arrives as a signal (seccomp turns the process's
 * svc into SIGSYS: only the stub's own code may make Linux's system calls), whose handler hands the registers to the
 * kernel through the thread's page, waits for its answer and goes back with what it says. A handler's return is
 * the processor's eret. The shared cache's svc, once the kernel has put trampolines in their place, come without a
 * signal (svc_entry).
 *
 * Not a security boundary yet: the process's code shares its address space with the stub, which it could misuse.
 */
#include <stddef.h>
#include <stdint.h>

#include "gsi_boot.h"
#include "gsi_user.h"
#include "a64simd.h"
#include "a64v80.h"

/* --- Linux (arm64) ---------------------------------------------------------------------------------------- */

#define NR_write                64
#define NR_exit                 93
#define NR_exit_group           94
#define NR_futex                98
#define NR_sigaltstack          132
#define NR_rt_sigaction         134
#define NR_rt_sigprocmask       135
#define NR_getpid               172
#define NR_getppid              173
#define NR_gettid               178
#define NR_prctl                167
#define NR_tgkill               131
#define NR_munmap               215
#define NR_clone                220
#define NR_mmap                 222
#define NR_seccomp              277

#define PROT_READ               1
#define PROT_WRITE              2
#define MAP_SHARED              0x01
#define MAP_PRIVATE             0x02
#define MAP_FIXED               0x10
#define MAP_ANONYMOUS           0x20
#define FUTEX_WAIT              0       /* (shared, not FUTEX_PRIVATE: the kernel waits on the same words) */
#define FUTEX_WAKE              1
#define ENOMEM                  12
#define EINVAL                  22
#define ETIMEDOUT               110

#define SIGILL                  4
#define SIGTRAP                 5
#define SIGBUS                  7
#define SIGFPE                  8
#define SIGSEGV                 11
#define SIGSYS                  31
#define SA_SIGINFO              0x00000004
#define SA_RESTORER             0x04000000
#define SA_ONSTACK              0x08000000
#define SIG_SETMASK             2

#define CLONE_THREADS           (0x100 /* VM */ | 0x200 /* FS */ | 0x400 /* FILES */ | 0x800 /* SIGHAND */ | \
	                         0x10000 /* THREAD */ | 0x40000 /* SYSVSEM */ | 0x100000 /* PARENT_SETTID */ | \
	                         0x200000 /* CHILD_CLEARTID */)

#define PR_SET_NAME             15
#define PR_SET_NO_NEW_PRIVS     38
#define PR_PAC_SET_ENABLED_KEYS 60
#define PR_PAC_KEYS_ALL         0xf     /* APIAKEY, APIBKEY, APDAKEY, APDBKEY */
#define SECCOMP_SET_MODE_FILTER 1
#define SECCOMP_RET_TRAP        0x00030000U
#define SECCOMP_RET_ALLOW       0x7fff0000U
#define SECCOMP_RET_KILL        0x80000000U     /* (the process) */
#define AUDIT_ARCH_AARCH64      0xC00000B7U

/* the signal frame (arch/arm64/include/uapi/asm/sigcontext.h, asm-generic/ucontext.h) */
struct k_sigcontext {
	uint64_t        fault_address;
	uint64_t        regs[31];
	uint64_t        sp, pc, pstate;
	uint8_t         reserved[4096] __attribute__((aligned(16)));
};
struct k_ucontext {
	unsigned long   uc_flags;
	void            *uc_link;
	struct { void *ss_sp; int ss_flags; int pad; size_t ss_size; } uc_stack;
	uint64_t        uc_sigmask;
	uint8_t         unused[1024 / 8 - 8];
	struct k_sigcontext uc_mcontext;
};
struct ctx_head {
	uint32_t        magic, size;
};
#define FPSIMD_MAGIC            0x46508001
#define ESR_MAGIC               0x45535201
#define EXTRA_MAGIC             0x45585401
struct fpsimd_ctx {
	struct ctx_head head;
	uint32_t        fpsr, fpcr;
	__uint128_t     v[32];
};
struct k_siginfo {
	int             si_signo, si_errno, si_code, pad;
	uint64_t        si_addr;
};
struct k_sigaction {
	void            *handler;
	unsigned long   flags;
	void            *restorer;
	uint64_t        mask;
};
struct k_stack {
	void            *sp;
	int             flags, pad;
	size_t          size;
};
struct k_timespec {
	long            sec, nsec;
};

struct sock_filter {
	uint16_t        code;
	uint8_t         jt, jf;
	uint32_t        k;
};
struct sock_fprog {
	unsigned short  len;
	const struct sock_filter *filter;
};
#define BPF_LD_W_ABS            0x20
#define BPF_JEQ_K               0x15
#define BPF_JGE_K               0x35
#define BPF_RET_K               0x06

static long
sys6(long n, long a, long b, long c, long d, long e, long f)
{
	register long x8 __asm__("x8") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;

	__asm__ volatile ("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
	return x0;
}
#define sys(n, a, b, c)         sys6((n), (long)(a), (long)(b), (long)(c), 0, 0, 0)

/* the handlers' return: rt_sigreturn, from the stub's own code (the filter lets nothing else make it) */
void stub_restorer(void);
__asm__ (".text\n.globl stub_restorer\nstub_restorer:\n\tmov x8, #139\n\tsvc #0\n\tbrk #1\n");

/* clone(flags, stack, ptid, 0, ctid): in the new thread fn(arg), on stack; in this one the new thread's id or -errno */
long stub_clone(unsigned long flags, void *stack, int32_t *ptid, int32_t *ctid, void (*fn)(long), long arg);
__asm__ (".text\n.globl stub_clone\nstub_clone:\n"
    "\tmov x10, x4\n\tmov x11, x5\n\tmov x4, x3\n\tmov x3, xzr\n\tmov x8, #220\n\tsvc #0\n"
    "\tcbnz x0, 1f\n\tmov x0, x11\n\tblr x10\n\tmov x0, #111\n\tmov x8, #93\n\tsvc #0\n\tbrk #1\n1:\tret\n");

/*
 * A word of the process's memory read where it may have gone: stub_peek32_load is the one load of the stub whose fault
 * the handler answers itself (stub_peek32_fail: -1). A SIGILL's handler reads the instruction at its pc, and a flush
 * may take that page between the signal and the read: the fault then came with every signal blocked, and Linux ended
 * the process for it ("darwin-launcher: process N (NAME) ended by signal 11", at handler+0x58: rtcreportingd's).
 */
long stub_peek32(const void *addr, uint32_t *out);
extern const char stub_peek32_load[], stub_peek32_fail[];
__asm__ (".text\n.globl stub_peek32\n.globl stub_peek32_load\n.globl stub_peek32_fail\nstub_peek32:\n"
    "stub_peek32_load:\n\tldr w2, [x0]\n\tstr w2, [x1]\n\tmov x0, #0\n\tret\n"
    "stub_peek32_fail:\n\tmov x0, #-1\n\tret\n");

/* --- the stub ------------------------------------------------------------------------------------------- */

static struct gsi_uproc *const ctl = (struct gsi_uproc *)GSI_STUB_CTL;

static struct gsi_uthread *
uthread(uint32_t slot)
{
	return (struct gsi_uthread *)(GSI_STUB_THREADS + slot * GSI_PAGE);
}

/*
 * A system call without a signal (gsi_user.h's GSI_SVC_*): the trampoline in the svc's place comes to svc_entry with
 * x16 its own address, x17 nothing, sp GSI_SVC_FRAME below the thread's, and the thread's x16 and x17 there. The
 * slot from TPIDR_EL0 (none: the trampoline's svc, a SIGSYS); the registers to the thread's page as the handler
 * writes a SIGSYS's, NZCV and the vector registers too; then, on the slot's signal stack, svc_fast(): the kernel's
 * turn, and the TLB's fills. Back, if the kernel left pc and sp where the svc was, by the trampoline: the kernel's
 * x16 and x17 where it takes them, the rest loaded here. Otherwise -- a signal of Darwin's, a sigreturn, a thread's
 * state set -- by a frame: GSI_SIG_FINISH to itself, whose handler loads the registers into it.
 *
 * A signal of the thread's on the way (svc_signal(), from the handler): a kick before the kernel has the trap, or
 * while it has it, is the trap's -- but one that comes once it answered (GSI_U_RESUME), which is the next turn's: then
 * the thread goes back by a kick's trap. From the point it is to go back on, a kick, or a fault of the one store to
 * the thread's stack, ends the way back in the handler, from the thread's page. A fault of the two loads, from the
 * thread's stack and the trampoline, before anything is the kernel's, goes back to the trampoline's svc as it was.
 */
#define UT_X                    40
#define UT_SP                   288
#define UT_PC                   296
#define UT_PSTATE               304
#define UT_FPSR                 320
#define UT_V                    336
_Static_assert(offsetof(struct gsi_uthread, x) == UT_X && offsetof(struct gsi_uthread, sp) == UT_SP &&
    offsetof(struct gsi_uthread, pc) == UT_PC && offsetof(struct gsi_uthread, pstate) == UT_PSTATE &&
    offsetof(struct gsi_uthread, fpsr) == UT_FPSR && offsetof(struct gsi_uthread, fpcr) == UT_FPSR + 4 &&
    offsetof(struct gsi_uthread, v) == UT_V, "svc_entry's offsets are struct gsi_uthread's");
_Static_assert(GSI_STUB_THREADS == 0x7e20000000ULL && GSI_PAGE == 0x4000 && GSI_THREADS_MAX <= 1024 &&
    GSI_STUB_STACKS == 0x7e40000000ULL && GSI_STUB_STACK_SIZE == 0x10000, "svc_entry's arithmetic");
#define SVC_NONE                0
#define SVC_WAIT                1       /* the kernel's turn is on the way, or under way */
#define SVC_BACK                2       /* the kernel answered and the fills are made: the way back */
volatile uint8_t svc_phase[GSI_THREADS_MAX];       /* (svc_entry stores to it too) */
static volatile uint8_t svc_kicked[GSI_THREADS_MAX];
void svc_fast(uint64_t slot);
extern const char svc_entry[], svc_user_load[], svc_call[], svc_ret[], svc_user_store[], svc_end[];
#define STR_(x)                 #x
#define STR(x)                  STR_(x)
__asm__ (".text\n.arch_extension fp\n.arch_extension simd\n.p2align 4\n.globl svc_entry\n.globl svc_user_load\n.globl svc_call\n.globl svc_ret\n"
    ".globl svc_user_store\n.globl svc_end\n"
    "svc_entry:\n"
    /* the slot: TPIDR_EL0's mark (bits 42-47 all set), and the slot + 1 (32-41); no flag changed */
    "\tmrs x17, tpidr_el0\n\tubfx x17, x17, #42, #6\n\tadd x17, x17, #1\n\ttbz x17, #6, 2f\n"
    "\tmrs x17, tpidr_el0\n\tubfx x17, x17, #32, #10\n\tcbz x17, 2f\n\tsub x17, x17, #1\n"
    "\tlsl x17, x17, #14\n\torr x17, x17, #0x7e00000000\n\torr x17, x17, #0x20000000\n"
    "\tstp x0, x1, [x17, #" STR(UT_X) "]\n\tstp x2, x3, [x17, #" STR(UT_X) "+16]\n"
    "svc_user_load:\n"
    "\tldp x0, x1, [sp]\n\tldr x2, [x16, #" STR(GSI_SVC_SITE) "]\n"
    "\tstp x0, x1, [x17, #" STR(UT_X) "+128]\n\tstr x2, [x17, #" STR(UT_PC) "]\n"
    "\tadd x0, sp, #" STR(GSI_SVC_FRAME) "\n\tstr x0, [x17, #" STR(UT_SP) "]\n"
    "\tstp x4, x5, [x17, #" STR(UT_X) "+32]\n\tstp x6, x7, [x17, #" STR(UT_X) "+48]\n"
    "\tstp x8, x9, [x17, #" STR(UT_X) "+64]\n\tstp x10, x11, [x17, #" STR(UT_X) "+80]\n"
    "\tstp x12, x13, [x17, #" STR(UT_X) "+96]\n\tstp x14, x15, [x17, #" STR(UT_X) "+112]\n"
    "\tstp x18, x19, [x17, #" STR(UT_X) "+144]\n\tstp x20, x21, [x17, #" STR(UT_X) "+160]\n"
    "\tstp x22, x23, [x17, #" STR(UT_X) "+176]\n\tstp x24, x25, [x17, #" STR(UT_X) "+192]\n"
    "\tstp x26, x27, [x17, #" STR(UT_X) "+208]\n\tstp x28, x29, [x17, #" STR(UT_X) "+224]\n"
    "\tstr x30, [x17, #" STR(UT_X) "+240]\n"
    "\tmrs x0, nzcv\n\tstr x0, [x17, #" STR(UT_PSTATE) "]\n"
    "\tstp q0, q1, [x17, #" STR(UT_V) "]\n\tstp q2, q3, [x17, #" STR(UT_V) "+32]\n"
    "\tstp q4, q5, [x17, #" STR(UT_V) "+64]\n\tstp q6, q7, [x17, #" STR(UT_V) "+96]\n"
    "\tstp q8, q9, [x17, #" STR(UT_V) "+128]\n\tstp q10, q11, [x17, #" STR(UT_V) "+160]\n"
    "\tstp q12, q13, [x17, #" STR(UT_V) "+192]\n\tstp q14, q15, [x17, #" STR(UT_V) "+224]\n"
    "\tstp q16, q17, [x17, #" STR(UT_V) "+256]\n\tstp q18, q19, [x17, #" STR(UT_V) "+288]\n"
    "\tstp q20, q21, [x17, #" STR(UT_V) "+320]\n\tstp q22, q23, [x17, #" STR(UT_V) "+352]\n"
    "\tstp q24, q25, [x17, #" STR(UT_V) "+384]\n\tstp q26, q27, [x17, #" STR(UT_V) "+416]\n"
    "\tstp q28, q29, [x17, #" STR(UT_V) "+448]\n\tstp q30, q31, [x17, #" STR(UT_V) "+480]\n"
    "\tmrs x0, fpsr\n\tmrs x1, fpcr\n\tstr w0, [x17, #" STR(UT_FPSR) "]\n\tstr w1, [x17, #" STR(UT_FPSR) "+4]\n"
    /* kept through svc_fast(): the page, the trampoline, the thread's sp; the slot's phase; its signal stack */
    "\tmov x19, x17\n\tmov x20, x16\n\tadd x21, sp, #" STR(GSI_SVC_FRAME) "\n"
    "\tand x0, x17, #0xffffff\n\tlsr x0, x0, #14\n"
    "\tadrp x2, svc_phase\n\tadd x2, x2, :lo12:svc_phase\n\tmov w3, #" STR(SVC_WAIT) "\n\tstrb w3, [x2, x0]\n"
    "\tadd x1, x0, #1\n\tlsl x1, x1, #16\n\tmovz x2, #0x7e, lsl #32\n\tmovk x2, #0x4000, lsl #16\n"
    "\tadd x1, x1, x2\n\tmov sp, x1\n"
    "\tb svc_call\n"
    /* (no slot: the trampoline's svc) */
    "2:\tadd x16, x16, #" STR(GSI_SVC_FALLBACK) "\n\tbr x16\n"
    "svc_call:\n"
    "\tbl svc_fast\n"
    "svc_ret:\n"
    "\tand x0, x19, #0xffffff\n\tlsr x0, x0, #14\n"
    "\tadrp x2, svc_phase\n\tadd x2, x2, :lo12:svc_phase\n\tstrb wzr, [x2, x0]\n"
    "\tldp x0, x1, [x19, #" STR(UT_X) "+128]\n"
    "svc_user_store:\n"
    "\tstp x0, x1, [x21, #-" STR(GSI_SVC_FRAME) "]\n"
    "\tldp q0, q1, [x19, #" STR(UT_V) "]\n\tldp q2, q3, [x19, #" STR(UT_V) "+32]\n"
    "\tldp q4, q5, [x19, #" STR(UT_V) "+64]\n\tldp q6, q7, [x19, #" STR(UT_V) "+96]\n"
    "\tldp q8, q9, [x19, #" STR(UT_V) "+128]\n\tldp q10, q11, [x19, #" STR(UT_V) "+160]\n"
    "\tldp q12, q13, [x19, #" STR(UT_V) "+192]\n\tldp q14, q15, [x19, #" STR(UT_V) "+224]\n"
    "\tldp q16, q17, [x19, #" STR(UT_V) "+256]\n\tldp q18, q19, [x19, #" STR(UT_V) "+288]\n"
    "\tldp q20, q21, [x19, #" STR(UT_V) "+320]\n\tldp q22, q23, [x19, #" STR(UT_V) "+352]\n"
    "\tldp q24, q25, [x19, #" STR(UT_V) "+384]\n\tldp q26, q27, [x19, #" STR(UT_V) "+416]\n"
    "\tldp q28, q29, [x19, #" STR(UT_V) "+448]\n\tldp q30, q31, [x19, #" STR(UT_V) "+480]\n"
    "\tldr w0, [x19, #" STR(UT_FPSR) "]\n\tldr w1, [x19, #" STR(UT_FPSR) "+4]\n\tmsr fpsr, x0\n\tmsr fpcr, x1\n"
    "\tldr x0, [x19, #" STR(UT_PSTATE) "]\n\tmsr nzcv, x0\n"
    "\tsub x0, x21, #" STR(GSI_SVC_FRAME) "\n\tmov sp, x0\n"
    "\tadd x16, x20, #" STR(GSI_SVC_TAIL) "\n\tmov x17, x19\n"
    "\tldp x0, x1, [x17, #" STR(UT_X) "]\n\tldp x2, x3, [x17, #" STR(UT_X) "+16]\n"
    "\tldp x4, x5, [x17, #" STR(UT_X) "+32]\n\tldp x6, x7, [x17, #" STR(UT_X) "+48]\n"
    "\tldp x8, x9, [x17, #" STR(UT_X) "+64]\n\tldp x10, x11, [x17, #" STR(UT_X) "+80]\n"
    "\tldp x12, x13, [x17, #" STR(UT_X) "+96]\n\tldp x14, x15, [x17, #" STR(UT_X) "+112]\n"
    "\tldp x18, x19, [x17, #" STR(UT_X) "+144]\n\tldp x20, x21, [x17, #" STR(UT_X) "+160]\n"
    "\tldp x22, x23, [x17, #" STR(UT_X) "+176]\n\tldp x24, x25, [x17, #" STR(UT_X) "+192]\n"
    "\tldp x26, x27, [x17, #" STR(UT_X) "+208]\n\tldp x28, x29, [x17, #" STR(UT_X) "+224]\n"
    "\tldr x30, [x17, #" STR(UT_X) "+240]\n"
    "\tbr x16\n"
    "svc_end:\n");

static size_t
slen(const char *s)
{
	size_t n = 0;

	while (s[n] != 0) {
		n++;
	}
	return n;
}

static void
put_hex(char *p, uint64_t v)
{
	for (int i = 15; i >= 0; i--) {
		p[15 - i] = "0123456789abcdef"[(v >> (4 * i)) & 0xf];
	}
}

/* a line to the kernel's console */
static void
say(const char *what, uint64_t value)
{
	char line[160];
	size_t n = 0;
	const char *head = "darwin-stub: ";

	for (size_t i = 0; head[i] != 0; i++) {
		line[n++] = head[i];
	}
	for (size_t i = 0, l = slen(what); i < l && n < sizeof(line) - 24; i++) {
		line[n++] = what[i];
	}
	line[n++] = ' ';
	line[n++] = '0';
	line[n++] = 'x';
	put_hex(line + n, value);
	n += 16;
	line[n++] = '\n';
	sys(NR_write, GSI_FD_LOG, line, n);
}

/* and the end of the process */
static void __attribute__((noreturn))
die(const char *what, uint64_t value)
{
	say(what, value);
	sys(NR_exit_group, GSI_STUB_EXIT_BAD, 0, 0);
	for (;;) {
	}
}

static void
futex_wait(volatile uint32_t *word, uint32_t old, long secs)
{
	struct k_timespec ts = { secs, 0 };

	sys6(NR_futex, (long)word, FUTEX_WAIT, old, secs != 0 ? (long)&ts : 0, 0, 0);
}

static void
futex_wake(volatile uint32_t *word)
{
	sys(NR_futex, word, FUTEX_WAKE, 0x7fffffff);
}

#include "stubmap.h"

static uint32_t
trap_of(int sig)
{
	switch (sig) {
	case SIGSYS:
		return GSI_T_SVC;
	case SIGSEGV:
	case SIGBUS:
		return GSI_T_FAULT;
	case SIGILL:
		return GSI_T_UNDEF;
	case SIGTRAP:
		return GSI_T_BRK;
	case SIGFPE:
		return GSI_T_FPE;
	default:
		return GSI_T_KICK;
	}
}

/* a trap answered here, of kind GSI_ST_* (gsi_uproc.stub_traps) */
static void
counted(unsigned kind)
{
	__atomic_fetch_add(&ctl->stub_traps[kind], 1, __ATOMIC_RELAXED);
}

/* an instruction the kernel may put a trampoline in the place of, done here: where it is, told (gsi_uproc.learn) */
static void
learn(uint64_t pc)
{
	const uint32_t i = __atomic_fetch_add(&ctl->learn_n, 1, __ATOMIC_RELAXED);

	__atomic_store_n(&ctl->learn[i % GSI_LEARN_RING], pc, __ATOMIC_RELEASE);
}

/*
 * A read of the generic timer, made udf #(0xC000 | kind << 5 | t) by the kernel (GSI_UDF_COUNTER): answered here, as
 * the kernel keeps its time -- floor(counter * tb_num / tb_den), 24 MHz over any host's rate -- and the thread goes on
 * at the next instruction. 1 if it was one.
 */
static int
counter_read(struct k_sigcontext *mc, uint32_t insn)
{
	if ((insn & GSI_UDF_COUNTER_MASK) != GSI_UDF_COUNTER) {
		return 0;
	}
	const uint32_t kind = (insn >> 5) & 0x7f, t = insn & 0x1f;
	uint64_t v;

	if (kind == GSI_COUNTER_FRQ) {
		v = ctl->tb_freq;
	} else if (kind == GSI_COUNTER_VCT || kind == GSI_COUNTER_PCT) {
		const uint64_t n = ctl->tb_num, d = ctl->tb_den;
		uint64_t hw;

		/* (the virtual counter for both: Linux gives EL0 that one; its offset is nothing) */
		__asm__ volatile ("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(hw) :: "memory");
		v = (n == 0 || d == 0 || (n == 1 && d == 1)) ? hw : (hw / d) * n + (hw % d) * n / d;
	} else {
		return 0;
	}
	if (t != 31) {
		mc->regs[t] = v;
	}
	learn(mc->pc);
	counted(GSI_ST_COUNTER);
	mc->pc += 4;
	return 1;
}

/*
 * The atomics of ARMv8.1 and the loads of RCpc on a core without them (ARMv8.0: a Cortex-A53 or A73), done here
 * (a64v80.h): each thread's way back out of a fault of their access while one is being done, else NULL.
 */
static struct a64v80_jump *volatile emu_armed[GSI_THREADS_MAX];

static uint64_t
esr_of(struct k_sigcontext *mc)
{
	for (size_t off = 0; off + sizeof(struct ctx_head) <= sizeof(mc->reserved);) {
		struct ctx_head *h = (struct ctx_head *)(mc->reserved + off);

		if (h->magic == 0 || h->size == 0 || h->magic == EXTRA_MAGIC) {
			break;
		}
		if (h->magic == ESR_MAGIC) {
			return *(uint64_t *)(h + 1);
		}
		off += h->size;
	}
	return 0;
}

static struct fpsimd_ctx *
fpsimd_of(struct k_sigcontext *mc)
{
	for (size_t off = 0; off + sizeof(struct ctx_head) <= sizeof(mc->reserved);) {
		struct ctx_head *h = (struct ctx_head *)(mc->reserved + off);

		if (h->magic == 0 || h->size == 0 || h->magic == EXTRA_MAGIC) {
			break;
		}
		if (h->magic == FPSIMD_MAGIC) {
			return (struct fpsimd_ctx *)h;
		}
		off += h->size;
	}
	return NULL;
}

/* TPIDR_EL0 for the thread's code: the kernel's (the processor's number and cluster), and the slot (GSI_SVC_*) */
static uint64_t
tpidr_for(const struct gsi_uthread *ut, uint32_t slot)
{
	return (ut->tpidr & ~GSI_TPIDR_MINE) | GSI_TPIDR_MAGIC | (uint64_t)(slot + 1) << GSI_TPIDR_SLOT_SHIFT;
}

/*
 * The kernel's turn: the trap written (all but the state), the kernel woken, its answer waited for -- the thread's
 * end, or the registers to go back with -- and the TLB's fills made.
 */
static void
turn(struct gsi_uthread *ut)
{
	uint64_t now;

	/* (when the code stopped, for the kernel's half: how long it waits awake for the next trap, gsi_kspin_adapt()) */
	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
	ut->trap_at = now;
	/* (gsi_spin_change(): the system call only for a kernel's half asleep, which counts itself in sleepers first) */
	__atomic_store_n(&ut->state, GSI_U_TRAP, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&ut->sleepers, __ATOMIC_SEQ_CST) != 0) {
		futex_wake(&ut->state);
	}
	for (;;) {
		uint32_t s = __atomic_load_n(&ut->state, __ATOMIC_ACQUIRE);
		if (s == GSI_U_RESUME) {
			break;
		}
		if (s == GSI_U_EXIT) {
			sys(NR_exit, 0, 0, 0);
		}
		/* (the kernel's thread went off its processor: no answer soon, a wait awake would be for nothing) */
		if (s != GSI_U_BLOCKED && gsi_spin_change(&ut->state, s, ctl->spin)) {
			continue;
		}
		__atomic_fetch_add(&ut->sleepers, 1, __ATOMIC_SEQ_CST);
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		futex_wait(&ut->state, s, 0);
		__atomic_fetch_sub(&ut->sleepers, 1, __ATOMIC_SEQ_CST);
	}

	/* the TLB's fills; undone if a flush began after the kernel read them (it may have run before they were made) */
	const uint32_t nfills = ut->nfills < GSI_FILL_OPS ? ut->nfills : GSI_FILL_OPS;
	for (uint32_t i = 0; i < nfills; i++) {
		apply_map(&ut->fills[i]);
	}
	if (nfills != 0) {
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (__atomic_load_n(&ctl->flush_begin, __ATOMIC_SEQ_CST) != ut->fill_seq) {
			for (uint32_t i = 0; i < nfills; i++) {
				apply_unmap(&ut->fills[i]);
			}
		}
	}
}

/* the registers the kernel gave the thread, into the frame of a signal that goes back to its code */
static void
load_frame(const struct gsi_uthread *ut, struct k_sigcontext *mc, struct fpsimd_ctx *fp, uint32_t slot)
{
	for (int i = 0; i < 31; i++) {
		mc->regs[i] = ut->x[i];
	}
	mc->sp = ut->sp;
	mc->pc = ut->pc;
	/* NZCV the kernel's; the rest Linux's (EL0t), and no branch type left over from where the frame was taken */
	mc->pstate = (mc->pstate & ~(0xF0000000ULL | 0xC00ULL)) | (ut->pstate & 0xF0000000ULL);
	if (fp != NULL) {
		for (int i = 0; i < 32; i++) {
			fp->v[i] = ut->v[i];
		}
		fp->fpsr = ut->fpsr;
		fp->fpcr = ut->fpcr;
	}
	__asm__ volatile ("msr tpidr_el0, %0" :: "r"(tpidr_for(ut, slot)));
}

/* (svc_entry's, on the slot's signal stack, its registers in the thread's page: the comment above svc_entry) */
void
svc_fast(uint64_t slot)
{
	struct gsi_uthread *const ut = uthread((uint32_t)slot);
	const uint64_t pc = ut->pc, sp = ut->sp;

	svc_kicked[slot] = 0;
	ut->trap = GSI_T_SVC;
	ut->signo = SIGSYS;
	ut->code = 0;           /* (a SIGSYS's is SYS_SECCOMP, 1: the kernel counts these apart) */
	ut->addr = pc;
	ut->esr = 0;
	turn(ut);
	svc_phase[slot] = SVC_BACK;
	__asm__ volatile ("msr tpidr_el0, %0" :: "r"(tpidr_for(ut, (uint32_t)slot)) : "memory");
	__atomic_store_n(&ut->state, GSI_U_RUN, __ATOMIC_RELEASE);
	if (svc_kicked[slot] || ut->pc != pc || ut->sp != sp) {
		/* (by a frame: a kick's trap, or the registers loaded into it -- the handler goes back to the thread's code) */
		const int sig = svc_kicked[slot] ? GSI_SIG_KICK : GSI_SIG_FINISH;
		sys(NR_tgkill, ctl->tgid, ut->tid, sig);
		die("the way back by a signal came back: thread, signal", slot << 8 | (uint64_t)sig);
	}
}

/*
 * A signal of the thread's in the stub's code, or GSI_SIG_FINISH: the fast system call's (the comment above
 * svc_entry). 0: done, the handler returns; 1: the frame is the thread's now, the signal a kick of its code; -1: not
 * the fast system call's.
 */
static int
svc_signal(uint32_t slot, int sig, struct k_sigcontext *mc)
{
	struct gsi_uthread *const ut = uthread(slot);
	const uint64_t pc = mc->pc;
	const int fault = sig == SIGSEGV || sig == SIGBUS;

	if (pc < GSI_STUB_TEXT || pc >= GSI_STUB_TEXT_END) {
		return sig == GSI_SIG_FINISH ? 0 : -1;  /* (a finish whose thread went back by a kick's trap first) */
	}
	if (sig != GSI_SIG_KICK && sig != GSI_SIG_FINISH && !fault) {
		return -1;
	}
	/* the way in, before anything is the kernel's: a kick is the trap's on its way; a fault of a load, the svc's */
	if (pc >= (uint64_t)svc_entry && pc <= (uint64_t)svc_call) {
		if (fault && (pc == (uint64_t)svc_user_load || pc == (uint64_t)svc_user_load + 4)) {
			for (int i = 0; i < 4; i++) {
				mc->regs[i] = ut->x[i];
			}
			mc->pc = mc->regs[16] + GSI_SVC_FALLBACK;
			return 0;
		}
		return fault ? -1 : 0;
	}
	const int tail = pc >= (uint64_t)svc_ret && pc < (uint64_t)svc_end;
	if (tail ? (fault && pc != (uint64_t)svc_user_store) : fault) {
		return -1;
	}
	if (!tail) {
		const uint8_t phase = svc_phase[slot];
		if (phase == SVC_WAIT) {
			/* (a kick once the kernel answered is the next turn's: svc_fast() goes back by its trap) */
			if (sig == GSI_SIG_KICK && __atomic_load_n(&ut->state, __ATOMIC_ACQUIRE) == GSI_U_RESUME) {
				svc_kicked[slot] = 1;
			}
			return 0;
		}
		if (phase != SVC_BACK) {
			return sig == GSI_SIG_FINISH ? 0 : -1;
		}
	}
	/* the way back, ended here: from the thread's page, which has what the kernel answered */
	svc_phase[slot] = SVC_NONE;
	load_frame(ut, mc, fpsimd_of(mc), slot);
	__atomic_store_n(&ut->state, GSI_U_RUN, __ATOMIC_RELEASE);
	return sig == GSI_SIG_KICK ? 1 : 0;
}

/*
 * Every signal of a thread of the process's: its exception. On the thread's own signal stack, which says which
 * thread it is (all signals blocked meanwhile: a kick waits for the handler's return).
 */
static void
handler(int sig, struct k_siginfo *si, void *ucv)
{
	struct k_ucontext *uc = ucv;
	struct k_sigcontext *mc = &uc->uc_mcontext;
	const uint64_t here = (uint64_t)__builtin_frame_address(0);

	/* (a fault of stub_peek32()'s load, in a SIGILL's handler, whose mask lets these two through: its answer) */
	if ((sig == SIGSEGV || sig == SIGBUS) && mc->pc == (uint64_t)stub_peek32_load) {
		mc->pc = (uint64_t)stub_peek32_fail;
		return;
	}
	if (here < GSI_STUB_STACKS || here >= GSI_STUB_STACKS + GSI_THREADS_MAX * GSI_STUB_STACK_SIZE) {
		die("a signal of the service thread: signal, pc", ((uint64_t)sig << 56) | mc->pc);
	}
	const uint32_t slot = (uint32_t)((here - GSI_STUB_STACKS) / GSI_STUB_STACK_SIZE);

	/* (a fault of the emulator's access, in a SIGILL's handler: back out of it, the fault the instruction's) */
	struct a64v80_jump *const emu = emu_armed[slot];
	if ((sig == SIGSEGV || sig == SIGBUS) && emu != NULL) {
		emu->fault_sig = sig;
		emu->fault_code = si->si_code;
		emu->fault_addr = si->si_addr;
		emu->fault_esr = esr_of(mc);
		a64v80_unwind(emu, mc->regs, &mc->sp, &mc->pc);
		return;
	}
	/* (the fast system call's, in the stub's code: the comment above svc_entry) */
	if ((sig == GSI_SIG_FINISH || (mc->pc >= GSI_STUB_TEXT && mc->pc < GSI_STUB_TEXT_END)) &&
	    __atomic_load_n(&uthread(slot)->state, __ATOMIC_ACQUIRE) != GSI_U_NEW && svc_signal(slot, sig, mc) == 0) {
		return;
	}
	if (mc->pc >= GSI_STUB_TEXT && mc->pc < GSI_STUB_TEXT_END && sig != GSI_SIG_KICK) {
		die("a fault of the stub's own code at", mc->pc);
	}

	struct a64v80_jump jump;
	int emu_fault = 0;
	if (sig == SIGILL) {
		uint32_t insn;

		if (stub_peek32((const void *)mc->pc, &insn) != 0) {
			return; /* (its page went meanwhile: the instruction again, whose fetch faults now and is filled) */
		}
		if (counter_read(mc, insn)) {
			return;
		}
		/*
		 * (a branch, or LDAR, where the instruction was: the kernel has put a trampoline, or LDAR, in the place of
		 * the shared cache's atomic since it was fetched (gsi/kernel/gsi_lse.c) -- neither traps: run it)
		 */
		if ((insn & 0xfc000000u) == 0x14000000u || (insn & 0x3ffffc00u) == 0x08dffc00u) {
			return;
		}
		emu_armed[slot] = &jump;
		const int r = a64v80_emulate(insn, mc->regs, mc->sp, &mc->pc, &jump);
		emu_armed[slot] = NULL;
		if (r > 0) {
			counted(GSI_ST_V80);
			return;
		}
		/*
		 * (ARMv8.2's half precision and FMLAL, a64fp16.h; FCMA, the dot product, RDM, SHA-512 and SHA-3,
		 * a64simd.h: on the registers of the signal frame, which come back)
		 */
		struct fpsimd_ctx *const f = r == 0 ? fpsimd_of(mc) : NULL;
		if (f != NULL) {
			const struct a64fp_regs fr = {
				.x = mc->regs, .pstate = &mc->pstate, .v = f->v, .fpsr = &f->fpsr, .fpcr = &f->fpcr,
			};
			if (a64fp16_emulate(insn, &fr)) {
				learn(mc->pc);
				counted(GSI_ST_FP16);
				mc->pc += 4;
				return;
			}
			if (a64simd_emulate(insn, &fr)) {
				counted(GSI_ST_SIMD);
				mc->pc += 4;
				return;
			}
		}
		/* (its access faulted: the kernel is given the fault at the instruction, which runs again after it) */
		emu_fault = r < 0;
	}
	struct gsi_uthread *ut = uthread(slot);
	struct fpsimd_ctx *fp = NULL;

	/* (an svc of the shared cache's: the kernel may put a trampoline to svc_entry in its place) */
	if (sig == SIGSYS) {
		learn(mc->pc - 4);
	}
	ut->trap = __atomic_load_n(&ut->state, __ATOMIC_ACQUIRE) == GSI_U_NEW ? GSI_T_START :
	    trap_of(emu_fault ? jump.fault_sig : sig);
	ut->signo = emu_fault ? jump.fault_sig : sig;
	ut->code = emu_fault ? jump.fault_code : si->si_code;
	ut->addr = emu_fault ? jump.fault_addr : si->si_addr;
	ut->esr = 0;
	for (size_t off = 0; off + sizeof(struct ctx_head) <= sizeof(mc->reserved);) {
		struct ctx_head *h = (struct ctx_head *)(mc->reserved + off);

		if (h->magic == 0 || h->size == 0 || h->magic == EXTRA_MAGIC) {
			break;
		}
		if (h->magic == FPSIMD_MAGIC) {
			fp = (struct fpsimd_ctx *)h;
		} else if (h->magic == ESR_MAGIC) {
			ut->esr = *(uint64_t *)(h + 1);
		}
		off += h->size;
	}
	if (emu_fault) {
		ut->esr = jump.fault_esr;
	}
	for (int i = 0; i < 31; i++) {
		ut->x[i] = mc->regs[i];
	}
	ut->sp = mc->sp;
	ut->pc = mc->pc;
	ut->pstate = mc->pstate;
	if (fp != NULL) {
		for (int i = 0; i < 32; i++) {
			ut->v[i] = fp->v[i];
		}
		ut->fpsr = fp->fpsr;
		ut->fpcr = fp->fpcr;
	}

	/* the kernel's turn */
	turn(ut);
	load_frame(ut, mc, fp, slot);
	__atomic_store_n(&ut->state, GSI_U_RUN, __ATOMIC_RELEASE);
}

/* a thread of the process: its signal stack, and the first trap, which waits for its registers */
static void
thread_main(long slot)
{
	struct k_stack ss = { (void *)(GSI_STUB_STACKS + (uint64_t)slot * GSI_STUB_STACK_SIZE), 0, 0, GSI_STUB_STACK_SIZE };
	uint64_t none = 0;

	if (sys(NR_sigaltstack, &ss, 0, 0) != 0) {
		die("sigaltstack failed for thread", (uint64_t)slot);
	}
	sys6(NR_rt_sigprocmask, SIG_SETMASK, (long)&none, 0, 8, 0, 0);
	sys(NR_tgkill, sys(NR_getpid, 0, 0, 0), sys(NR_gettid, 0, 0, 0), GSI_SIG_KICK);
	die("the first trap came back for thread", (uint64_t)slot);
}

static int64_t
start_thread(uint32_t slot, uint64_t page_off)
{
	if (slot >= GSI_THREADS_MAX || (page_off & (GSI_PAGE - 1)) != 0) {
		say("a thread asked for with a bad slot or page: slot, page", (uint64_t)slot << 48 | page_off);
		return -EINVAL;
	}
	struct gsi_uthread *ut = uthread(slot);
	long r = sys6(NR_mmap, (long)ut, GSI_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, GSI_FD_RAM, (long)page_off);
	if (r != (long)ut) {
		say("cannot map a thread's page: error", (uint64_t)r);
		return r < 0 ? r : -EINVAL;
	}
	const uint64_t stack = GSI_STUB_STACKS + slot * GSI_STUB_STACK_SIZE;
	r = sys6(NR_mmap, (long)stack, GSI_STUB_STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (r != (long)stack) {
		say("cannot map a thread's signal stack: error", (uint64_t)r);
		return r < 0 ? r : -EINVAL;
	}
	/* (it starts on the top of its signal stack, which its first signal then goes on below it) */
	r = stub_clone(CLONE_THREADS, (void *)(stack + GSI_STUB_STACK_SIZE), &ut->tid, &ut->tid, thread_main, slot);
	if (r < 0) {
		say("clone refused a thread: error", (uint64_t)r);
	}
	return r;
}

static uint64_t
parse_hex(const char *s)
{
	uint64_t v = 0;

	for (; *s != 0; s++) {
		char c = *s;
		uint64_t d = c >= '0' && c <= '9' ? (uint64_t)(c - '0') : c >= 'a' && c <= 'f' ? (uint64_t)(c - 'a' + 10) :
		    c >= 'A' && c <= 'F' ? (uint64_t)(c - 'A' + 10) : 16;
		if (d == 16) {
			die("a bad argument", 0);
		}
		v = v << 4 | d;
	}
	return v;
}

void stub_main(uint64_t *sp) __attribute__((noreturn));
void
stub_main(uint64_t *sp)
{
	const uint64_t argc = sp[0];
	char **argv = (char **)(sp + 1);

	if (argc < 2) {
		die("no argument", argc);
	}
	const uint64_t off = parse_hex(argv[1]);
	if (sys6(NR_mmap, GSI_STUB_CTL, GSI_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, GSI_FD_RAM, (long)off) !=
	    (long)GSI_STUB_CTL) {
		die("cannot map the process's page at", off);
	}
	const long parent = sys(NR_getppid, 0, 0, 0);

	/* the service thread takes no signal but a fault of its own (which ends the process) */
	uint64_t all = ~0ULL;
	sys6(NR_rt_sigprocmask, SIG_SETMASK, (long)&all, 0, 8, 0, 0);
	static const int sigs[] = { SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, GSI_SIG_KICK, GSI_SIG_FINISH };
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		/* (all blocked in a handler -- a kick waits for its return -- but a SIGILL's, which lets a fault of its
		 * stub_peek32() in) */
		const uint64_t faults = 1ULL << (SIGSEGV - 1) | 1ULL << (SIGBUS - 1);
		struct k_sigaction sa = {
			(void *)handler, SA_SIGINFO | SA_ONSTACK | SA_RESTORER, (void *)stub_restorer,
			sigs[i] == SIGILL ? ~faults : ~0ULL,
		};
		if (sys6(NR_rt_sigaction, sigs[i], (long)&sa, 0, 8, 0, 0) != 0) {
			die("rt_sigaction failed for signal", (uint64_t)sigs[i]);
		}
	}

	/*
	 * Pointer authentication off, as on a core without it. The system's code is arm64e made for one (an ARMv8.2 core,
	 * arch/arm64/tools/pacstrip.c): RETAB is RET in it, BRAA is BR, but PACIBSP, AUTIBSP and the rest of the hint
	 * space are left as they are, NOPs there. On a core with PAuth (ARMv8.3 and later: Snapdragon 8 Gen 1 and after)
	 * Linux gives a process keys of its own and turns them on, so PACIBSP signed the return address and the RET it
	 * was left with went to the signed one: dyld's first return in launchd, "esr 82000007 far 3e4a8100693c10".
	 * With the keys off every PAC instruction gives its pointer back as it is (Linux 5.13 and later; before, or on a
	 * core without PAuth, the call fails and changes nothing: darwin-launcher says which phone that is,
	 * check_phone()). Here, before the process's first instruction, and inherited by the threads the stub starts.
	 */
	(void)sys6(NR_prctl, PR_PAC_SET_ENABLED_KEYS, PR_PAC_KEYS_ALL, 0, 0, 0, 0);

	/* only the stub's own code may make Linux's system calls: every other svc is the process's, and traps */
	static const struct sock_filter f[] = {
		{ BPF_LD_W_ABS, 0, 0, 4 },                              /* seccomp_data.arch */
		{ BPF_JEQ_K, 1, 0, AUDIT_ARCH_AARCH64 },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_KILL },
		{ BPF_LD_W_ABS, 0, 0, 12 },                             /* instruction_pointer, the high word */
		{ BPF_JEQ_K, 1, 0, (uint32_t)(GSI_STUB_TEXT >> 32) },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_TRAP },
		{ BPF_LD_W_ABS, 0, 0, 8 },                              /* the low word */
		{ BPF_JGE_K, 1, 0, (uint32_t)GSI_STUB_TEXT },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_TRAP },
		{ BPF_JGE_K, 0, 1, (uint32_t)GSI_STUB_TEXT_END },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_TRAP },
		{ BPF_RET_K, 0, 0, SECCOMP_RET_ALLOW },
	};
	const struct sock_fprog prog = { sizeof(f) / sizeof(f[0]), f };
	if (sys(NR_prctl, PR_SET_NO_NEW_PRIVS, 1, 0) != 0 || sys(NR_seccomp, SECCOMP_SET_MODE_FILTER, 0, &prog) != 0) {
		die("seccomp refused", 0);
	}

	/* (Linux's name of the thread, which the threads it starts take too: the Darwin process's) */
	if (ctl->name[0] != '\0') {
		ctl->name[sizeof(ctl->name) - 1] = '\0';
		(void)sys(NR_prctl, PR_SET_NAME, ctl->name, 0);
	}
	ctl->tgid = (int32_t)sys(NR_getpid, 0, 0, 0);
	ctl->svc_entry = (uint64_t)svc_entry;
	__atomic_store_n(&ctl->ready, 1, __ATOMIC_RELEASE);
	futex_wake(&ctl->ready);

	/* the service thread: the kernel's requests, one at a time */
	uint32_t served = __atomic_load_n(&ctl->done, __ATOMIC_ACQUIRE);
	for (;;) {
		const uint32_t req = __atomic_load_n(&ctl->req, __ATOMIC_ACQUIRE);
		if (req == served) {
			futex_wait(&ctl->req, served, 1);
			if (sys(NR_getppid, 0, 0, 0) != parent) {
				/* (the launcher is gone: so is the machine) */
				sys(NR_exit_group, 0, 0, 0);
			}
			continue;
		}
		switch (ctl->kind) {
		case GSI_R_FLUSH: {
			const uint32_t n = ctl->nops < GSI_FLUSH_OPS ? ctl->nops : GSI_FLUSH_OPS;
			for (uint32_t i = 0; i < n; i++) {
				if (ctl->ops[i].kind == GSI_OP_UNMAP) {
					apply_unmap(&ctl->ops[i]);
				}
			}
			ctl->result = 0;
			break;
		}
		case GSI_R_THREAD:
			ctl->result = start_thread(ctl->slot, ctl->page_off);
			break;
		case GSI_R_EXIT:
			sys(NR_exit_group, 0, 0, 0);
			break;
		default:
			ctl->result = -EINVAL;
			break;
		}
		served = req;
		__atomic_store_n(&ctl->done, served, __ATOMIC_RELEASE);
		futex_wake(&ctl->done);
	}
}

__asm__ (".text\n.globl _start\n_start:\n\tmov x29, #0\n\tmov x30, #0\n\tmov x0, sp\n\tbl stub_main\n\tbrk #1\n");
