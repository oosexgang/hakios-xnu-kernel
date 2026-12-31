/*
 * The trampoline the kernel puts in place of FJCVTZS (ARMv8.3's JSCVT) on a core without it (gsi/kernel/gsi_lse.h,
 * gsi_lse_jscvt()). Built for aarch64 and run under qemu-aarch64 twice: with -cpu cortex-a53, an ARMv8.0 core, where
 * the trampoline must run without a trap (a SIGILL fails the test); and with -cpu max, where the processor also runs
 * FJCVTZS itself. Both against a model written from the architecture's FPToFixedJS with C's doubles (trunc and fmod,
 * exact): no bit of the double taken apart as the trampoline does. With -cpu max, the processor is the model's test.
 *
 * Each run is the one instruction with every register given -- x0 to x30, sp, NZCV, q0 to q31, FPSR, FPCR (FZ on and
 * off, the rounding mode any: FJCVTZS rounds toward zero whatever it is) -- and the code around must see them all as
 * they were but Wd (zero-extended), NZCV, FPSR's flags or-ed in, and the stack as it was but the trampoline's frame
 * below the red zone (Darwin's 128 bytes below sp, untouched).
 *
 *   gsi_jscvt_test SCENARIO         one scenario a process
 */
#define _GNU_SOURCE
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../gsi/kernel/gsi_lse.h"

#ifndef HWCAP_JSCVT
#define HWCAP_JSCVT     (1 << 13)
#endif

#define IOC     0x01u
#define IXC     0x10u
#define IDC     0x80u
#define FZ      (1u << 24)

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
	static const char msg[] = "  FAIL: SIGILL: the trampoline ran an instruction this core lacks\n";
	(void)si;
	(void)!write(1, msg, sizeof(msg) - 1);
	_exit(1);
}

/* ---- one instruction, with every register given ------------------------------------------------------------------ */

struct state {
	uint64_t x[31];         /* 0 */
	uint64_t sp;            /* 248 */
	uint64_t nzcv;          /* 256 */
	uint64_t host_sp;       /* 264 */
	uint64_t host_tpidr;    /* 272 */
	uint64_t fpsr;          /* 280 */
	uint64_t fpcr;          /* 288 */
	uint64_t host_fpcr;     /* 296 */
	uint64_t q[64] __attribute__((aligned(16)));    /* 304: q0 to q31, low and high halves */
};
_Static_assert(__builtin_offsetof(struct state, sp) == 248 && __builtin_offsetof(struct state, fpsr) == 280 &&
    __builtin_offsetof(struct state, host_fpcr) == 296 && __builtin_offsetof(struct state, q) == 304,
    "the harness's offsets");

#define PAGE            16384
#define SITE            256             /* the instruction's word in the page */
#define TRAMP           2048            /* the trampoline's */
static uint32_t *code;

static uint32_t ldp_x0(unsigned a, unsigned b, int off) { return 0xa9400000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | a; }
static uint32_t stp_x0(unsigned a, unsigned b, int off) { return 0xa9000000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | a; }
static uint32_t stp_sp(unsigned a, unsigned b, int off) { return 0xa9000000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static uint32_t ldp_sp(unsigned a, unsigned b, int off) { return 0xa9400000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static uint32_t stpd_sp(unsigned a, unsigned b, int off) { return 0x6d000000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static uint32_t ldpd_sp(unsigned a, unsigned b, int off) { return 0x6d400000u | ((uint32_t)(off / 8) & 0x7f) << 15 | b << 10 | 31u << 5 | a; }
static uint32_t ldpq_x0(unsigned a, unsigned b, int off) { return 0xad400000u | ((uint32_t)(off / 16) & 0x7f) << 15 | b << 10 | a; }
static uint32_t stpq_x0(unsigned a, unsigned b, int off) { return 0xad000000u | ((uint32_t)(off / 16) & 0x7f) << 15 | b << 10 | a; }
static uint32_t ldr_x0(unsigned t, int off) { return 0xf9400000u | (uint32_t)(off / 8) << 10 | t; }
static uint32_t str_x0(unsigned t, int off) { return 0xf9000000u | (uint32_t)(off / 8) << 10 | t; }

/*
 * The page: the host's registers kept (x19 to x30, d8 to d15, TPIDR_EL0, FPCR), TPIDR_EL0 the state's address, FPCR,
 * FPSR, q0 to q31, sp, NZCV and x0 to x30 the state's; the instruction (or the branch to its trampoline); x0 and x1
 * put below the red zone and the trampoline's frame, the state's address taken back, everything stored; the host's
 * put back.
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
	code[n++] = 0xd10283ff;                         /* sub sp, sp, #160 */
	for (unsigned r = 19; r < 31; r += 2) {
		code[n++] = stp_sp(r, r + 1, 8 * (int)(r - 19));
	}
	for (unsigned r = 8; r < 16; r += 2) {
		code[n++] = stpd_sp(r, r + 1, 96 + 8 * (int)(r - 8));
	}
	code[n++] = 0xd53bd041;                         /* mrs x1, tpidr_el0 */
	code[n++] = str_x0(1, 272);
	code[n++] = 0xd51bd040;                         /* msr tpidr_el0, x0 */
	code[n++] = 0x910003e1;                         /* mov x1, sp */
	code[n++] = str_x0(1, 264);
	code[n++] = 0xd53b4401;                         /* mrs x1, fpcr */
	code[n++] = str_x0(1, 296);
	code[n++] = ldr_x0(1, 288);
	code[n++] = 0xd51b4401;                         /* msr fpcr, x1 */
	code[n++] = ldr_x0(1, 280);
	code[n++] = 0xd51b4421;                         /* msr fpsr, x1 */
	for (unsigned r = 0; r < 32; r += 2) {
		code[n++] = ldpq_x0(r, r + 1, 304 + 16 * (int)r);
	}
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
	code[n++] = 0xd53b4421;                         /* mrs x1, fpsr */
	code[n++] = str_x0(1, 280);
	for (unsigned r = 0; r < 32; r += 2) {
		code[n++] = stpq_x0(r, r + 1, 304 + 16 * (int)r);
	}
	code[n++] = 0x910003e1;                         /* mov x1, sp */
	code[n++] = str_x0(1, 248);
	code[n++] = ldr_x0(1, 264);
	code[n++] = 0x9100003f;                         /* mov sp, x1 */
	code[n++] = ldr_x0(1, 296);
	code[n++] = 0xd51b4401;                         /* msr fpcr, x1 */
	code[n++] = ldr_x0(1, 272);
	code[n++] = 0xd51bd041;                         /* msr tpidr_el0, x1 */
	for (unsigned r = 8; r < 16; r += 2) {
		code[n++] = ldpd_sp(r, r + 1, 96 + 8 * (int)(r - 8));
	}
	for (unsigned r = 19; r < 31; r += 2) {
		code[n++] = ldp_sp(r, r + 1, 8 * (int)(r - 19));
	}
	code[n++] = 0x910283ff;                         /* add sp, sp, #160 */
	code[n++] = 0xd65f03c0;                         /* ret */
	if (n >= TRAMP) {
		printf("  FAIL: the harness's code reaches the trampoline's place\n");
		exit(1);
	}
}

static void
call(struct state *s)
{
	register uint64_t x0 __asm__("x0") = (uint64_t)s;

	__asm__ volatile ("blr %1" : "+r"(x0) : "r"(code)
	    : "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16",
	    "x17", "x18", "x30", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v16", "v17", "v18", "v19", "v20",
	    "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "memory", "cc");
}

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

/* ---- the model: FPToFixedJS with doubles ------------------------------------------------------------------------- */

static double
as_double(uint64_t bits)
{
	double d;
	memcpy(&d, &bits, 8);
	return d;
}

/* the result (zero-extended), NZCV, and the flags it raises */
static uint32_t
model(uint64_t bits, uint32_t fpcr, uint64_t *nzcv, uint32_t *flags)
{
	const double x = as_double(bits);

	*flags = 0;
	*nzcv = 0;
	if (isnan(x) || isinf(x)) {
		*flags = IOC;
		return 0;
	}
	if (fpclassify(x) == FP_SUBNORMAL && (fpcr & FZ)) {
		*flags = IDC;
		return 0;
	}
	const double t = trunc(x);
	double r = fmod(t, 4294967296.0);               /* (exact) */
	if (r < 0) {
		r += 4294967296.0;
	}
	const uint32_t result = (uint32_t)r;
	if (t < -2147483648.0 || t > 2147483647.0) {
		*flags = IOC;
	} else if (t != x) {
		*flags = IXC;
	} else if (!(x == 0 && signbit(x))) {
		*nzcv = 1ull << 30;
	}
	return result;
}

/* ---- the inputs -------------------------------------------------------------------------------------------------- */

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint64_t
next(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return rng;
}

static uint64_t
bits_of(double d)
{
	uint64_t b;
	memcpy(&b, &d, 8);
	return b;
}

/* the doubles of the edges: around 0, 1, 2^31, 2^32, 2^52, 2^53, 2^63, 2^64, 2^84, 2^85, the largest; the specials */
static uint64_t specials[256];
static unsigned nspecials;

static void
make_specials(void)
{
	static const int pow2[] = { 0, 1, 30, 31, 32, 33, 51, 52, 53, 62, 63, 64, 83, 84, 85, 1023 };
	unsigned n = 0;

	for (unsigned i = 0; i < sizeof(pow2) / sizeof(pow2[0]); i++) {
		const double p = ldexp(1.0, pow2[i]);
		const double near[] = { p, nextafter(p, 0), nextafter(p, INFINITY), p + 0.5, p - 0.5, p * 1.5, p + 1, p - 1 };
		for (unsigned j = 0; j < sizeof(near) / sizeof(near[0]) && n + 2 <= 240; j++) {
			specials[n++] = bits_of(near[j]);
			specials[n++] = bits_of(-near[j]);
		}
	}
	const uint64_t more[] = {
		0, 1ull << 63,                                  /* +0, -0 */
		1, (1ull << 63) | 1, 0x000fffffffffffffull,     /* denormals */
		0x8008000000000000ull,
		0x7ff0000000000000ull, 0xfff0000000000000ull,   /* infinities */
		0x7ff8000000000000ull, 0x7ff0000000000001ull,   /* quiet and signalling NaN */
		0xfff8000000000123ull, 0x7fefffffffffffffull,   /* the largest */
		bits_of(0.5), bits_of(-0.5), bits_of(0.999999999), bits_of(2147483647.75), bits_of(-2147483648.75),
	};
	for (unsigned i = 0; i < sizeof(more) / sizeof(more[0]) && n < 256; i++) {
		specials[n++] = more[i];
	}
	nspecials = n;
}

/* a double of any kind: a special, one of an exponent near the edges with random bits, or any bits */
static uint64_t
any_double(void)
{
	const uint64_t r = next();

	switch (r & 3) {
	case 0:
		return specials[(r >> 8) % nspecials];
	case 1:
	case 2: {
		static const unsigned exps[] = { 0, 1, 1020, 1022, 1023, 1024, 1050, 1053, 1054, 1055, 1074, 1075, 1076,
		    1085, 1086, 1087, 1106, 1107, 1108, 1200, 2046, 2047 };
		const uint64_t e = exps[(r >> 8) % (sizeof(exps) / sizeof(exps[0]))];
		return (next() & 0x800fffffffffffffull) | e << 52;
	}
	default:
		return next();
	}
}

/* ---- a run ------------------------------------------------------------------------------------------------------- */

static int has_jscvt;
static long ran, ran_native;
static uint8_t stack[8192] __attribute__((aligned(64)));
#define STACK_TOP       6144                    /* (sp's offset in it: the frame below, room above) */

/* the state of a run: every register random, Dn the double, FPSR some flags already, FPCR FZ and the rounding mode */
static void
make_state(struct state *s, unsigned n, uint64_t bits, uint32_t fpcr)
{
	for (unsigned r = 0; r < 31; r++) {
		s->x[r] = next();
	}
	for (unsigned r = 0; r < 64; r++) {
		s->q[r] = next();
	}
	s->q[2 * n] = bits;
	s->sp = (uint64_t)&stack[STACK_TOP];
	s->nzcv = next() & 0xf0000000ull;
	s->fpsr = next() & 0x9fu & ~(next() & 0x9fu);   /* (IOC, DZC, OFC, UFC, IXC, IDC: some) */
	s->fpcr = fpcr;
}

static void
fill_stack(uint64_t seed)
{
	for (unsigned i = 0; i < sizeof(stack); i++) {
		stack[i] = (uint8_t)(seed + i * 37);
	}
}

/* one run of insn (native or trampoline) from s0, its state after in s */
static void
run(int native, uint32_t insn, const struct state *s0, struct state *s)
{
	*s = *s0;
	if (native) {
		place_native(insn);
	} else if (place_trampoline(insn) == 0) {
		CHECK(0, "no trampoline for %08x", insn);
		return;
	}
	call(s);
}

/* insn's run against the model: Wd, NZCV, FPSR, and nothing else */
static void
check_run(const char *what, uint32_t insn, const struct state *s0, const struct state *s, uint64_t seed)
{
	const unsigned d = insn & 31, n = (insn >> 5) & 31;
	const uint64_t bits = s0->q[2 * n];
	uint64_t nzcv;
	uint32_t flags;
	const uint32_t want = model(bits, (uint32_t)s0->fpcr, &nzcv, &flags);

	for (unsigned r = 0; r < 31; r++) {
		const uint64_t w = r == d ? want : s0->x[r];
		CHECK(s->x[r] == w, "%s %08x of %016llx (FPCR %08llx): x%u %016llx, not %016llx", what, insn,
		    (unsigned long long)bits, (unsigned long long)s0->fpcr, r, (unsigned long long)s->x[r],
		    (unsigned long long)w);
	}
	CHECK(s->nzcv == nzcv, "%s %08x of %016llx (FPCR %08llx): NZCV %08llx, not %08llx", what, insn,
	    (unsigned long long)bits, (unsigned long long)s0->fpcr, (unsigned long long)s->nzcv,
	    (unsigned long long)nzcv);
	CHECK(s->fpsr == (s0->fpsr | flags), "%s %08x of %016llx (FPCR %08llx): FPSR %08llx, not %08llx", what, insn,
	    (unsigned long long)bits, (unsigned long long)s0->fpcr, (unsigned long long)s->fpsr,
	    (unsigned long long)(s0->fpsr | flags));
	CHECK(s->sp == s0->sp, "%s: sp moved", what);
	CHECK(memcmp(s->q, s0->q, sizeof(s->q)) == 0, "%s %08x: a vector register changed", what, insn);
	/* the stack: all as it was but the trampoline's frame (32 bytes below the red zone) and the harness's x0, x1 */
	for (unsigned i = 0; i < sizeof(stack); i++) {
		const int below = (int)STACK_TOP - (int)i;
		if ((below > GSI_LSE_RED && below <= GSI_LSE_RED + 32) || (below > 240 && below <= 256)) {
			continue;
		}
		if (stack[i] != (uint8_t)(seed + i * 37)) {
			CHECK(0, "%s %08x: the stack's byte at sp%+d written", what, insn, -below);
			break;
		}
	}
}

/* insn with s0: the trampoline against the model; with -cpu max, the processor too */
static void
one(uint32_t insn, const struct state *s0)
{
	struct state s;
	const uint64_t seed = next();

	fill_stack(seed);
	run(0, insn, s0, &s);
	check_run("trampoline", insn, s0, &s, seed);
	ran++;
	if (has_jscvt) {
		fill_stack(seed);
		run(1, insn, s0, &s);
		check_run("processor", insn, s0, &s, seed);
		ran_native++;
	}
}

static uint32_t
fjcvtzs(unsigned d, unsigned n)
{
	return 0x1e7e0000u | n << 5 | d;
}

/* ---- the scenarios ----------------------------------------------------------------------------------------------- */

/* every edge, FZ off and on, a rounding mode each time */
static void
scenario_edges(void)
{
	struct state s0;

	for (unsigned i = 0; i < nspecials; i++) {
		for (unsigned fz = 0; fz < 2; fz++) {
			const unsigned n = (unsigned)(next() % 32), d = (unsigned)(next() % 32);
			make_state(&s0, n, specials[i], (fz ? FZ : 0) | (uint32_t)(next() & 3) << 22);
			one(fjcvtzs(d, n), &s0);
		}
	}
}

/* every pair of registers (d 31: WZR, only NZCV), the doubles any */
static void
scenario_registers(void)
{
	struct state s0;

	for (unsigned d = 0; d < 32; d++) {
		for (unsigned n = 0; n < 32; n++) {
			make_state(&s0, n, any_double(), (next() & 1) ? FZ : 0);
			one(fjcvtzs(d, n), &s0);
		}
	}
}

/* random draws */
static void
scenario_random(void)
{
	struct state s0;

	for (unsigned i = 0; i < 20000; i++) {
		const unsigned n = (unsigned)(next() % 32), d = (unsigned)(next() % 32);
		make_state(&s0, n, any_double(), ((next() & 1) ? FZ : 0) | (uint32_t)(next() & 3) << 22);
		one(fjcvtzs(d, n), &s0);
	}
}

/* the model against facts known without it (a slip of the model would pass the rest where the processor is absent) */
static void
scenario_model(void)
{
	static const struct { double x; uint32_t want; int z; uint32_t flags; } fact[] = {
		{ 0.0, 0, 1, 0 }, { -0.0, 0, 0, 0 }, { 1.0, 1, 1, 0 }, { -1.0, 0xffffffff, 1, 0 },
		{ 2147483647.0, 0x7fffffff, 1, 0 }, { -2147483648.0, 0x80000000, 1, 0 },
		{ 2147483648.0, 0x80000000, 0, IOC }, { -2147483649.0, 0x7fffffff, 0, IOC },
		{ 4294967301.75, 5, 0, IOC }, { 2.5, 2, 0, IXC }, { -2.5, 0xfffffffe, 0, IXC },
		{ 1e21, 0xdea00000, 0, IOC }, { 19342813113834067.0 * 1073741824.0, 0, 0, IOC },
	};
	for (unsigned i = 0; i < sizeof(fact) / sizeof(fact[0]); i++) {
		uint64_t nzcv;
		uint32_t flags;
		const uint32_t got = model(bits_of(fact[i].x), 0, &nzcv, &flags);
		CHECK(got == fact[i].want && (nzcv != 0) == fact[i].z && flags == fact[i].flags,
		    "the model of %.17g: %08x Z %d flags %x", fact[i].x, got, nzcv != 0, flags);
	}
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "model", scenario_model },
	{ "edges", scenario_edges },
	{ "registers", scenario_registers },
	{ "random", scenario_random },
};

int
main(int argc, char **argv)
{
	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	struct sigaction sa = { .sa_sigaction = on_ill, .sa_flags = SA_SIGINFO };
	sigaction(SIGILL, &sa, NULL);
	has_jscvt = (getauxval(AT_HWCAP) & HWCAP_JSCVT) != 0;
	make_code();
	make_specials();
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].fn();
			printf("%s %s (%ld runs, %ld by the processor too%s)\n", failures ? "FAIL" : "ok  ", argv[1], ran,
			    ran_native, has_jscvt ? "" : ": it has no JSCVT");
			return failures != 0;
		}
	}
	printf("no scenario %s\n", argv[1]);
	return 2;
}
