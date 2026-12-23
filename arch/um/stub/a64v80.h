/*
 * Darwin arch/um: the atomics an ARMv8.0 core lacks, done in the process when one traps (the stub's SIGILL, stub.c).
 *
 * The system's code is built for Apple's cores: its atomics are ARMv8.1's (LSE: LDADD, LDCLR, LDEOR, LDSET, LDSMAX,
 * LDSMIN, LDUMAX, LDUMIN, the ST<op> they alias, SWP, CAS, CASP -- some 1.09 million of them in the dyld cache, in
 * libobjc, libdispatch, malloc and CoreFoundation's hot paths) and its acquiring loads RCpc's (ARMv8.3's LDAPR,
 * ARMv8.4's LDAPUR and STLUR). A Cortex-A53, A72 or A73 (the Snapdragon 410 to 835) has none of them: each is an
 * undefined instruction there. Here each is done with the exclusive loads and stores (LDXR/STXR and their acquire
 * and release forms) an ARMv8.0 compiler makes of the same atomics, in the process, and the thread goes on at the
 * next instruction: a signal's cost, not a round trip through the kernel.
 *
 *   LD<op>, ST<op>, SWP      a load-exclusive and store-exclusive loop (A: acquire, L: release)
 *   CAS                      the same with the comparison, the old value given back in Rs
 *   CASP                     a 64-bit pair as one doubleword; a 128-bit one with LDXP and STXP
 *   LDAPR, LDAPUR*           LDAR (stronger: RCsc), sign- or zero-extended as the instruction says
 *   STLUR                    STLR
 *
 * The forms with both A and L end with DMB ISH, as Linux's own atomics on ARMv8.0 do: an LDADDAL orders the accesses
 * before it with those after it, which an LDAXR/STLXR loop alone does not.
 *
 * An access may fault: a page the kernel has not filled yet, or one it gave read-only for copy-on-write. That is the
 * instruction's own fault. The fault's handler calls a64v80_unwind(), which goes back out of a64v80_try() with -1,
 * and the caller hands the fault to the kernel at the instruction, as if the instruction had made it: the kernel
 * fills the page and goes back to the instruction, which traps again and is done.
 *
 * A misaligned LDAPUR or STLUR (ARMv8.4's LSE2 allows one within 16 bytes) is a plain access with a barrier; a
 * misaligned atomic faults, as on an ARMv8.0 core. Anything else is not done here: a64v80_emulate() says 0.
 */
#ifndef A64V80_H
#define A64V80_H

#include <stdint.h>

/* the registers a64v80_try()'s caller keeps (x19 to x30) and its stack, for the way back out of a fault */
struct a64v80_jump {
	uint64_t        regs[12];
	uint64_t        sp;
	/* the fault, for the caller (filled by the fault's handler) */
	uint64_t        fault_addr, fault_esr;
	int             fault_sig, fault_code;
};

/* fn(arg) in a frame a fault can leave: its result, or -1 after a64v80_unwind() */
long a64v80_try(struct a64v80_jump *jump, long (*fn)(void *), void *arg);
extern const char a64v80_try_fail[];
__asm__ (".text\n.globl a64v80_try\n.globl a64v80_try_fail\n.type a64v80_try, %function\na64v80_try:\n"
    "\tstp x19, x20, [x0, #0]\n\tstp x21, x22, [x0, #16]\n\tstp x23, x24, [x0, #32]\n"
    "\tstp x25, x26, [x0, #48]\n\tstp x27, x28, [x0, #64]\n\tstp x29, x30, [x0, #80]\n"
    "\tmov x9, sp\n\tstr x9, [x0, #96]\n"
    "\tstp x29, x30, [sp, #-16]!\n\tmov x29, sp\n\tmov x0, x2\n\tblr x1\n\tldp x29, x30, [sp], #16\n\tret\n"
    "a64v80_try_fail:\n\tmov x0, #-1\n\tret\n");

/* (the handler of a fault taken inside a64v80_try()) the interrupted state made a64v80_try()'s return of -1 */
static inline void
a64v80_unwind(const struct a64v80_jump *jump, uint64_t regs[31], uint64_t *sp, uint64_t *pc)
{
	for (int i = 0; i < 12; i++) {
		regs[19 + i] = jump->regs[i];
	}
	*sp = jump->sp;
	*pc = (uint64_t)a64v80_try_fail;
}

enum {
	A64V80_LDOP = 1,        /* op: 0 ADD, 1 CLR, 2 EOR, 3 SET, 4 SMAX, 5 SMIN, 6 UMAX, 7 UMIN; 8 SWP */
	A64V80_CAS,
	A64V80_CASP,
	A64V80_LOAD,            /* LDAPR, LDAPUR* */
	A64V80_STORE,           /* STLUR */
};
#define A64V80_SWP      8

struct a64v80_op {
	uint64_t        addr;
	uint64_t        s, s2;          /* Rs (and Rs+1): the operand, or what CAS expects */
	uint64_t        t, t2;          /* Rt (and Rt+1): what CAS stores, or STLUR's value */
	uint64_t        old, old2;      /* the memory's value before */
	unsigned        kind, op, size; /* size: log2 of the bytes (CASP: of one register's) */
	int             acquire, release;
};

#define A64V80_MINMAX(T, ST, a, b, op) \
	((op) == 4 ? ((ST)(a) > (ST)(b) ? (a) : (b)) : (op) == 5 ? ((ST)(a) < (ST)(b) ? (a) : (b)) : \
	 (op) == 6 ? ((a) > (b) ? (a) : (b)) : ((a) < (b) ? (a) : (b)))

#define A64V80_SIZED(T, ST)                                                                                            \
	do {                                                                                                           \
		T *const p = (T *)o->addr;                                                                             \
		switch (o->kind) {                                                                                     \
		case A64V80_LDOP: {                                                                                    \
			const T v = (T)o->s;                                                                           \
			T old;                                                                                         \
			switch (o->op) {                                                                               \
			case 0: old = __atomic_fetch_add(p, v, order); break;                                          \
			case 1: old = __atomic_fetch_and(p, (T)~v, order); break;                                      \
			case 2: old = __atomic_fetch_xor(p, v, order); break;                                          \
			case 3: old = __atomic_fetch_or(p, v, order); break;                                           \
			case A64V80_SWP: old = __atomic_exchange_n(p, v, order); break;                                \
			default:                                                                                       \
				old = __atomic_load_n(p, __ATOMIC_RELAXED);                                            \
				while (!__atomic_compare_exchange_n(p, &old, (T)A64V80_MINMAX(T, ST, old, v, o->op),   \
				    1, order, fail)) {                                                                 \
				}                                                                                      \
				break;                                                                                 \
			}                                                                                              \
			o->old = old;                                                                                  \
			break;                                                                                         \
		}                                                                                                      \
		case A64V80_CAS: {                                                                                     \
			T expected = (T)o->s;                                                                          \
			(void)__atomic_compare_exchange_n(p, &expected, (T)o->t, 0, order, fail);                      \
			o->old = expected;                                                                             \
			break;                                                                                         \
		}                                                                                                      \
		case A64V80_LOAD:                                                                                      \
			if ((o->addr & (sizeof(T) - 1)) == 0) {                                                        \
				o->old = __atomic_load_n(p, __ATOMIC_ACQUIRE);                                         \
			} else {                                                                                       \
				T v = 0;                                                                               \
				for (unsigned i = 0; i < sizeof(T); i++) {                                             \
					v |= (T)((T)((volatile uint8_t *)p)[i] << (8 * i));                            \
				}                                                                                      \
				__atomic_thread_fence(__ATOMIC_ACQUIRE);                                               \
				o->old = v;                                                                            \
			}                                                                                              \
			break;                                                                                         \
		case A64V80_STORE:                                                                                     \
			if ((o->addr & (sizeof(T) - 1)) == 0) {                                                        \
				__atomic_store_n(p, (T)o->t, __ATOMIC_RELEASE);                                        \
			} else {                                                                                       \
				__atomic_thread_fence(__ATOMIC_RELEASE);                                               \
				for (unsigned i = 0; i < sizeof(T); i++) {                                             \
					((volatile uint8_t *)p)[i] = (uint8_t)(o->t >> (8 * i));                       \
				}                                                                                      \
			}                                                                                              \
			break;                                                                                         \
		}                                                                                                      \
	} while (0)

/* CASP of two X registers: the pair's 16 bytes read and, equal or not, written by one LDXP/STXP (a pair read alone is
 * not single-copy atomic: the store that succeeds is what says it was) */
#define A64V80_CASP128(LD, ST)                                                                                         \
	__asm__ volatile ("1:\t" LD " %0, %1, [%3]\n\tcmp %0, %4\n\tccmp %1, %5, #0, eq\n\tb.ne 2f\n"                 \
	    "\t" ST " %w2, %6, %7, [%3]\n\tcbnz %w2, 1b\n\tb 3f\n"                                                    \
	    "2:\t" ST " %w2, %0, %1, [%3]\n\tcbnz %w2, 1b\n3:\n"                                                      \
	    : "=&r"(lo), "=&r"(hi), "=&r"(status)                                                                     \
	    : "r"(o->addr), "r"(o->s), "r"(o->s2), "r"(o->t), "r"(o->t2) : "memory", "cc")

static inline __attribute__((always_inline)) void
a64v80_body(struct a64v80_op *o, const int order, const int fail)
{
	if (o->kind == A64V80_CASP) {
		if (o->size == 2) {
			uint64_t expected = (uint32_t)o->s | o->s2 << 32;
			(void)__atomic_compare_exchange_n((uint64_t *)o->addr, &expected, (uint32_t)o->t | o->t2 << 32, 0,
			    order, fail);
			o->old = (uint32_t)expected;
			o->old2 = expected >> 32;
		} else {
			uint64_t lo, hi;
			uint32_t status;

			if (order == __ATOMIC_RELAXED) {
				A64V80_CASP128("ldxp", "stxp");
			} else if (order == __ATOMIC_ACQUIRE) {
				A64V80_CASP128("ldaxp", "stxp");
			} else if (order == __ATOMIC_RELEASE) {
				A64V80_CASP128("ldxp", "stlxp");
			} else {
				A64V80_CASP128("ldaxp", "stlxp");
			}
			o->old = lo;
			o->old2 = hi;
		}
		return;
	}
	switch (o->size) {
	case 0: A64V80_SIZED(uint8_t, int8_t); break;
	case 1: A64V80_SIZED(uint16_t, int16_t); break;
	case 2: A64V80_SIZED(uint32_t, int32_t); break;
	default: A64V80_SIZED(uint64_t, int64_t); break;
	}
}

/* (the memory orders must be constants for the compiler to make the instruction of each: one function an order) */
#define A64V80_ORDER(name, order, fail, fence)                                                                         \
	static long                                                                                                    \
	name(void *o)                                                                                                  \
	{                                                                                                              \
		a64v80_body((struct a64v80_op *)o, order, fail);                                                       \
		if (fence) {                                                                                           \
			__atomic_thread_fence(__ATOMIC_SEQ_CST);                                                       \
		}                                                                                                      \
		return 0;                                                                                              \
	}
A64V80_ORDER(a64v80_relaxed, __ATOMIC_RELAXED, __ATOMIC_RELAXED, 0)
A64V80_ORDER(a64v80_acquire, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE, 0)
A64V80_ORDER(a64v80_release, __ATOMIC_RELEASE, __ATOMIC_RELAXED, 0)
A64V80_ORDER(a64v80_acq_rel, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE, 1)

static inline uint64_t
a64v80_x(const uint64_t regs[31], unsigned n)
{
	return n == 31 ? 0 : regs[n];
}

static inline void
a64v80_set_x(uint64_t regs[31], unsigned n, uint64_t v)
{
	if (n != 31) {
		regs[n] = v;
	}
}

/* what the instruction is (0: none of these); the registers' values read into o */
static inline unsigned
a64v80_decode(uint32_t insn, const uint64_t regs[31], uint64_t sp, struct a64v80_op *o)
{
	const unsigned rt = insn & 31, rn = (insn >> 5) & 31, rs = (insn >> 16) & 31;

	o->addr = rn == 31 ? sp : regs[rn];
	o->size = insn >> 30;
	o->s = a64v80_x(regs, rs);
	o->t = a64v80_x(regs, rt);
	if ((insn & 0x3ffffc00) == 0x38bfc000) {
		/* LDAPR: size 111000 101 11111 1100 00 Rn Rt */
		o->kind = A64V80_LOAD;
		o->op = 0;
		o->acquire = 1;
		o->release = 0;
		return o->kind;
	}
	if ((insn & 0x3f200c00) == 0x38200000) {
		/* LD<op>, SWP: size 111 0 00 A R 1 Rs o3 opc 00 Rn Rt */
		const unsigned o3 = (insn >> 15) & 1, opc = (insn >> 12) & 7;

		if (o3 && opc != 0) {
			return 0;       /* (LDAPR is above; the rest: LD64B and others, not ARMv8.1's) */
		}
		o->kind = A64V80_LDOP;
		o->op = o3 ? A64V80_SWP : opc;
		o->acquire = (insn >> 23) & 1;
		o->release = (insn >> 22) & 1;
		return o->kind;
	}
	if ((insn & 0x3fa07c00) == 0x08a07c00) {
		/* CAS: size 001000 1 L 1 Rs o0 11111 Rn Rt */
		o->kind = A64V80_CAS;
		o->acquire = (insn >> 22) & 1;
		o->release = (insn >> 15) & 1;
		return o->kind;
	}
	if ((insn & 0xbfa07c00) == 0x08207c00) {
		/* CASP: 0 sz 001000 0 L 1 Rs o0 11111 Rn Rt, Rs and Rt even */
		if ((rs & 1) || (rt & 1)) {
			return 0;
		}
		o->kind = A64V80_CASP;
		o->size = 2 + ((insn >> 30) & 1);
		o->s2 = a64v80_x(regs, rs + 1);
		o->t2 = a64v80_x(regs, rt + 1);
		o->acquire = (insn >> 22) & 1;
		o->release = (insn >> 15) & 1;
		return o->kind;
	}
	if ((insn & 0x3f200c00) == 0x19000000) {
		/* LDAPUR*, STLUR: size 011001 opc 0 imm9 00 Rn Rt */
		const unsigned opc = (insn >> 22) & 3;
		const int64_t imm = (int64_t)((uint64_t)insn << 43) >> 55;

		if ((o->size == 2 && opc == 3) || (o->size == 3 && opc >= 2)) {
			return 0;
		}
		o->addr += (uint64_t)imm;
		o->kind = opc == 0 ? A64V80_STORE : A64V80_LOAD;
		o->op = opc;
		o->acquire = opc != 0;
		o->release = opc == 0;
		return o->kind;
	}
	return 0;
}

/*
 * The instruction insn, with the thread's registers (sp: its stack pointer, for a base of 31). 1: done, the registers
 * and *pc (the next instruction) its; 0: not one of these, nothing changed; -1: its access faulted, nothing changed
 * (jump's fault_* as the fault's handler filled them).
 */
static inline int
a64v80_emulate(uint32_t insn, uint64_t regs[31], uint64_t sp, uint64_t *pc, struct a64v80_jump *jump)
{
	struct a64v80_op o = { 0 };

	if (a64v80_decode(insn, regs, sp, &o) == 0) {
		return 0;
	}
	long (*const fn)(void *) = o.acquire && o.release ? a64v80_acq_rel : o.acquire ? a64v80_acquire :
	    o.release ? a64v80_release : a64v80_relaxed;
	if (a64v80_try(jump, fn, &o) != 0) {
		return -1;
	}

	const unsigned rt = insn & 31, rs = (insn >> 16) & 31;
	switch (o.kind) {
	case A64V80_LDOP:
		a64v80_set_x(regs, rt, o.old);
		break;
	case A64V80_CAS:
		a64v80_set_x(regs, rs, o.old);
		break;
	case A64V80_CASP:
		a64v80_set_x(regs, rs, o.old);
		a64v80_set_x(regs, rs + 1, o.old2);
		break;
	case A64V80_LOAD: {
		uint64_t v = o.old;
		const unsigned bits = 8u << o.size;

		if (o.op >= 2) {
			/* LDAPURS*: sign-extended, to 64 bits (opc 10) or to 32 (opc 11) */
			v = (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits));
			if (o.op == 3) {
				v = (uint32_t)v;
			}
		}
		a64v80_set_x(regs, rt, v);
		break;
	}
	default:
		break;
	}
	*pc += 4;
	return 1;
}

#endif /* A64V80_H */
