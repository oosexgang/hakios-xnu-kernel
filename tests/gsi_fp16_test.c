/*
 * The trampolines the kernel puts in place of ARMv8.2's half-precision instructions on a core without them
 * (gsi/kernel/gsi_fp16.h), and of the timer's reads it made traps (gsi_lse.h's gsi_lse_counter()). Built for aarch64
 * and run under qemu-aarch64 twice: with -cpu cortex-a53, an ARMv8.0 core, where a trampoline must run without a trap (a
 * SIGILL fails the test) and is held against the stub's emulation of the instruction (gsi/stub/a64fp16.h); and with
 * -cpu max, where the processor runs each instruction itself, against which both the trampoline and the emulation are
 * held -- the processor is the emulation's test, which the Cortex-A53's run then stands on.
 *
 * Each run is one instruction with every register given -- x0 to x30, sp, NZCV, q0 to q31 of halves of every kind but
 * the signalling NaN, FPSR some flags already, FPCR's rounding mode, FZ and DN any (FZ16 and AHP clear, as Darwin's
 * threads have them: gsi_fp16.h) -- and the code around must see them all as the instruction leaves them, the stack as it
 * was but the trampoline's frame below the red zone (Darwin's 128 bytes below sp, untouched). The registers are drawn
 * alike and apart, so that a destination is a source as often as not.
 *
 * The signalling NaN on its own: what gsi_fp16.h documents of it (a NaN where the instruction's is, any; FMAXNM's and
 * FMINNM's number or NaN; IOC raised) and nothing else different.
 *
 *   gsi_fp16_test SCENARIO          one scenario a process
 *   gsi_fp16_test words FILE        the words of FILE (hex, one a line: those of a shared cache, say), each from
 *                                   twenty states
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../gsi/kernel/gsi_lse.h"
#include "../gsi/stub/a64fp16.h"

#ifndef HWCAP_FPHP
#define HWCAP_FPHP      (1 << 9)
#endif

#define IOC     0x01u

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
	(void)si;
	static const char msg[] = "  FAIL: SIGILL: the trampoline ran an instruction this core lacks\n";
	(void)!write(1, msg, sizeof(msg) - 1);
	_exit(1);
}

/* ---- one instruction, with every register given (gsi_jscvt_test.c's harness) -------------------------------------- */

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
#define SITE            256
#define TRAMP           2048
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

static int
is_nan(uint16_t h)
{
	return (h & 0x7c00) == 0x7c00 && (h & 0x3ff) != 0;
}

static int
is_snan(uint16_t h)
{
	return is_nan(h) && !(h & 0x200);
}

/* a half of any kind: an edge, a number near 1, a tiny one, a large one, any bits; a signalling NaN only if asked */
static uint16_t
any_half(int snan)
{
	static const uint16_t edges[] = {
		0x0000, 0x8000, 0x0001, 0x8001, 0x03ff, 0x83ff, 0x0400, 0x8400, 0x0200, 0x3c00, 0xbc00, 0x3800, 0xb800,
		0x3bff, 0x3c01, 0x7bff, 0xfbff, 0x7c00, 0xfc00, 0x7e00, 0xfe00, 0x7e01, 0xffff, 0x3555, 0x4000, 0x4200,
		0x4500, 0x5640, 0x7800, 0x77ff, 0x7a00, 0x6000, 0x6400, 0x5bff, 0x5c00, 0x3e00, 0xbe00, 0x0c00, 0x1400,
	};
	const uint64_t r = next();
	uint16_t h;

	switch (r & 7) {
	case 0:
	case 1:
		h = edges[(r >> 8) % (sizeof(edges) / sizeof(edges[0]))];
		break;
	case 2:
	case 3:
		h = (uint16_t)(((r >> 8) & 0x83ff) | ((12 + (r >> 20) % 7) << 10));    /* 2^-3 to 2^3 */
		break;
	case 4:
		h = (uint16_t)(((r >> 8) & 0x83ff) | (((r >> 20) % 3) << 10));          /* denormal, the least normals */
		break;
	case 5:
		h = (uint16_t)(((r >> 8) & 0x83ff) | ((28 + (r >> 20) % 3) << 10));    /* near the largest */
		break;
	default:
		h = (uint16_t)(r >> 8);
		break;
	}
	if (!snan && is_snan(h)) {
		h |= 0x200;
	}
	if (snan && (r >> 40) % 3 == 0) {
		h = (uint16_t)(0x7c00 | ((r >> 44) & 0x8000) | (1 + (r >> 48) % 0x1ff));  /* signalling */
	}
	return h;
}

static uint64_t
four_halves(int snan)
{
	return (uint64_t)any_half(snan) | (uint64_t)any_half(snan) << 16 | (uint64_t)any_half(snan) << 32 |
	       (uint64_t)any_half(snan) << 48;
}

/* an integer for a conversion to half: small ones of either sign, ones near 2^16, any bits */
static uint64_t
any_int(void)
{
	const uint64_t r = next();

	switch (r & 3) {
	case 0:
		return (uint64_t)(int64_t)((int32_t)(r >> 8) >> 16);
	case 1:
		return (uint64_t)(int64_t)(int32_t)(65504 + (int32_t)((r >> 8) % 64) - 32) * ((r >> 30) & 1 ? 1 : -1);
	case 2:
		return (r >> 8) & 0xffff;
	default:
		return next();
	}
}

static uint8_t stack[8192] __attribute__((aligned(64)));
#define STACK_TOP       6144

/* every register random; the vector registers halves; FPCR's rounding mode, FZ and DN any */
static void
make_state(struct state *s, int snan)
{
	for (unsigned r = 0; r < 31; r++) {
		s->x[r] = any_int();
	}
	for (unsigned r = 0; r < 64; r++) {
		s->q[r] = four_halves(snan);
	}
	s->sp = (uint64_t)&stack[STACK_TOP];
	s->nzcv = next() & 0xf0000000ull;
	s->fpsr = next() & 0x0800009fu & ~(next() & 0x0800009fu);       /* (IOC .. IDC, QC: some) */
	s->fpcr = (next() & 3) << 22 | (next() & 1) << 24 | (next() & 1) << 25;
}

static void
fill_stack(uint64_t seed)
{
	for (unsigned i = 0; i < sizeof(stack); i++) {
		stack[i] = (uint8_t)(seed + i * 37);
	}
}

/* ---- a run ------------------------------------------------------------------------------------------------------- */

static int has_fp16;
static long ran, ran_native, ran_model, unmodelled;
static int relaxed;             /* (the signalling NaN's scenario: gsi_fp16.h's documented differences let through) */
static int relaxed_maxnm;

/* the emulation of insn from s0, into s: 0 if it has none */
static int
model(uint32_t insn, const struct state *s0, struct state *s)
{
	uint64_t x[32];
	__uint128_t v[32];
	uint32_t fpsr = (uint32_t)s0->fpsr, fpcr = (uint32_t)s0->fpcr;
	uint64_t pstate = s0->nzcv;

	*s = *s0;
	memcpy(x, s0->x, sizeof(s0->x));
	x[31] = 0;
	memcpy(v, s0->q, sizeof(v));
	const struct a64fp_regs r = { .x = x, .pstate = &pstate, .v = v, .fpsr = &fpsr, .fpcr = &fpcr };
	const int done = a64fp16_emulate(insn, &r);
	__asm__ volatile ("msr fpcr, xzr\n\tmsr fpsr, xzr" ::: "memory");
	memcpy(s->x, x, sizeof(s->x));
	memcpy(s->q, v, sizeof(v));
	s->nzcv = pstate;
	s->fpsr = fpsr;
	return done;
}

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

static int
lanes_alike(uint64_t got, uint64_t want)
{
	for (unsigned i = 0; i < 4; i++) {
		const uint16_t g = (uint16_t)(got >> (16 * i)), w = (uint16_t)(want >> (16 * i));
		if (g != w && !(relaxed && ((is_nan(g) && is_nan(w)) || (relaxed_maxnm && (is_nan(g) || is_nan(w)))))) {
			return 0;
		}
	}
	return 1;
}

static void
compare(const char *what, uint32_t insn, const struct state *s0, const struct state *got, const struct state *want,
    uint64_t seed)
{
	for (unsigned r = 0; r < 31; r++) {
		CHECK(got->x[r] == want->x[r], "%s %08x (FPCR %08llx): x%u %016llx, not %016llx", what, insn,
		    (unsigned long long)s0->fpcr, r, (unsigned long long)got->x[r], (unsigned long long)want->x[r]);
	}
	CHECK(got->sp == want->sp, "%s %08x: sp moved", what, insn);
	CHECK(got->nzcv == want->nzcv, "%s %08x (FPCR %08llx): NZCV %08llx, not %08llx", what, insn,
	    (unsigned long long)s0->fpcr, (unsigned long long)got->nzcv, (unsigned long long)want->nzcv);
	if (relaxed) {
		CHECK((got->fpsr & ~IOC) == (want->fpsr & ~IOC) && (got->fpsr & IOC) >= (want->fpsr & IOC),
		    "%s %08x (FPCR %08llx): FPSR %08llx, not %08llx", what, insn, (unsigned long long)s0->fpcr,
		    (unsigned long long)got->fpsr, (unsigned long long)want->fpsr);
	} else {
		CHECK(got->fpsr == want->fpsr, "%s %08x (FPCR %08llx): FPSR %08llx, not %08llx", what, insn,
		    (unsigned long long)s0->fpcr, (unsigned long long)got->fpsr, (unsigned long long)want->fpsr);
	}
	for (unsigned r = 0; r < 64; r++) {
		if (!lanes_alike(got->q[r], want->q[r])) {
			const unsigned v = r / 2;
			CHECK(0, "%s %08x (FPCR %08llx): q%u %016llx%016llx, not %016llx%016llx (n %016llx%016llx, m "
			    "%016llx%016llx)", what, insn, (unsigned long long)s0->fpcr, v,
			    (unsigned long long)got->q[2 * v + 1], (unsigned long long)got->q[2 * v],
			    (unsigned long long)want->q[2 * v + 1], (unsigned long long)want->q[2 * v],
			    (unsigned long long)s0->q[2 * ((insn >> 5) & 31) + 1], (unsigned long long)s0->q[2 * ((insn >> 5) & 31)],
			    (unsigned long long)s0->q[2 * ((insn >> 16) & 31) + 1], (unsigned long long)s0->q[2 * ((insn >> 16) & 31)]);
			break;
		}
	}
	/* the stack: all as it was but the trampoline's frame (below the red zone) and the harness's x0, x1 */
	for (unsigned i = 0; i < sizeof(stack); i++) {
		const int below = (int)STACK_TOP - (int)i;
		if ((below > GSI_LSE_RED && below <= GSI_LSE_RED + 16 * 8) || (below > 240 && below <= 256)) {
			continue;
		}
		if (stack[i] != (uint8_t)(seed + i * 37)) {
			CHECK(0, "%s %08x: the stack's byte at sp%+d written%s", what, insn, -below,
			    below > 0 && below <= GSI_LSE_RED ? " (the red zone)" : "");
			break;
		}
	}
}

/* insn with s0: by the processor (-cpu max) or the emulation, the emulation against the processor, the trampoline */
static void
one(uint32_t insn, const struct state *s0)
{
	struct state want, got, emulated;
	const uint64_t seed = next();
	const int modelled = model(insn, s0, &emulated);

	if (has_fp16) {
		fill_stack(seed);
		run(1, insn, s0, &want);
		ran_native++;
		if (modelled) {
			const int r = relaxed;
			relaxed = 0;
			fill_stack(seed);
			compare("emulation", insn, s0, &emulated, &want, seed);
			relaxed = r;
			ran_model++;
		}
	} else if (modelled) {
		fill_stack(seed);
		want = emulated;
	} else {
		unmodelled++;
		return;
	}
	fill_stack(seed);
	run(0, insn, s0, &got);
	compare("trampoline", insn, s0, &got, &want, seed);
	ran++;
}

/* ---- the instructions -------------------------------------------------------------------------------------------- */

static unsigned reg(void) { return (unsigned)(next() % 32); }

/* the scalar ones, each kind: (an even draw of the kinds) */
static uint32_t
scalar_insn(void)
{
	const unsigned d = reg(), n = reg(), m = reg(), a = reg(), cond = (unsigned)(next() % 16);

	switch (next() % 12) {
	case 0: {
		static const unsigned ops[] = { 0x00, 0x01, 0x08, 0x09, 0x10, 0x11, 0x18, 0x19, 0x04, 0x05 };
		const unsigned op = ops[next() % 10];                    /* rmode:opcode: FCVT{N,P,M,Z}{S,U}, FCVTA{S,U} */
		return (unsigned)(next() & 1) << 31 | 0x1ee00000u | op << 16 | n << 5 | d;
	}
	case 1:
		return (unsigned)(next() & 1) << 31 | 0x1ee00000u | (2u + (unsigned)(next() & 1)) << 16 | n << 5 | d;
	case 2:
		return (unsigned)(next() & 1) << 31 | 0x1ee00000u | (6u + (unsigned)(next() & 1)) << 16 | n << 5 | d;
	case 3: {
		static const unsigned ops[] = { 0, 1, 2, 3, 8, 9, 10, 11, 12, 14, 15 };
		return 0x1ee04000u | ops[next() % 11] << 15 | n << 5 | d;
	}
	case 4: {
		const unsigned opc2 = (unsigned)(next() % 4) << 3;      /* FCMP, FCMP #0, FCMPE, FCMPE #0 */
		return 0x1ee02000u | ((opc2 & 8) ? 0 : m) << 16 | n << 5 | opc2;
	}
	case 5:
		return 0x1ee01000u | (unsigned)(next() % 256) << 13 | d;
	case 6:
		return 0x1ee00400u | m << 16 | cond << 12 | n << 5 | (unsigned)(next() & 1) << 4 | (unsigned)(next() & 15);
	case 7:
		return 0x1ee00800u | m << 16 | (unsigned)(next() % 9) << 12 | n << 5 | d;
	case 8:
		return 0x1ee00c00u | m << 16 | cond << 12 | n << 5 | d;
	case 9:
		return 0x1fc00000u | (unsigned)(next() & 1) << 21 | m << 16 | (unsigned)(next() & 1) << 15 | a << 10 |
		       n << 5 | d;
	case 10:
		return 0x5e79d800u | (unsigned)(next() & 1) << 29 | n << 5 | d;
	default:
		return 0x1ee00800u | m << 16 | (unsigned)(next() % 9) << 12 | n << 5 | d;
	}
}

/* U:a:opcode of the three registers' that gsi_fp16.h does */
static const unsigned three_same[] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0e, 0x0f,
	0x10, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x1a, 0x1c, 0x1d, 0x1e,
};

static uint32_t
three_insn(unsigned which)
{
	const unsigned u = (which >> 4) & 1, a = (which >> 3) & 1, op = which & 7;

	return 0x0e400400u | (unsigned)(next() & 1) << 30 | u << 29 | a << 23 | reg() << 16 | op << 11 | reg() << 5 | reg();
}

static uint32_t
elem_insn(void)
{
	static const unsigned ops[][2] = { { 0, 1 }, { 0, 5 }, { 0, 9 }, { 1, 9 } };  /* FMLA, FMLS, FMUL, FMULX */
	const unsigned *o = ops[next() % 4], lane = (unsigned)(next() % 8);

	return 0x0f000000u | (unsigned)(next() & 1) << 30 | o[0] << 29 | (lane & 2) << 20 | (lane & 1) << 20 |
	       (unsigned)(next() % 16) << 16 | o[1] << 12 | (lane >> 2) << 11 | reg() << 5 | reg();
}

/* U:a:opcode of the two registers' that gsi_fp16.h does */
static const unsigned two_misc[] = {
	0x18, 0x19, 0x38, 0x39, 0x58, 0x59, 0x79, 0x7f, 0x5a, 0x5b, 0x5c, 0x7a, 0x7b, 0x1d, 0x5d, 0x2c, 0x2d, 0x2e,
	0x6c, 0x6d, 0x2f, 0x6f,
};

static uint32_t
misc_insn(unsigned which)
{
	return 0x0e780800u | (unsigned)(next() & 1) << 30 | ((which >> 6) & 1) << 29 | ((which >> 5) & 1) << 23 |
	       (which & 31) << 12 | reg() << 5 | reg();
}

/* ---- the scenarios ----------------------------------------------------------------------------------------------- */

static void
scenario_scalar(void)
{
	struct state s0;

	for (unsigned i = 0; i < 30000; i++) {
		make_state(&s0, 0);
		one(scalar_insn(), &s0);
	}
}

/* every immediate of FMOV Hd and of FMOV Vd.4H/8H */
static void
scenario_immediate(void)
{
	struct state s0;

	for (unsigned imm = 0; imm < 256; imm++) {
		make_state(&s0, 0);
		one(0x1ee01000u | imm << 13 | reg(), &s0);
		for (unsigned q = 0; q < 2; q++) {
			make_state(&s0, 0);
			one(0x0f00fc00u | q << 30 | (imm >> 5) << 16 | (imm & 31) << 5 | reg(), &s0);
		}
	}
}

static void
scenario_three(void)
{
	struct state s0;

	for (unsigned i = 0; i < 24000; i++) {
		make_state(&s0, 0);
		one(three_insn(three_same[i % (sizeof(three_same) / sizeof(three_same[0]))]), &s0);
	}
}

static void
scenario_element(void)
{
	struct state s0;

	for (unsigned i = 0; i < 12000; i++) {
		make_state(&s0, 0);
		one(elem_insn(), &s0);
	}
}

static void
scenario_misc(void)
{
	struct state s0;

	for (unsigned i = 0; i < 22000; i++) {
		make_state(&s0, 0);
		one(misc_insn(two_misc[i % (sizeof(two_misc) / sizeof(two_misc[0]))]), &s0);
	}
}

/* a destination that is each source, every combination of three registers among four */
static void
scenario_aliases(void)
{
	struct state s0;
	static const unsigned pick[] = { 0, 16, 17, 31 };

	for (unsigned i = 0; i < 64; i++) {
		const unsigned d = pick[i & 3], n = pick[(i >> 2) & 3], m = pick[(i >> 4) & 3];
		const uint32_t insns[] = {
			0x1ee02800u | m << 16 | n << 5 | d,                     /* FADD Hd, Hn, Hm */
			0x1fc00000u | m << 16 | n << 10 | n << 5 | d,           /* FMADD Hd, Hn, Hm, Hn */
			0x4e400c00u | m << 16 | n << 5 | d,                     /* FMLA Vd.8H, Vn.8H, Vm.8H */
			0x4e401400u | m << 16 | n << 5 | d,                     /* FADD Vd.8H */
			0x6e401400u | m << 16 | n << 5 | d,                     /* FADDP Vd.8H */
			0x4f001000u | (m & 15) << 16 | n << 5 | d | 1u << 11,   /* FMLA Vd.8H, Vn.8H, Vm.H[4] */
			0x6ef9f800u | n << 5 | d,                               /* FSQRT Vd.8H */
			0x2ef9b800u | n << 5 | d,                               /* FCVTZU Vd.4H */
		};
		for (unsigned j = 0; j < sizeof(insns) / sizeof(insns[0]); j++) {
			make_state(&s0, 0);
			one(insns[j], &s0);
		}
	}
}

/* the signalling NaN: gsi_fp16.h's documented differences, and nothing else */
static void
scenario_snan(void)
{
	struct state s0;

	relaxed = 1;
	for (unsigned i = 0; i < 20000; i++) {
		uint32_t insn;
		switch (i % 4) {
		case 0:
			insn = scalar_insn();
			break;
		case 1:
			insn = three_insn(three_same[next() % (sizeof(three_same) / sizeof(three_same[0]))]);
			break;
		case 2:
			insn = elem_insn();
			break;
		default:
			insn = misc_insn(two_misc[next() % (sizeof(two_misc) / sizeof(two_misc[0]))]);
			break;
		}
		/* (FMAXNM, FMINNM and their pairwise forms: a number or a NaN) */
		const unsigned s2 = (insn >> 12) & 15;
		relaxed_maxnm = ((insn & 0x7fe00c00u) == 0x1ee00800u && (s2 == 6 || s2 == 7)) ||
		    ((insn & 0x9f60c400u) == 0x0e400400u && ((insn >> 11) & 7) == 0);
		make_state(&s0, 1);
		one(insn, &s0);
	}
	relaxed = relaxed_maxnm = 0;
}

/* what is not done here, and what is not half precision: no trampoline */
static void
scenario_refused(void)
{
	static const uint32_t not_ours[] = {
		0x1e202800u,    /* FADD Sd */
		0x1e602800u,    /* FADD Dd */
		0x1ee24000u,    /* FCVT Sd, Hn: ARMv8.0's */
		0x1ee2c000u,    /* FCVT Dd, Hn */
		0x1e23c000u,    /* FCVT Hd, Sn */
		0x0e217800u,    /* FCVTL */
		0x0e216800u,    /* FCVTN */
		0x4e20d400u,    /* FADD Vd.4S */
		0x0ef9b800u,    /* FCVTZS Vd.4H: left as a trap */
		0x0ef9d800u,    /* FRECPE Vd.4H */
		0x2ef9d800u,    /* FRSQRTE Vd.4H */
		0x0e79a800u,    /* FCVTNS Vd.4H */
		0x5f001000u,    /* FMLA Hd, Hn, Vm.H[0] (scalar by element) */
		0x1ec20000u,    /* SCVTF Hd, Wn, #fbits (fixed point) */
		0x0e20ec00u,    /* FMLAL */
		0x0e402c00u,    /* (FP16 three same U0 a0 101: unallocated) */
		0x1ee3c000u,    /* (FCVT Hd, Hn: unallocated) */
	};
	for (unsigned i = 0; i < sizeof(not_ours) / sizeof(not_ours[0]); i++) {
		uint32_t w[GSI_LSE_WORDS];
		CHECK(gsi_lse_tramp(not_ours[i], 0x1000000, 0x1000400, w) == 0, "%08x has a trampoline", not_ours[i]);
	}
	/* (the kinds, as the kernel's page fill reads them) */
	CHECK(gsi_lse_kind(0x1ee02800u) == GSI_LSE_FP16 && gsi_lse_kind(0x4e401400u) == GSI_LSE_FP16 &&
	    gsi_lse_kind(0x1e202800u) == GSI_LSE_NONE, "the kinds");
	/* (a branch back out of reach: none) */
	uint32_t w[GSI_LSE_WORDS];
	CHECK(gsi_lse_tramp(0x1ee02800u, 0x10000000, 0x10000000 + (200ull << 20), w) == 0, "a trampoline out of reach");
}

/* the timer's reads the kernel made udf: CNTVCT scaled, CNTFRQ the kernel's frequency; every register, nothing else */
static uint64_t
counter(void)
{
	uint64_t v;
	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(v) :: "memory");
	return v;
}

static void
scenario_counter(void)
{
	static const uint64_t scales[][3] = { { 12, 13, 24000000 }, { 125, 3, 24000000 }, { 1, 1, 26000000 } };

	for (unsigned s = 0; s < 3; s++) {
		gsi_lse_time.num = scales[s][0];
		gsi_lse_time.den = scales[s][1];
		gsi_lse_time.freq = scales[s][2];
		for (unsigned t = 0; t < 32; t++) {
			for (unsigned kind = 0; kind < 3; kind++) {
				const uint32_t insn = GSI_LSE_UDF_COUNTER | kind << 5 | t;
				struct state s0, got;
				const uint64_t seed = next();
				make_state(&s0, 0);
				fill_stack(seed);
				const uint64_t c0 = counter();
				run(0, insn, &s0, &got);
				const uint64_t c1 = counter();
				struct state want = s0;
				if (t != 31) {
					const uint64_t n = scales[s][0], d = scales[s][1];
					const uint64_t lo = (c0 / d) * n + (c0 % d) * n / d, hi = (c1 / d) * n + (c1 % d) * n / d;
					if (kind == 2) {
						want.x[t] = scales[s][2];
					} else {
						CHECK(got.x[t] >= lo && got.x[t] <= hi, "the counter %llu, not within %llu .. %llu",
						    (unsigned long long)got.x[t], (unsigned long long)lo, (unsigned long long)hi);
						want.x[t] = got.x[t];
					}
				}
				compare("counter", insn, &s0, &got, &want, seed);
				ran++;
			}
		}
	}
	/* (no scale known: a trap) */
	gsi_lse_time.freq = 0;
	uint32_t w[GSI_LSE_WORDS];
	CHECK(gsi_lse_tramp(GSI_LSE_UDF_COUNTER | 5, 0x1000000, 0x1000400, w) == 0, "a counter's trampoline with no scale");
}

/* (gsi_fp16_test words FILE) each of the file's words the trampolines take, twenty times */
static const char *words_file;

static void
scenario_words(void)
{
	FILE *f = words_file != NULL ? fopen(words_file, "r") : NULL;
	char line[64];
	struct state s0;
	long words = 0, refused = 0;

	CHECK(f != NULL, "words: no file");
	while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
		const uint32_t insn = (uint32_t)strtoul(line, NULL, 16);
		uint32_t w[GSI_LSE_WORDS];
		if (gsi_lse_kind(insn) != GSI_LSE_FP16 || gsi_lse_tramp(insn, 0x1000000, 0x1000400, w) == 0) {
			refused++;
			continue;
		}
		words++;
		for (unsigned i = 0; i < 20; i++) {
			make_state(&s0, 0);
			one(insn, &s0);
		}
	}
	if (f != NULL) {
		fclose(f);
	}
	printf("words: %ld done, %ld not\n", words, refused);
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "scalar", scenario_scalar },
	{ "immediate", scenario_immediate },
	{ "three", scenario_three },
	{ "element", scenario_element },
	{ "misc", scenario_misc },
	{ "aliases", scenario_aliases },
	{ "snan", scenario_snan },
	{ "refused", scenario_refused },
	{ "counter", scenario_counter },
	{ "words", scenario_words },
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
	has_fp16 = (getauxval(AT_HWCAP) & HWCAP_FPHP) != 0;
	make_code();
	words_file = argc > 2 ? argv[2] : NULL;
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].fn();
			printf("%s %s (%ld runs, %ld by the processor too, %ld emulations held against it, %ld not emulated%s)\n",
			    failures ? "FAIL" : "ok  ", argv[1], ran, ran_native, ran_model, unmodelled,
			    has_fp16 ? "" : ": it has no FP16");
			return failures != 0;
		}
	}
	printf("no scenario %s\n", argv[1]);
	return 2;
}
