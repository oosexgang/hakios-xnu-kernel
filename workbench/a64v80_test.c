/*
 * The atomics an ARMv8.0 core lacks, as the stub does them (arch/um/stub/a64v80.h), compiled as they are. Built for
 * aarch64 and run under qemu-aarch64 twice: with -cpu cortex-a53, an ARMv8.0 core, where every LSE and RCpc
 * instruction the test runs is an undefined instruction and the test's SIGILL handler hands it to the emulator as the
 * stub's does (a fault of its access unwound, given to a stand-in of the kernel that maps the page, the instruction run
 * again); and with -cpu max, where the processor runs them itself. The same expectations hold for both: what the
 * processor does is the test of the model the expectations come from. The emulator is also called directly, without a
 * trap, and compared with the same model.
 *
 *   a64v80_test SCENARIO            one scenario a process
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "../arch/um/stub/a64v80.h"

#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS   (1 << 8)
#endif

static int failures;
#define CHECK(cond, ...)                                                                                               \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			if (failures++ < 20) {                                                                         \
				printf("  FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);                               \
				printf(__VA_ARGS__);                                                                   \
				printf("\n");                                                                          \
			}                                                                                              \
		}                                                                                                      \
	} while (0)

/* ---- the trap, as the stub takes it ------------------------------------------------------------------------------ */

static __thread struct a64v80_jump *volatile armed;
static volatile long traps, emulated, fault_traps, plain_faults;
static volatile uint64_t last_fault_esr;
static uint8_t *volatile resolvable;     /* the pages the stand-in kernel maps when they fault */
static size_t resolvable_len;

static uint64_t
esr_of(ucontext_t *uc)
{
	uint8_t *p = (uint8_t *)uc->uc_mcontext.__reserved;

	for (size_t off = 0; off + 8 <= sizeof(uc->uc_mcontext.__reserved);) {
		const uint32_t magic = *(uint32_t *)(p + off), size = *(uint32_t *)(p + off + 4);

		if (magic == 0 || size == 0) {
			break;
		}
		if (magic == 0x45535201) {
			return *(uint64_t *)(p + off + 8);
		}
		off += size;
	}
	return 0;
}

/* the kernel's part: the page made what the access needs */
static void
resolve(uint64_t addr)
{
	if (resolvable == NULL || addr < (uint64_t)resolvable || addr >= (uint64_t)resolvable + resolvable_len) {
		printf("  FAIL a fault at %#llx the test did not expect\n", (unsigned long long)addr);
		_exit(1);
	}
	mprotect((void *)(addr & ~0xfffull), 4096, PROT_READ | PROT_WRITE);
}

static void
on_fault(int sig, siginfo_t *si, void *ucv)
{
	ucontext_t *uc = ucv;
	struct a64v80_jump *jump = armed;

	if (jump != NULL) {
		/* the emulator's access: the instruction's fault */
		jump->fault_sig = sig;
		jump->fault_code = si->si_code;
		jump->fault_addr = (uint64_t)si->si_addr;
		jump->fault_esr = esr_of(uc);
		a64v80_unwind(jump, (uint64_t *)uc->uc_mcontext.regs, (uint64_t *)&uc->uc_mcontext.sp,
		    (uint64_t *)&uc->uc_mcontext.pc);
		return;
	}
	/* the processor's own (-cpu max) */
	__atomic_fetch_add(&plain_faults, 1, __ATOMIC_RELAXED);
	resolve((uint64_t)si->si_addr);
}

static void
on_ill(int sig, siginfo_t *si, void *ucv)
{
	ucontext_t *uc = ucv;
	struct a64v80_jump jump;
	(void)sig;
	(void)si;

	__atomic_fetch_add(&traps, 1, __ATOMIC_RELAXED);
	const uint32_t insn = *(uint32_t *)uc->uc_mcontext.pc;
	armed = &jump;
	const int r = a64v80_emulate(insn, (uint64_t *)uc->uc_mcontext.regs, uc->uc_mcontext.sp,
	    (uint64_t *)&uc->uc_mcontext.pc, &jump);
	armed = NULL;
	if (r > 0) {
		__atomic_fetch_add(&emulated, 1, __ATOMIC_RELAXED);
		return;
	}
	if (r < 0) {
		/* the kernel's round: the fault at the instruction, which is run again */
		__atomic_fetch_add(&fault_traps, 1, __ATOMIC_RELAXED);
		last_fault_esr = jump.fault_esr;
		resolve(jump.fault_addr);
		return;
	}
	printf("  FAIL an instruction the emulator does not do: %08x\n", insn);
	_exit(1);
}

static void
install(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_ill;
	sa.sa_flags = SA_SIGINFO;
	sigfillset(&sa.sa_mask);
	sigdelset(&sa.sa_mask, SIGSEGV);
	sigdelset(&sa.sa_mask, SIGBUS);
	sigaction(SIGILL, &sa, NULL);
	sa.sa_sigaction = on_fault;
	sigfillset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
}

static int
has_lse(void)
{
	return (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0;
}

/* ---- one instruction, run with x0 to x7 from and to regs --------------------------------------------------------- */

struct regs {
	uint64_t x[8];
};

/* code: x8 the registers; insn between their load and their store */
static uint32_t *
code_for(uint32_t insn, int on_stack)
{
	uint32_t *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	unsigned n = 0;

	if (code == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	code[n++] = 0xa9400500;                 /* ldp x0, x1, [x8] */
	code[n++] = 0xa9410d02;                 /* ldp x2, x3, [x8, #16] */
	code[n++] = 0xa9421504;                 /* ldp x4, x5, [x8, #32] */
	code[n++] = 0xa9431d06;                 /* ldp x6, x7, [x8, #48] */
	if (on_stack) {
		code[n++] = 0xd10083ff;         /* sub sp, sp, #32 */
		code[n++] = 0xf90003e0;         /* str x0, [sp] (the memory's value) */
	}
	code[n++] = insn;
	if (on_stack) {
		code[n++] = 0xf94003e0;         /* ldr x0, [sp] */
		code[n++] = 0x910083ff;         /* add sp, sp, #32 */
	}
	code[n++] = 0xa9000500;                 /* stp x0, x1, [x8] */
	code[n++] = 0xa9010d02;                 /* stp x2, x3, [x8, #16] */
	code[n++] = 0xa9021504;                 /* stp x4, x5, [x8, #32] */
	code[n++] = 0xa9031d06;                 /* stp x6, x7, [x8, #48] */
	code[n++] = 0xd65f03c0;                 /* ret */
	__builtin___clear_cache((char *)code, (char *)(code + n));
	return code;
}

static void
call(uint32_t *code, struct regs *r)
{
	register uint64_t x8 __asm__("x8") = (uint64_t)r;

	__asm__ volatile ("blr %1" : "+r"(x8) : "r"(code)
	    : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
	    "x17", "x30", "memory", "cc");
}

/* (one page of code for every instruction run alone: the instruction's word written into it each time) */
static void
run(uint32_t insn, struct regs *r)
{
	static uint32_t *code;

	if (code == NULL) {
		code = code_for(0xd503201f, 0);
	}
	code[4] = insn;
	__builtin___clear_cache((char *)(code + 4), (char *)(code + 5));
	call(code, r);
}

/* the same instruction, done by the emulator directly: x0 to x7 and the rest zero */
static int
emulate_direct(uint32_t insn, struct regs *r)
{
	uint64_t regs[31] = { 0 }, pc = 0x1000;
	struct a64v80_jump jump;

	memcpy(regs, r->x, sizeof(r->x));
	const int res = a64v80_emulate(insn, regs, 0, &pc, &jump);
	if (res == 1) {
		memcpy(r->x, regs, sizeof(r->x));
		CHECK(pc == 0x1004, "pc %#llx after %08x", (unsigned long long)pc, insn);
	}
	return res;
}

/* ---- the encodings ----------------------------------------------------------------------------------------------- */

static uint32_t
ldop(unsigned size, unsigned a, unsigned r, unsigned rs, unsigned op, unsigned rn, unsigned rt)
{
	const unsigned o3 = op == A64V80_SWP, opc = op == A64V80_SWP ? 0 : op;

	return size << 30 | 0x38200000 | a << 23 | r << 22 | rs << 16 | o3 << 15 | opc << 12 | rn << 5 | rt;
}

static uint32_t
cas(unsigned size, unsigned l, unsigned o0, unsigned rs, unsigned rn, unsigned rt)
{
	return size << 30 | 0x08a07c00 | l << 22 | rs << 16 | o0 << 15 | rn << 5 | rt;
}

static uint32_t
casp(unsigned sz, unsigned l, unsigned o0, unsigned rs, unsigned rn, unsigned rt)
{
	return sz << 30 | 0x08207c00 | l << 22 | rs << 16 | o0 << 15 | rn << 5 | rt;
}

static uint32_t
ldapr(unsigned size, unsigned rn, unsigned rt)
{
	return size << 30 | 0x38bfc000 | rn << 5 | rt;
}

static uint32_t
rcpc2(unsigned size, unsigned opc, int imm, unsigned rn, unsigned rt)
{
	return size << 30 | 0x19000000 | opc << 22 | ((unsigned)imm & 0x1ff) << 12 | rn << 5 | rt;
}

/* ---- the model --------------------------------------------------------------------------------------------------- */

static uint64_t
mask_of(unsigned size)
{
	return size == 3 ? ~0ull : (1ull << (8 << size)) - 1;
}

static int64_t
sext(uint64_t v, unsigned size)
{
	const unsigned bits = 8u << size;
	return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

static uint64_t
model_op(unsigned op, unsigned size, uint64_t mem, uint64_t s)
{
	const uint64_t m = mask_of(size);

	s &= m;
	switch (op) {
	case 0: return (mem + s) & m;
	case 1: return mem & ~s & m;
	case 2: return (mem ^ s) & m;
	case 3: return (mem | s) & m;
	case 4: return sext(mem, size) > sext(s, size) ? mem : s;
	case 5: return sext(mem, size) < sext(s, size) ? mem : s;
	case 6: return mem > s ? mem : s;
	case 7: return mem < s ? mem : s;
	default: return s;              /* SWP */
	}
}

static const uint64_t values[] = {
	0, 1, 2, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff,
	0x100000000ull, 0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull, 0x0123456789abcdefull,
	0xfedcba9876543210ull, 0xdeadbeefcafef00dull,
};
#define NVALUES (sizeof(values) / sizeof(values[0]))

static uint8_t memory[128] __attribute__((aligned(64)));
#define AT      32      /* where the access is; the bytes around it are watched */

static void
fill_memory(uint64_t v, unsigned bytes)
{
	memset(memory, 0x5a, sizeof(memory));
	memcpy(memory + AT, &v, bytes);
}

static int
memory_around_untouched(unsigned bytes)
{
	for (unsigned i = 0; i < sizeof(memory); i++) {
		if ((i < AT || i >= AT + bytes) && memory[i] != 0x5a) {
			return 0;
		}
	}
	return 1;
}

static uint64_t
memory_value(unsigned bytes)
{
	uint64_t v = 0;

	memcpy(&v, memory + AT, bytes);
	return v;
}

/* ---- the scenarios ----------------------------------------------------------------------------------------------- */

/* every LD<op>, ST<op>, SWP and CAS: each size, order and operation over the values, by the processor (or its trap) and
 * by the emulator directly */
static void
scenario_model(void)
{
	long runs = 0;

	for (unsigned size = 0; size < 4; size++) {
		const unsigned bytes = 1u << size;
		const uint64_t m = mask_of(size);

		for (unsigned order = 0; order < 4; order++) {
			const unsigned a = order >> 1, r = order & 1;

			for (unsigned op = 0; op <= A64V80_SWP; op++) {
				for (unsigned i = 0; i < NVALUES; i++) {
					for (unsigned j = 0; j < NVALUES; j += 3) {
						const uint64_t mem = values[i] & m, s = values[j];
						const uint64_t want = model_op(op, size, mem, s);

						for (int direct = 0; direct < 2; direct++) {
							/* ldaddal w1, w2, [x0] and the rest; then the ST form (rt 31) */
							for (unsigned rt = 2; rt != 32; rt = rt == 2 ? 31 : 32) {
								const uint32_t insn = ldop(size, rt == 31 ? 0 : a, r, 1, op, 0, rt);
								struct regs x = { { (uint64_t)(memory + AT), s, 0xabababababababab } };

								fill_memory(mem, bytes);
								if (direct) {
									CHECK(emulate_direct(insn, &x) == 1, "%08x", insn);
								} else {
									run(insn, &x);
								}
								runs++;
								CHECK(memory_value(bytes) == want && memory_around_untouched(bytes),
								    "%08x mem %#llx s %#llx: memory %#llx, %#llx wanted", insn,
								    (unsigned long long)mem, (unsigned long long)s,
								    (unsigned long long)memory_value(bytes), (unsigned long long)want);
								CHECK(x.x[2] == (rt == 31 ? 0xabababababababab : mem),
								    "%08x: rt %#llx, %#llx wanted", insn, (unsigned long long)x.x[2],
								    (unsigned long long)mem);
								CHECK(x.x[1] == s && x.x[0] == (uint64_t)(memory + AT), "%08x: rs or rn changed",
								    insn);
							}
						}
					}
				}
			}
			/* CAS: equal (the store) and not */
			for (unsigned i = 0; i < NVALUES; i++) {
				for (unsigned j = 0; j < NVALUES; j += 2) {
					const uint64_t mem = values[i] & m;

					for (int equal = 0; equal < 2; equal++) {
						const uint64_t expect = equal ? values[i] | ~m : values[j];
						const uint64_t store = values[(i + j + 1) % NVALUES];
						const int stored = (expect & m) == mem;
						const uint32_t insn = cas(size, a, r, 1, 0, 2);

						for (int direct = 0; direct < 2; direct++) {
							struct regs x = { { (uint64_t)(memory + AT), expect, store } };

							fill_memory(mem, bytes);
							if (direct) {
								CHECK(emulate_direct(insn, &x) == 1, "%08x", insn);
							} else {
								run(insn, &x);
							}
							runs++;
							CHECK(memory_value(bytes) == (stored ? store & m : mem) &&
							    memory_around_untouched(bytes), "%08x mem %#llx expect %#llx store %#llx: %#llx",
							    insn, (unsigned long long)mem, (unsigned long long)expect,
							    (unsigned long long)store, (unsigned long long)memory_value(bytes));
							CHECK(x.x[1] == mem && x.x[2] == store, "%08x: rs %#llx rt %#llx", insn,
							    (unsigned long long)x.x[1], (unsigned long long)x.x[2]);
						}
					}
				}
			}
		}
	}
	printf("  %ld instructions, %ld trapped, %ld emulated (%s)\n", runs, traps, emulated,
	    has_lse() ? "the processor has LSE" : "an ARMv8.0 processor");
	/* (the run under cortex-a53 must have trapped: else it tested the processor twice) */
	CHECK(has_lse() ? traps == 0 : traps == runs / 2 && emulated == traps, "traps %ld of %ld", traps, runs / 2);
}

/* CASP (both sizes), LDAPR, LDAPUR*, STLUR */
static void
scenario_pairs_and_rcpc(void)
{
	for (unsigned sz = 0; sz < 2; sz++) {
		const unsigned bytes = 4u << sz;
		const uint64_t m = mask_of(2 + sz);

		for (unsigned order = 0; order < 4; order++) {
			for (unsigned i = 0; i < NVALUES; i++) {
				for (int equal = 0; equal < 2; equal++) {
					const uint64_t lo = values[i] & m, hi = values[NVALUES - 1 - i] & m;
					/* casp x2, x3, x4, x5, [x0] */
					const uint32_t insn = casp(sz, order >> 1, order & 1, 2, 0, 4);
					const uint64_t elo = equal ? lo | ~m : lo ^ 1, ehi = hi;

					for (int direct = 0; direct < 2; direct++) {
						struct regs x = { { (uint64_t)(memory + AT), 0, elo, ehi, 0x1111111122222222,
							0x3333333344444444 } };

						memset(memory, 0x5a, sizeof(memory));
						memcpy(memory + AT, &lo, bytes);
						memcpy(memory + AT + bytes, &hi, bytes);
						if (direct) {
							CHECK(emulate_direct(insn, &x) == 1, "%08x", insn);
						} else {
							run(insn, &x);
						}
						uint64_t nlo = 0, nhi = 0;
						memcpy(&nlo, memory + AT, bytes);
						memcpy(&nhi, memory + AT + bytes, bytes);
						const int stored = (elo & m) == lo && (ehi & m) == hi;
						CHECK(nlo == (stored ? 0x1111111122222222ull & m : lo) &&
						    nhi == (stored ? 0x3333333344444444ull & m : hi) && memory_around_untouched(2 * bytes),
						    "%08x: memory %#llx %#llx", insn, (unsigned long long)nlo, (unsigned long long)nhi);
						CHECK(x.x[2] == lo && x.x[3] == hi, "%08x: rs %#llx %#llx", insn,
						    (unsigned long long)x.x[2], (unsigned long long)x.x[3]);
					}
				}
			}
		}
	}

	/* LDAPR, every size */
	for (unsigned size = 0; size < 4; size++) {
		for (unsigned i = 0; i < NVALUES; i++) {
			for (int direct = 0; direct < 2; direct++) {
				struct regs x = { { (uint64_t)(memory + AT), 0, 0xabababababababab } };
				const uint32_t insn = ldapr(size, 0, 2);

				fill_memory(values[i], 8);
				if (direct) {
					CHECK(emulate_direct(insn, &x) == 1, "%08x", insn);
				} else {
					run(insn, &x);
				}
				CHECK(x.x[2] == (values[i] & mask_of(size)), "%08x: %#llx", insn, (unsigned long long)x.x[2]);
			}
		}
	}

	/* LDAPUR, LDAPURS (to 64 and 32 bits), STLUR: each size and offset, aligned or not */
	/* (misaligned within 16 bytes: where ARMv8.4's LSE2 allows it, which -cpu max has) */
	static const int offsets[] = { -32, -16, 0, 1, 3, 8, 17 };
	for (unsigned size = 0; size < 4; size++) {
		for (unsigned opc = 0; opc < 4; opc++) {
			if ((size == 2 && opc == 3) || (size == 3 && opc >= 2)) {
				continue;
			}
			for (unsigned k = 0; k < sizeof(offsets) / sizeof(offsets[0]); k++) {
				for (unsigned i = 0; i < NVALUES; i += 2) {
					const int off = offsets[k];
					const uint32_t insn = rcpc2(size, opc, off, 0, 2);
					const uint64_t v = values[i], m = mask_of(size);

					for (int direct = 0; direct < 2; direct++) {
						struct regs x = { { (uint64_t)(memory + AT), 0, opc == 0 ? v : 0xabababababababab } };

						memset(memory, 0x5a, sizeof(memory));
						memcpy(memory + AT + off, &v, 1u << size);
						if (direct) {
							CHECK(emulate_direct(insn, &x) == 1, "%08x", insn);
						} else {
							run(insn, &x);
						}
						uint64_t got = 0;
						memcpy(&got, memory + AT + off, 1u << size);
						if (opc == 0) {
							CHECK(got == (v & m), "%08x: stored %#llx", insn, (unsigned long long)got);
						} else {
							uint64_t want = v & m;
							if (opc >= 2) {
								want = (uint64_t)sext(want, size);
								if (opc == 3) {
									want = (uint32_t)want;
								}
							}
							CHECK(x.x[2] == want, "%08x off %d: %#llx, %#llx wanted", insn, off,
							    (unsigned long long)x.x[2], (unsigned long long)want);
						}
					}
				}
			}
		}
	}
}

/* XZR as the operand, SP as the base, the result in the operand's register */
static void
scenario_registers(void)
{
	/* ldaddal x1, x2, [sp], the memory's value from x0 and back (str and ldr around it) */
	struct regs x = { { 0x10, 5, 0x55 } };
	uint32_t *code = code_for(ldop(3, 1, 1, 1, 0, 31, 2), 1);
	call(code, &x);
	CHECK(x.x[0] == 0x15 && x.x[2] == 0x10, "sp base: memory %#llx rt %#llx", (unsigned long long)x.x[0],
	    (unsigned long long)x.x[2]);
	munmap(code, 4096);

	/* casal x1, x1, [sp]: rs and rt the same register, the old value in it */
	code = code_for(cas(3, 1, 1, 1, 31, 1), 1);
	x = (struct regs) { { 7, 7 } };
	call(code, &x);
	CHECK(x.x[0] == 7 && x.x[1] == 7, "cas rs=rt: %#llx %#llx", (unsigned long long)x.x[0],
	    (unsigned long long)x.x[1]);
	munmap(code, 4096);

	/* ldadd xzr (the operand zero): the old value read, nothing changed; swp xzr: zero stored */
	x = (struct regs) { { (uint64_t)(memory + AT), 0, 0 } };
	fill_memory(0x1234, 8);
	run(ldop(3, 0, 0, 31, 0, 0, 2), &x);
	CHECK(x.x[2] == 0x1234 && memory_value(8) == 0x1234, "ldadd xzr: %#llx", (unsigned long long)x.x[2]);
	run(ldop(3, 1, 1, 31, A64V80_SWP, 0, 2), &x);
	CHECK(x.x[2] == 0x1234 && memory_value(8) == 0, "swpal xzr: %#llx %#llx", (unsigned long long)x.x[2],
	    (unsigned long long)memory_value(8));

	/* a W register's result clears the upper half */
	x = (struct regs) { { (uint64_t)(memory + AT), 1, ~0ull } };
	fill_memory(0xffffffff, 4);
	run(ldop(2, 0, 0, 1, 0, 0, 2), &x);
	CHECK(x.x[2] == 0xffffffff && memory_value(4) == 0, "ldadd w: %#llx", (unsigned long long)x.x[2]);
}

/* an access to a page not mapped, then to one read-only: the fault is the instruction's, and after the page is made
 * what it needs the instruction is done */
static void
scenario_faults(void)
{
	uint8_t *pages = mmap(NULL, 3 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	resolvable = pages;
	resolvable_len = 3 * 4096;
	mprotect(pages + 4096, 4096, PROT_READ | PROT_WRITE);
	*(uint64_t *)(pages + 4096) = 40;
	mprotect(pages + 4096, 4096, PROT_READ);

	/* ldaddal x1, x2, [x0] on the page not mapped */
	struct regs x = { { (uint64_t)pages, 2, 0 } };
	run(ldop(3, 1, 1, 1, 0, 0, 2), &x);
	CHECK(x.x[2] == 0 && *(uint64_t *)pages == 2, "unmapped: rt %#llx memory %#llx", (unsigned long long)x.x[2],
	    (unsigned long long)*(uint64_t *)pages);

	/* casal on the read-only one: read, then the store's fault */
	x = (struct regs) { { (uint64_t)(pages + 4096), 40, 41 } };
	last_fault_esr = 0;
	run(cas(3, 1, 1, 1, 0, 2), &x);
	CHECK(x.x[1] == 40 && *(uint64_t *)(pages + 4096) == 41, "read-only: rs %#llx memory %#llx",
	    (unsigned long long)x.x[1], (unsigned long long)*(uint64_t *)(pages + 4096));
	if (!has_lse()) {
		CHECK(fault_traps == 2 && plain_faults == 0, "%ld faults of the emulator's, %ld of the processor's",
		    fault_traps, plain_faults);
		/* (the store's: a write, WnR, where the fault's state says) */
		CHECK(last_fault_esr == 0 || (last_fault_esr & (1 << 6)) != 0, "esr %#llx",
		    (unsigned long long)last_fault_esr);
	} else {
		CHECK(fault_traps == 0 && plain_faults == 2, "%ld faults of the emulator's, %ld of the processor's",
		    fault_traps, plain_faults);
	}

	/* casp on the third, not mapped */
	x = (struct regs) { { (uint64_t)(pages + 8192), 0, 0, 0, 5, 6 } };
	run(casp(1, 1, 1, 2, 0, 4), &x);
	CHECK(((uint64_t *)(pages + 8192))[0] == 5 && ((uint64_t *)(pages + 8192))[1] == 6, "casp unmapped");
	printf("  %ld faults of the emulator's, %ld of the processor's\n", fault_traps, plain_faults);
	resolvable = NULL;
	munmap(pages, 3 * 4096);
}

/* four threads at once on the same words: nothing lost */
#define THREADS         4
#define ROUNDS          3000
static uint64_t counter64 __attribute__((aligned(16)));
static uint32_t counter32;
static uint64_t pair[2] __attribute__((aligned(16)));
static uint32_t *code_add, *code_cas, *code_casp;

static void *
worker(void *arg)
{
	(void)arg;
	for (int i = 0; i < ROUNDS; i++) {
		struct regs x = { { (uint64_t)&counter64, 1 } };
		call(code_add, &x);

		for (;;) {
			const uint32_t seen = __atomic_load_n(&counter32, __ATOMIC_RELAXED);
			x = (struct regs) { { (uint64_t)&counter32, seen, seen + 1 } };
			call(code_cas, &x);
			if ((uint32_t)x.x[1] == seen) {
				break;
			}
		}
		for (;;) {
			const uint64_t lo = __atomic_load_n(&pair[0], __ATOMIC_RELAXED);
			const uint64_t hi = __atomic_load_n(&pair[1], __ATOMIC_RELAXED);
			x = (struct regs) { { (uint64_t)pair, 0, lo, hi, lo + 1, hi + 2 } };
			call(code_casp, &x);
			if (x.x[2] == lo && x.x[3] == hi) {
				break;
			}
		}
	}
	return NULL;
}

static void
scenario_threads(void)
{
	pthread_t t[THREADS];

	code_add = code_for(ldop(3, 1, 1, 1, 0, 0, 2), 0);
	code_cas = code_for(cas(2, 1, 1, 1, 0, 2), 0);
	code_casp = code_for(casp(1, 1, 1, 2, 0, 4), 0);
	for (int i = 0; i < THREADS; i++) {
		pthread_create(&t[i], NULL, worker, NULL);
	}
	for (int i = 0; i < THREADS; i++) {
		pthread_join(t[i], NULL);
	}
	CHECK(counter64 == THREADS * ROUNDS, "ldaddal: %llu", (unsigned long long)counter64);
	CHECK(counter32 == THREADS * ROUNDS, "casal: %u", counter32);
	CHECK(pair[0] == THREADS * ROUNDS && pair[1] == 2 * THREADS * ROUNDS, "caspal: %llu %llu",
	    (unsigned long long)pair[0], (unsigned long long)pair[1]);
	printf("  %ld traps from %d threads\n", traps, THREADS);
}

/* what is not one of these is left alone: 0, the registers and the memory as they were */
static void
scenario_others(void)
{
	static const uint32_t others[] = {
		0xc85f7c02,     /* ldxr x2, [x0] */
		0xc8dffc02,     /* ldar x2, [x0] */
		0xc801fc02,     /* stlxr w1, x2, [x0] */
		0xd503201f,     /* nop */
		0x00000000,     /* udf #0 */
		0xf8211002 | 1u << 15,  /* ld<op> with o3 1 and opc 001: not ARMv8.1's */
		0xf8bfc002 & ~(1u << 23), /* LDAPR's encoding without A */
		0x48207c02 | 1u << 16,  /* casp x1, ...: an odd rs */
		0x48207c01,     /* casp with an odd rt */
		0x99c00002,     /* ldapursw's size with opc 11 */
		0xd9800002,     /* 64-bit with opc 10 */
	};
	for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		struct regs x = { { (uint64_t)(memory + AT), 1, 2, 3, 4, 5 } }, before = x;

		fill_memory(0x77, 8);
		CHECK(emulate_direct(others[i], &x) == 0, "%08x taken", others[i]);
		CHECK(memcmp(&x, &before, sizeof(x)) == 0 && memory_value(8) == 0x77 && memory_around_untouched(8),
		    "%08x changed something", others[i]);
	}
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "model", scenario_model },
	{ "pairs_and_rcpc", scenario_pairs_and_rcpc },
	{ "registers", scenario_registers },
	{ "faults", scenario_faults },
	{ "threads", scenario_threads },
	{ "others", scenario_others },
};

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	install();
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].fn();
			printf("%s %s\n", failures ? "FAIL" : "ok  ", argv[1]);
			return failures != 0;
		}
	}
	printf("no scenario %s\n", argv[1]);
	return 2;
}
