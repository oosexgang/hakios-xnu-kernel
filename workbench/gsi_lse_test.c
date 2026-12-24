/*
 * The trampolines the kernel puts in place of an ARMv8.0 core's missing atomics (gsi/kernel/gsi_lse.h): LSE's CAS,
 * CASP, LD<op>, ST<op> and SWP, and LRCPC2's LDAPUR, LDAPURS* and STLUR, as load- and store-exclusive loops. Built for
 * aarch64 and run under qemu-aarch64 twice: with -cpu cortex-a53, an ARMv8.0 core, where a trampoline must run without
 * a trap (any SIGILL fails the test); and with -cpu max, where the processor also runs each instruction itself. Both
 * against a model of the instructions written from the architecture: with -cpu max, what the processor does is the
 * test of the model.
 *
 * Each run is one instruction with every register given (31, sp, NZCV): the code around it sees all of them as they
 * were but what the instruction writes, the memory as it was but what the instruction stores, and the stack as it was
 * but the trampoline's frame below the red zone -- the red zone itself (Darwin's 128 bytes below sp) untouched.
 *
 *   gsi_lse_test SCENARIO           one scenario a process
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
#include <unistd.h>

#include "../gsi/kernel/gsi_lse.h"

#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS   (1 << 8)
#endif
#ifndef HWCAP_ILRCPC
#define HWCAP_ILRCPC    (1 << 26)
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

static void
on_ill(int sig, siginfo_t *si, void *uc)
{
	(void)sig;
	(void)uc;
	printf("  FAIL: SIGILL at %p: a trampoline ran an instruction this core lacks\n", si->si_addr);
	_exit(1);
}

/* ---- one instruction, with every register given ------------------------------------------------------------------ */

struct state {
	uint64_t x[31];         /* 0 */
	uint64_t sp;            /* 248 */
	uint64_t nzcv;          /* 256 */
	uint64_t host_sp;       /* 264 */
	uint64_t host_tpidr;    /* 272 */
};

#define PAGE            16384
#define SITE            128             /* the instruction's word in the page */
#define TRAMP           2048            /* the trampoline's */
static uint32_t *code;

static uint32_t ldp_x0(unsigned a, unsigned b, int off) { return 0xa9400000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | a; }
static uint32_t stp_x0(unsigned a, unsigned b, int off) { return 0xa9000000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | a; }
static uint32_t stp_sp(unsigned a, unsigned b, int off) { return 0xa9000000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static uint32_t ldp_sp(unsigned a, unsigned b, int off) { return 0xa9400000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static uint32_t ldr_x0(unsigned t, int off) { return 0xf9400000u | (uint32_t)(off / 8) << 10 | t; }
static uint32_t str_x0(unsigned t, int off) { return 0xf9000000u | (uint32_t)(off / 8) << 10 | t; }

/*
 * The page: the host's registers kept, TPIDR_EL0 the state's address, sp and NZCV and x0 to x30 the state's; the
 * instruction (or the branch to its trampoline); x0 and x1 put below the red zone and the trampoline's frame, the
 * state's address taken back, everything stored; the host's put back.
 */
static void
make_code(void)
{
	unsigned n = 0;

	code = mmap(NULL, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (code == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	code[n++] = 0xd10183ff;                         /* sub sp, sp, #96 */
	for (unsigned r = 19; r < 31; r += 2) {
		code[n++] = stp_sp(r, r + 1, 8 * (int)(r - 19));
	}
	code[n++] = 0xd53bd041;                         /* mrs x1, tpidr_el0 */
	code[n++] = str_x0(1, 272);
	code[n++] = 0xd51bd040;                         /* msr tpidr_el0, x0 */
	code[n++] = 0x910003e1;                         /* mov x1, sp */
	code[n++] = str_x0(1, 264);
	code[n++] = ldr_x0(1, 248);
	code[n++] = 0x9100003f;                         /* mov sp, x1 */
	code[n++] = ldr_x0(1, 256);
	code[n++] = 0xd51b4201;                         /* msr nzcv, x1 */
	for (unsigned r = 2; r < 30; r += 2) {
		code[n++] = ldp_x0(r, r + 1, 8 * (int)r);
	}
	code[n++] = ldr_x0(30, 240);
	code[n++] = ldp_x0(0, 1, 0);
	while (n < SITE) {
		code[n++] = 0xd503201f;                 /* (nop) */
	}
	code[n++] = 0xd503201f;                         /* the instruction */
	code[n++] = stp_sp(0, 1, -256);
	code[n++] = 0xd53bd040;                         /* mrs x0, tpidr_el0 */
	for (unsigned r = 2; r < 30; r += 2) {
		code[n++] = stp_x0(r, r + 1, 8 * (int)r);
	}
	code[n++] = str_x0(30, 240);
	code[n++] = ldp_sp(2, 3, -256);
	code[n++] = stp_x0(2, 3, 0);
	code[n++] = 0xd53b4201;                         /* mrs x1, nzcv */
	code[n++] = str_x0(1, 256);
	code[n++] = 0x910003e1;                         /* mov x1, sp */
	code[n++] = str_x0(1, 248);
	code[n++] = ldr_x0(1, 264);
	code[n++] = 0x9100003f;                         /* mov sp, x1 */
	code[n++] = ldr_x0(1, 272);
	code[n++] = 0xd51bd041;                         /* msr tpidr_el0, x1 */
	for (unsigned r = 19; r < 31; r += 2) {
		code[n++] = ldp_sp(r, r + 1, 8 * (int)(r - 19));
	}
	code[n++] = 0x910183ff;                         /* add sp, sp, #96 */
	code[n++] = 0xd65f03c0;                         /* ret */
}

static void
call(struct state *s)
{
	register uint64_t x0 __asm__("x0") = (uint64_t)s;

	__asm__ volatile ("blr %1" : "+r"(x0) : "r"(code)
	    : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
	    "x17", "x18", "x30", "memory", "cc");
}

/* insn itself at the site; false if the trampoline is none (insn is not one it does, or out of reach) */
static void
place_native(uint32_t insn)
{
	code[SITE] = insn;
	__builtin___clear_cache((char *)code, (char *)code + PAGE);
}

static unsigned
place_trampoline(uint32_t insn)
{
	uint32_t w[GSI_LSE_WORDS];
	const uint64_t site = (uint64_t)&code[SITE], at = (uint64_t)&code[TRAMP];
	const unsigned n = gsi_lse_tramp(insn, site, at, w);

	if (n == 0) {
		return 0;
	}
	memset(&code[TRAMP], 0, 4 * GSI_LSE_WORDS);
	memcpy(&code[TRAMP], w, 4 * n);
	code[SITE] = gsi_lse_b(site, at);
	__builtin___clear_cache((char *)code, (char *)code + PAGE);
	return n;
}

/* ---- the memory: the access's bytes, its neighbours watched; the stack, its red zone watched ----------------------- */

static uint8_t memory[256] __attribute__((aligned(64)));
static uint8_t stack[4096] __attribute__((aligned(64)));
#define AT              64              /* where an access through a register is */
#define TOP             2048            /* sp's place in stack[] */
#define PATTERN         0x5a
/* (Darwin's red zone, and the most a trampoline may keep below it -- the test's own, not the header's) */
#define RED_ZONE        128
#define FRAME_MOST      48

static uint64_t
mask_of(unsigned size)
{
	return size == 3 ? ~0ull : (1ull << (8 << size)) - 1;
}

static int64_t
sext(uint64_t v, unsigned bits)
{
	return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

static uint64_t
load(const uint8_t *p, unsigned bytes)
{
	uint64_t v = 0;

	memcpy(&v, p, bytes);
	return v;
}

static void
store(uint8_t *p, uint64_t v, unsigned bytes)
{
	memcpy(p, &v, bytes);
}

/* (the model's LD<op>: 0 ADD, 1 CLR, 2 EOR, 3 SET, 4 SMAX, 5 SMIN, 6 UMAX, 7 UMIN, 8 SWP) */
static uint64_t
model_op(unsigned op, unsigned size, uint64_t mem, uint64_t s)
{
	const uint64_t m = mask_of(size);
	const unsigned bits = 8u << size;

	s &= m;
	switch (op) {
	case 0: return (mem + s) & m;
	case 1: return mem & ~s & m;
	case 2: return (mem ^ s) & m;
	case 3: return (mem | s) & m;
	case 4: return sext(mem, bits) > sext(s, bits) ? mem : s;
	case 5: return sext(mem, bits) < sext(s, bits) ? mem : s;
	case 6: return mem > s ? mem : s;
	case 7: return mem < s ? mem : s;
	default: return s;
	}
}

static uint64_t
reg(const struct state *s, unsigned r)
{
	return r == 31 ? 0 : s->x[r];
}

static void
set(struct state *s, unsigned r, uint64_t v)
{
	if (r != 31) {
		s->x[r] = v;
	}
}

/* what insn does to the state and the memory at p (an LSE instruction, or LRCPC2's) */
static void
model(uint32_t insn, struct state *s, uint8_t *p)
{
	const unsigned size = insn >> 30, rs = (insn >> 16) & 31, rt = insn & 31, bytes = 1u << size;
	const uint64_t m = mask_of(size), old = load(p, bytes);

	if ((insn & 0xbfa07c00) == 0x08207c00) {                                /* CASP: a pair of w or of x */
		const unsigned half = 4u << ((insn >> 30) & 1);
		const uint64_t hm = half == 8 ? ~0ull : 0xffffffffull, old0 = load(p, half), old1 = load(p + half, half);
		if (old0 == (reg(s, rs) & hm) && old1 == (reg(s, rs + 1) & hm)) {
			store(p, reg(s, rt) & hm, half);
			store(p + half, reg(s, rt + 1) & hm, half);
		}
		set(s, rs, old0);
		set(s, rs + 1, old1);
	} else if ((insn & 0x3fa07c00) == 0x08a07c00) {                         /* CAS */
		if (old == (reg(s, rs) & m)) {
			store(p, reg(s, rt) & m, bytes);
		}
		set(s, rs, old);
	} else if ((insn & 0x3f200c00) == 0x38200000) {                         /* LD<op>, SWP */
		const unsigned op = ((insn >> 15) & 1) ? 8 : (insn >> 12) & 7;
		store(p, model_op(op, size, old, reg(s, rs)), bytes);
		set(s, rt, old);
	} else {                                                                /* LDAPUR*, STLUR */
		const unsigned opc = (insn >> 22) & 3, bits = 8u << size;
		if (opc == 0) {
			store(p, reg(s, rt) & m, bytes);
		} else if (opc == 1) {
			set(s, rt, old);
		} else if (opc == 2) {
			set(s, rt, (uint64_t)sext(old, bits));
		} else {
			set(s, rt, (uint64_t)sext(old, bits) & 0xffffffffu);
		}
	}
}

static const uint64_t values[] = {
	0, 1, 2, 0x7f, 0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff,
	0x100000000ull, 0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull, 0x0123456789abcdefull,
	0xfedcba9876543210ull, 0xdeadbeefcafef00dull,
};
#define NVALUES (sizeof(values) / sizeof(values[0]))

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t
rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

static uint64_t
value(void)
{
	return rnd() % 3 ? values[rnd() % NVALUES] : rnd();
}

/* a register: often one of those the trampolines take for themselves (x16, x17, x9), sometimes 31 */
static unsigned
reg_choice(void)
{
	static const uint8_t near[] = { 16, 17, 9, 10, 31 };

	return rnd() % 3 == 0 ? near[rnd() % sizeof(near)] : (unsigned)(rnd() % 32);
}

/* ---- one run: the instruction (natively or by its trampoline) against the model ----------------------------------- */

static int has_lse, has_lrcpc2;
static long ran, ran_native, refused;

/* where the access goes, given the base register's value: in memory[] (a register) or stack[] (sp) */
static uint8_t *
target(unsigned n, int64_t imm)
{
	return n == 31 ? &stack[TOP + imm] : &memory[AT];
}

/* (the memory a CASP of x registers reads beyond its first 8 bytes) */
static uint64_t mem_hi;

static void
fill(const struct state *s, unsigned n, int64_t imm, uint64_t mem, unsigned bytes)
{
	(void)s;
	memset(memory, PATTERN, sizeof(memory));
	memset(stack, PATTERN, sizeof(stack));
	store(target(n, imm), mem, bytes < 8 ? bytes : 8);
	if (bytes > 8) {
		store(target(n, imm) + 8, mem_hi, bytes - 8);
	}
}

/* the bytes insn accesses: its size's, or a CASP's pair */
static unsigned
access_bytes(uint32_t insn)
{
	return (insn & 0xbfa07c00) == 0x08207c00 ? 8u << ((insn >> 30) & 1) : 1u << (insn >> 30);
}

/* the bytes the run may change, beyond the access's: the trampoline's frame and the harness's x0, x1, below sp */
static int
may_change(size_t i)
{
	return (i >= TOP - 256 && i < TOP - 240) || (i >= TOP - RED_ZONE - FRAME_MOST && i < TOP - RED_ZONE);
}

static void
compare(uint32_t insn, const char *how, const struct state *got, const struct state *want, unsigned n, int64_t imm,
    const uint8_t *want_access, unsigned bytes)
{
	const uint8_t *at = target(n, imm);

	for (unsigned r = 0; r < 31; r++) {
		CHECK(got->x[r] == want->x[r], "%s %08x: x%u %#llx, not %#llx", how, insn, r, (unsigned long long)got->x[r],
		    (unsigned long long)want->x[r]);
	}
	CHECK(got->sp == want->sp, "%s %08x: sp %#llx, not %#llx", how, insn, (unsigned long long)got->sp,
	    (unsigned long long)want->sp);
	CHECK(got->nzcv == want->nzcv, "%s %08x: nzcv %#llx, not %#llx", how, insn, (unsigned long long)got->nzcv,
	    (unsigned long long)want->nzcv);
	CHECK(memcmp(at, want_access, bytes) == 0, "%s %08x: memory %#llx, not %#llx", how, insn,
	    (unsigned long long)load(at, bytes), (unsigned long long)load(want_access, bytes));
	for (size_t i = 0; i < sizeof(memory); i++) {
		if (n == 31 || i < AT || i >= AT + bytes) {
			CHECK(memory[i] == PATTERN, "%s %08x: memory[%zu] changed", how, insn, i);
		}
	}
	for (size_t i = 0; i < sizeof(stack); i++) {
		const int access = n == 31 && &stack[i] >= at && &stack[i] < at + bytes;
		if (!access && !may_change(i)) {
			CHECK(stack[i] == PATTERN, "%s %08x: stack[sp%+ld] changed%s", how, insn, (long)i - TOP,
			    i >= TOP - RED_ZONE && i < TOP ? " (the red zone)" : "");
		}
	}
}

/* insn run from state s with mem at its access: by its trampoline, and natively where the processor has it */
static void
check(uint32_t insn, const struct state *s, uint64_t mem, int64_t imm)
{
	const unsigned n = (insn >> 5) & 31, bytes = access_bytes(insn);
	const int kind = gsi_lse_kind(insn);
	struct state want = *s, got;
	uint8_t want_access[16];

	/* the model's */
	fill(s, n, imm, mem, bytes);
	model(insn, &want, target(n, imm));
	memcpy(want_access, target(n, imm), bytes);

	if ((kind == GSI_LSE_ATOMIC && has_lse) || (kind == GSI_LSE_RCPC2 && has_lrcpc2)) {
		got = *s;
		fill(s, n, imm, mem, bytes);
		place_native(insn);
		call(&got);
		compare(insn, "native", &got, &want, n, imm, want_access, bytes);
		ran_native++;
	}
	got = *s;
	fill(s, n, imm, mem, bytes);
	if (place_trampoline(insn) == 0) {
		refused++;
		return;
	}
	call(&got);
	compare(insn, "trampoline", &got, &want, n, imm, want_access, bytes);
	ran++;
}

/* a state of random registers, sp at stack[TOP], the base register (if not sp) at the access */
static void
draw(struct state *s, unsigned n, int64_t imm)
{
	for (unsigned r = 0; r < 31; r++) {
		s->x[r] = value();
	}
	s->nzcv = (rnd() & 0xf) << 28;
	s->sp = (uint64_t)&stack[TOP];
	if (n != 31) {
		s->x[n] = (uint64_t)&memory[AT] - (uint64_t)imm;
	}
}

/* ---- the scenarios ----------------------------------------------------------------------------------------------- */

/* every LD<op>, ST<op> and SWP: each size, order and operation, registers of every kind */
static void
scenario_ldop(void)
{
	for (int i = 0; i < 40000; i++) {
		const unsigned size = rnd() % 4, a = rnd() % 2, r = rnd() % 2, op = rnd() % 9;
		const unsigned s = reg_choice(), n = reg_choice(), t = reg_choice();
		const uint32_t insn = 0x38200000u | size << 30 | a << 23 | r << 22 | s << 16 |
		    (op == 8 ? 1u << 15 : op << 12) | n << 5 | t;
		struct state st;

		draw(&st, n, 0);
		check(insn, &st, value(), 0);
	}
	printf("  %ld runs by trampoline, %ld natively, %ld refused\n", ran, ran_native, refused);
	CHECK(ran == 40000 && refused == 0, "every LD<op> and SWP has its trampoline");
}

/* every CAS: each size and order, the comparison equal half the time */
static void
scenario_cas(void)
{
	long equal = 0;

	for (int i = 0; i < 40000; i++) {
		const unsigned size = rnd() % 4, l = rnd() % 2, o0 = rnd() % 2;
		const unsigned s = reg_choice(), n = reg_choice(), t = reg_choice();
		const uint32_t insn = 0x08a07c00u | size << 30 | l << 22 | s << 16 | o0 << 15 | n << 5 | t;
		struct state st;
		uint64_t mem = value();

		draw(&st, n, 0);
		if (rnd() % 2 && s != 31) {
			/* (the memory as the comparison's register has it, its bits beyond the size other) */
			mem = st.x[s];
			equal++;
		}
		check(insn, &st, mem, 0);
	}
	printf("  %ld runs by trampoline (%ld meant equal), %ld natively, %ld refused\n", ran, equal, ran_native, refused);
	CHECK(ran == 40000 && refused == 0, "every CAS has its trampoline");
}

/* every CASP: each size and order, even registers (x30's pair has xzr), the pair equal a third of the time and one
 * half of it another third */
static void
scenario_casp(void)
{
	long equal = 0, half = 0;

	for (int i = 0; i < 40000; i++) {
		const unsigned sz = rnd() % 2, l = rnd() % 2, o0 = rnd() % 2;
		const unsigned s = reg_choice() & ~1u, n = reg_choice(), t = reg_choice() & ~1u;
		const uint32_t insn = 0x08207c00u | sz << 30 | l << 22 | s << 16 | o0 << 15 | n << 5 | t;
		struct state st;
		uint64_t mem = value();
		const unsigned way = rnd() % 3;

		draw(&st, n, 0);
		mem_hi = value();
		if (way != 0) {
			/* (the memory as the comparison's pair has it -- its high bits beyond a w other -- or one half so) */
			const uint64_t lo = reg(&st, s), hi = reg(&st, s + 1);
			if (sz) {
				mem = way == 1 || rnd() % 2 ? lo : mem;
				mem_hi = way == 1 || mem != lo ? hi : mem_hi;
			} else {
				const uint64_t want = (lo & 0xffffffffull) | hi << 32;
				mem = way == 1 ? want : rnd() % 2 ? (want & 0xffffffffull) | (mem & ~0xffffffffull) :
				    (want & ~0xffffffffull) | (mem & 0xffffffffull);
			}
			equal += way == 1;
			half += way == 2;
		}
		check(insn, &st, mem, 0);
	}
	printf("  %ld runs by trampoline (%ld meant equal, %ld a half), %ld natively, %ld refused\n", ran, equal, half,
	    ran_native, refused);
	CHECK(ran == 40000 && refused == 0, "every CASP of even registers has its trampoline");
	/* (an odd register: unallocated, and none) */
	uint32_t w[GSI_LSE_WORDS];
	CHECK(gsi_lse_tramp(0x48217c82, 0x1000, 0x2000, w) == 0, "CASP of x1");
	CHECK(gsi_lse_tramp(0x48207c83, 0x1000, 0x2000, w) == 0, "CASP into x3");
}

/* LDAPUR, LDAPURS* and STLUR at offsets either way; sp's within the red zone and above */
static void
scenario_rcpc2(void)
{
	long allocated = 0;

	for (int i = 0; i < 40000; i++) {
		const unsigned size = rnd() % 4, opc = rnd() % 4;
		const unsigned n = reg_choice(), t = reg_choice();
		if ((opc == 2 && size == 3) || (opc == 3 && size >= 2)) {
			continue;
		}
		/* (aligned, as LDAR and STLR on ARMv8.0 need; sp's no lower than its red zone, where a program may) */
		int64_t imm = (int64_t)(rnd() % 512) - 256;
		imm &= ~(int64_t)((1u << size) - 1);
		if (n == 31 && imm < -RED_ZONE) {
			imm = -imm - 8;
		}
		const uint32_t insn = 0x19000000u | size << 30 | opc << 22 | ((uint32_t)imm & 0x1ff) << 12 | n << 5 | t;
		struct state st;

		allocated++;
		draw(&st, n, imm);
		check(insn, &st, value(), imm);
	}
	printf("  %ld runs by trampoline, %ld natively, %ld refused (loads to xzr)\n", ran, ran_native, refused);
	CHECK(ran + refused == allocated && ran > 30000, "every LDAPUR and STLUR but a load to xzr has its trampoline");
}

/* LDAPR: LDAR in its place, the same size and registers */
static void
scenario_ldapr(void)
{
	for (unsigned size = 0; size < 4; size++) {
		const uint32_t ldapr = 0x38bfc000u | size << 30 | 3u << 5 | 7u;
		CHECK(gsi_lse_kind(ldapr) == GSI_LSE_RCPC, "LDAPR %08x", ldapr);
		CHECK(gsi_lse_inplace(ldapr) == (0x08dffc00u | size << 30 | 3u << 5 | 7u), "LDAR for %08x: %08x", ldapr,
		    gsi_lse_inplace(ldapr));
		CHECK(gsi_lse_tramp(ldapr, 0x1000, 0x2000, (uint32_t[GSI_LSE_WORDS]){ 0 }) == 0, "no trampoline for LDAPR");
	}
	/* (and none for what is not one: LDXR, a load, LDXP, SWP's neighbours that are not allocated) */
	static const uint32_t others[] = { 0x885f7c20, 0xb9400020, 0xc87f0c82, 0xb8a1d020, 0xb8a1a020 };
	for (unsigned i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		CHECK(gsi_lse_kind(others[i]) == GSI_LSE_NONE, "%08x is none", others[i]);
		CHECK(gsi_lse_inplace(others[i]) == 0, "%08x stays", others[i]);
	}
	/* the branch back out of reach: no trampoline */
	uint32_t w[GSI_LSE_WORDS];
	CHECK(gsi_lse_tramp(0xb8200020, 0x1000, 0x1000 + (128ull << 20), w) == 0, "a trampoline 128 MB away");
	CHECK(gsi_lse_tramp(0xb8200020, 0x1000, 0x1000 + (100ull << 20), w) != 0, "a trampoline 100 MB away");
	ran = 1;
	printf("  ok\n");
}

/*
 * many threads at one counter through trampolines (LDADD, and CAS in a loop), and at a pair of counters (CASP in a
 * loop, both halves added to at once): nothing lost, the halves never apart
 */
#define THREADS         6
#define ROUNDS          20000
static uint64_t counter __attribute__((aligned(64)));
static uint64_t pair[2] __attribute__((aligned(64)));
static uint32_t *thread_code[3];

static void *
worker(void *arg)
{
	const unsigned which = (unsigned)(uintptr_t)arg % 3;
	register uint64_t x1 __asm__("x1") = (uint64_t)&counter;
	register uint64_t x5 __asm__("x5") = (uint64_t)pair;

	for (int i = 0; i < ROUNDS; i++) {
		__asm__ volatile ("blr %2" : "+r"(x1), "+r"(x5) : "r"(thread_code[which])
		    : "x0", "x2", "x3", "x4", "x6", "x7", "x8", "x12", "x16", "x17", "x30", "memory", "cc");
	}
	return NULL;
}

/*
 * code: the trampoline's site (0: LDADDAL x2, x0, [x1] with x2 1; 1: a CAS loop, x0 the counter, CASAL x0, x3, [x1];
 * 2: a CASP loop, x0 and x1 the pair, CASPAL x0, x1, x2, x3, [x5])
 */
static uint32_t *
counter_code(int kind)
{
	uint32_t *c = mmap(NULL, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint32_t w[GSI_LSE_WORDS];
	unsigned k = 0, site;
	const int cas = kind == 1;

	if (kind == 2) {
		c[k++] = 0xa94004a0;                    /* ldp x0, x1, [x5] (torn or not: CASP has it right) */
		c[k++] = 0x91000402;                    /* 1: add x2, x0, #1 */
		c[k++] = 0x91000423;                    /* add x3, x1, #1 */
		c[k++] = 0xaa0003e6;                    /* mov x6, x0 */
		c[k++] = 0xaa0103e7;                    /* mov x7, x1 */
		site = k;
		c[k++] = 0;                             /* caspal x0, x1, x2, x3, [x5] */
		c[k++] = 0xca060008;                    /* eor x8, x0, x6 */
		c[k++] = 0xca07002c;                    /* eor x12, x1, x7 */
		c[k++] = 0xaa0c0108;                    /* orr x8, x8, x12 */
		c[k++] = 0xb5ffff08;                    /* cbnz x8, 1b */
	} else if (cas) {
		c[k++] = 0xf9400020;                    /* ldr x0, [x1] */
		c[k++] = 0x91000403;                    /* 1: add x3, x0, #1 */
		c[k++] = 0xaa0003e4;                    /* mov x4, x0 */
		site = k;
		c[k++] = 0;                             /* casal x0, x3, [x1] */
		c[k++] = 0xeb04001f;                    /* cmp x0, x4 */
		c[k++] = 0x54ffff81;                    /* b.ne 1b */
	} else {
		c[k++] = 0xd2800022;                    /* mov x2, #1 */
		site = k;
		c[k++] = 0;                             /* ldaddal x2, x0, [x1] */
	}
	c[k++] = 0xd65f03c0;                            /* ret */
	const uint32_t insn = kind == 2 ? 0x4860fca2 : cas ? 0xc8e0fc23 : 0xf8e20020;
	const unsigned n = gsi_lse_tramp(insn, (uint64_t)&c[site], (uint64_t)&c[64], w);
	CHECK(n != 0, "a trampoline for %08x", insn);
	memcpy(&c[64], w, 4 * n);
	c[site] = gsi_lse_b((uint64_t)&c[site], (uint64_t)&c[64]);
	__builtin___clear_cache((char *)c, (char *)c + PAGE);
	return c;
}

static void
scenario_threads(void)
{
	pthread_t th[THREADS];

	thread_code[0] = counter_code(0);
	thread_code[1] = counter_code(1);
	thread_code[2] = counter_code(2);
	counter = 0;
	pair[0] = pair[1] = 0;
	for (unsigned i = 0; i < THREADS; i++) {
		pthread_create(&th[i], NULL, worker, (void *)(uintptr_t)i);
	}
	for (unsigned i = 0; i < THREADS; i++) {
		pthread_join(th[i], NULL);
	}
	printf("  counter %llu of %u; pair %llu, %llu of %u\n", (unsigned long long)counter, THREADS / 3 * 2 * ROUNDS,
	    (unsigned long long)pair[0], (unsigned long long)pair[1], THREADS / 3 * ROUNDS);
	CHECK(counter == (uint64_t)THREADS / 3 * 2 * ROUNDS, "no increment lost");
	CHECK(pair[0] == (uint64_t)THREADS / 3 * ROUNDS && pair[1] == pair[0], "no increment of the pair lost");
	ran = 1;
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "ldop", scenario_ldop },
	{ "cas", scenario_cas },
	{ "casp", scenario_casp },
	{ "rcpc2", scenario_rcpc2 },
	{ "ldapr", scenario_ldapr },
	{ "threads", scenario_threads },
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
	struct sigaction sa = { .sa_sigaction = on_ill, .sa_flags = SA_SIGINFO };
	sigaction(SIGILL, &sa, NULL);
	has_lse = (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0;
	has_lrcpc2 = (getauxval(AT_HWCAP) & HWCAP_ILRCPC) != 0;
	printf("  the processor: LSE %s, LRCPC2 %s\n", has_lse ? "yes" : "no", has_lrcpc2 ? "yes" : "no");
	make_code();
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].fn();
			CHECK(ran > 0, "the scenario ran something");
			printf("%s %s\n", failures ? "FAIL" : "ok  ", argv[1]);
			return failures != 0;
		}
	}
	printf("no scenario %s\n", argv[1]);
	return 2;
}
