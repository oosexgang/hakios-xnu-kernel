/*
 * The SIMD and floating-point instructions after ARMv8.0 an ARMv8.0 core lacks, as the stub does them, compiled as they
 * are: the half-precision arithmetic and FMLAL (arch/um/stub/a64fp16.h), FCMA, the dot product, RDM, SHA-512, SHA-3
 * and FJCVTZS (a64simd.h). Built for aarch64 and run under qemu-aarch64:
 *
 *   -cpu max          the processor has them. Encodings are drawn at random within each class of the ARM ARM's
 *                     (every field at random, unallocated ones too), operands at random with the special values among
 *                     them (zeros, infinities, quiet and signalling NaNs, denormals, the largest, ties), FPCR's
 *                     rounding mode, DN, FZ, FZ16 and AHP at random and FPSR's flags set before at random. Each runs
 *                     on the processor (a page of code made for it) and in the emulator from the same registers:
 *                     every register after it -- x0 .. x30, NZCV, v0 .. v31, FPSR, FPCR -- must be the same, and an
 *                     encoding the processor refuses (SIGILL) must be one the emulator says 0 to.
 *   -cpu cortex-a53   an ARMv8.0 core: the same draws trap, and the test's SIGILL handler hands each to the emulator
 *                     as the stub's does (the registers from the signal frame and back into it); the registers after
 *                     it must be those of the emulator called directly. That the emulator runs here at all says it
 *                     uses no instruction of the ones it does.
 *
 *   a64simd_test SCENARIO            one scenario a process
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <ucontext.h>

#include "../arch/um/stub/a64simd.h"

#ifndef HWCAP_FPHP
#define HWCAP_FPHP      (1 << 9)
#endif
#ifndef HWCAP_ASIMDFHM
#define HWCAP_ASIMDFHM  (1 << 23)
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

/* ---- the registers, and a page of code that runs one instruction with them --------------------------------------- */

struct state {
	uint64_t        x[31];
	uint64_t        nzcv, fpcr, fpsr;
	uint64_t        pad[2];
	__uint128_t     v[32];
};
_Static_assert(offsetof(struct state, nzcv) == 248, "layout");
_Static_assert(offsetof(struct state, v) == 288, "layout");

extern const uint32_t jit_begin[], jit_insn[], jit_end[];
__asm__(
	".arch_extension fp\n\t.arch_extension simd\n\t.text\n\t.balign 4\n"
	"jit_begin:\n\t"
	"stp x29, x30, [sp, #-112]!\n\tstp x19, x20, [sp, #16]\n\tstp x21, x22, [sp, #32]\n\t"
	"stp x23, x24, [sp, #48]\n\tstp x25, x26, [sp, #64]\n\tstp x27, x28, [sp, #80]\n\tstr x0, [sp, #96]\n\t"
	"ldr x1, [x0, #248]\n\tmsr nzcv, x1\n\tldr x1, [x0, #256]\n\tmsr fpcr, x1\n\tldr x1, [x0, #264]\n\tmsr fpsr, x1\n\t"
	"add x1, x0, #288\n\t"
	"ldp q0, q1, [x1, #0]\n\tldp q2, q3, [x1, #32]\n\tldp q4, q5, [x1, #64]\n\tldp q6, q7, [x1, #96]\n\t"
	"ldp q8, q9, [x1, #128]\n\tldp q10, q11, [x1, #160]\n\tldp q12, q13, [x1, #192]\n\tldp q14, q15, [x1, #224]\n\t"
	"ldp q16, q17, [x1, #256]\n\tldp q18, q19, [x1, #288]\n\tldp q20, q21, [x1, #320]\n\tldp q22, q23, [x1, #352]\n\t"
	"ldp q24, q25, [x1, #384]\n\tldp q26, q27, [x1, #416]\n\tldp q28, q29, [x1, #448]\n\tldp q30, q31, [x1, #480]\n\t"
	"ldp x2, x3, [x0, #16]\n\tldp x4, x5, [x0, #32]\n\tldp x6, x7, [x0, #48]\n\tldp x8, x9, [x0, #64]\n\t"
	"ldp x10, x11, [x0, #80]\n\tldp x12, x13, [x0, #96]\n\tldp x14, x15, [x0, #112]\n\tldp x16, x17, [x0, #128]\n\t"
	"ldp x18, x19, [x0, #144]\n\tldp x20, x21, [x0, #160]\n\tldp x22, x23, [x0, #176]\n\tldp x24, x25, [x0, #192]\n\t"
	"ldp x26, x27, [x0, #208]\n\tldp x28, x29, [x0, #224]\n\tldr x30, [x0, #240]\n\t"
	"ldr x1, [x0, #8]\n\tldr x0, [x0, #0]\n"
	"jit_insn:\n\t"
	"nop\n\t"
	"str x0, [sp, #-16]!\n\tldr x0, [sp, #112]\n\t"
	"str x1, [x0, #8]\n\tstp x2, x3, [x0, #16]\n\tstp x4, x5, [x0, #32]\n\tstp x6, x7, [x0, #48]\n\t"
	"stp x8, x9, [x0, #64]\n\tstp x10, x11, [x0, #80]\n\tstp x12, x13, [x0, #96]\n\tstp x14, x15, [x0, #112]\n\t"
	"stp x16, x17, [x0, #128]\n\tstp x18, x19, [x0, #144]\n\tstp x20, x21, [x0, #160]\n\tstp x22, x23, [x0, #176]\n\t"
	"stp x24, x25, [x0, #192]\n\tstp x26, x27, [x0, #208]\n\tstp x28, x29, [x0, #224]\n\tstr x30, [x0, #240]\n\t"
	"ldr x1, [sp]\n\tstr x1, [x0, #0]\n\tadd sp, sp, #16\n\t"
	"mrs x1, nzcv\n\tstr x1, [x0, #248]\n\tmrs x1, fpcr\n\tstr x1, [x0, #256]\n\tmrs x1, fpsr\n\tstr x1, [x0, #264]\n\t"
	"add x1, x0, #288\n\t"
	"stp q0, q1, [x1, #0]\n\tstp q2, q3, [x1, #32]\n\tstp q4, q5, [x1, #64]\n\tstp q6, q7, [x1, #96]\n\t"
	"stp q8, q9, [x1, #128]\n\tstp q10, q11, [x1, #160]\n\tstp q12, q13, [x1, #192]\n\tstp q14, q15, [x1, #224]\n\t"
	"stp q16, q17, [x1, #256]\n\tstp q18, q19, [x1, #288]\n\tstp q20, q21, [x1, #320]\n\tstp q22, q23, [x1, #352]\n\t"
	"stp q24, q25, [x1, #384]\n\tstp q26, q27, [x1, #416]\n\tstp q28, q29, [x1, #448]\n\tstp q30, q31, [x1, #480]\n\t"
	"msr fpcr, xzr\n\tmsr fpsr, xzr\n\t"
	"ldp x19, x20, [sp, #16]\n\tldp x21, x22, [sp, #32]\n\tldp x23, x24, [sp, #48]\n\tldp x25, x26, [sp, #64]\n\t"
	"ldp x27, x28, [sp, #80]\n\tldp x29, x30, [sp], #112\n\tret\n"
	"jit_end:\n");

static uint32_t *code;
static uint32_t *code_insn;
static int has_fp16, has_fhm;

static void
run_native(uint32_t insn, struct state *s)
{
	*code_insn = insn;
	__builtin___clear_cache((char *)code_insn, (char *)(code_insn + 1));
	((void (*)(struct state *))code)(s);
}

/* ---- the trap: the processor's SIGILL (an unallocated encoding; or, without FP16, every one of these) ---------- */

static volatile long sigills, trapped_done, trapped_declined;

/* the signal frame's FP and SIMD registers (Linux's struct fpsimd_context: magic, size, fpsr, fpcr, v0 .. v31) */
struct frame_fpsimd {
	uint32_t        magic, size;
	uint32_t        fpsr, fpcr;
	__uint128_t     v[32];
};

static struct frame_fpsimd *
fpsimd_of(ucontext_t *uc)
{
	uint8_t *p = (uint8_t *)uc->uc_mcontext.__reserved;

	for (size_t off = 0; off + 8 <= sizeof(uc->uc_mcontext.__reserved);) {
		const uint32_t magic = *(uint32_t *)(p + off), size = *(uint32_t *)(p + off + 4);

		if (magic == 0 || size == 0) {
			break;
		}
		if (magic == 0x46508001) {
			return (struct frame_fpsimd *)(p + off);
		}
		off += size;
	}
	return NULL;
}

static void
on_ill(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;
	mcontext_t *mc = &uc->uc_mcontext;

	(void)sig;
	(void)si;
	sigills++;
	if (!has_fp16) {
		/* as the stub: the registers from the signal frame, and back into it */
		struct frame_fpsimd *fp = fpsimd_of(uc);
		uint32_t fpsr = fp->fpsr, fpcr = fp->fpcr;
		uint64_t pstate = mc->pstate;
		const struct a64fp_regs r = {
			.x = (uint64_t *)mc->regs, .pstate = &pstate, .v = fp->v, .fpsr = &fpsr, .fpcr = &fpcr,
		};
		const uint32_t insn = *(uint32_t *)mc->pc;
		if (a64fp16_emulate(insn, &r) || a64simd_emulate(insn, &r)) {
			trapped_done++;
		} else {
			trapped_declined++;
		}
		mc->pstate = pstate;
		fp->fpsr = fpsr;
	}
	mc->pc += 4;
}

/* the emulator called directly, on a copy of the registers; 0 if it says the encoding is none of its */
static int
run_emulator(uint32_t insn, struct state *s)
{
	uint32_t fpsr = (uint32_t)s->fpsr, fpcr = (uint32_t)s->fpcr;
	const struct a64fp_regs r = { .x = s->x, .pstate = &s->nzcv, .v = s->v, .fpsr = &fpsr, .fpcr = &fpcr };
	const int done = a64fp16_emulate(insn, &r) || a64simd_emulate(insn, &r);

	__asm__ volatile (A64FP_ASM "msr fpcr, xzr\n\tmsr fpsr, xzr" : : : "memory");
	s->fpsr = fpsr;
	s->fpcr = fpcr;
	return done;
}

/* ---- the draws --------------------------------------------------------------------------------------------------- */

static uint64_t seed = 0x9e3779b97f4a7c15ull;

static uint64_t
rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed;
}

static const uint16_t specials[] = {
	0x0000, 0x8000, 0x7c00, 0xfc00, 0x7e00, 0xfe00, 0x7d00, 0xfd55, 0x7c01, 0x7e01, 0x0001, 0x8001, 0x03ff, 0x83ff,
	0x0400, 0x8400, 0x7bff, 0xfbff, 0x3c00, 0xbc00, 0x3800, 0x4000, 0xc000, 0x3555, 0x3e00, 0x4200, 0x0200, 0x0100,
	0x00ff, 0x7800, 0x7a00, 0x6400, 0x63ff, 0x3bff, 0x3c01, 0x1400, 0x0401, 0x3a00, 0xb800, 0x5640, 0xd640, 0x7801,
};

static uint16_t
half(void)
{
	const uint64_t k = rnd() % 8;

	if (k < 3) {
		return specials[rnd() % (sizeof(specials) / sizeof(specials[0]))];
	}
	if (k == 3) {
		/* an integer up to 1000, possibly and a half (exact in half: 11 bits) */
		const unsigned twice = (unsigned)(rnd() % 2002);
		const uint16_t sign = (rnd() & 1) ? 0x8000 : 0;
		if (twice == 0) {
			return sign;
		}
		const int top = 31 - __builtin_clz(twice);
		return (uint16_t)(sign | (uint32_t)(top - 1 + 15) << 10 | ((twice << (10 - top)) & 0x3ff));
	}
	return (uint16_t)rnd();
}

/* a single's or a double's bits: the special ones among them as among the halves */
static uint64_t
wide(int dbl)
{
	static const uint32_t ss[] = { 0, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00001, 0x7f800001, 0x7fa00000,
		0x00000001, 0x807fffff, 0x00800000, 0x7f7fffff, 0xff7fffff, 0x3f800000, 0xbf800000, 0x40000000, 0x3f000001 };
	static const uint64_t ds[] = { 0, 1ull << 63, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull,
		0xfff8000000000001ull, 0x7ff0000000000001ull, 0x7ff4000000000000ull, 1, 0x800fffffffffffffull,
		0x0010000000000000ull, 0x7fefffffffffffffull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
		0x3ff0000000000001ull };
	const uint64_t k = rnd() % 4;

	if (k == 0) {
		return dbl ? ds[rnd() % (sizeof(ds) / sizeof(ds[0]))] : ss[rnd() % (sizeof(ss) / sizeof(ss[0]))];
	}
	if (k == 1) {   /* near 1, of either sign: sums and products that round */
		return dbl ? (rnd() & (1ull << 63)) | (0x3fe0000000000000ull + (rnd() % (2ull << 52))) :
		    (uint32_t)((rnd() & 0x80000000u) | (0x3f000000u + (uint32_t)(rnd() % (2u << 23))));
	}
	return dbl ? rnd() : (uint32_t)rnd();
}

static void
draw(struct state *s, int fz16_ok)
{
	/* (with the last: a half's tie, and a bit below a double's last; rounded twice it is the tie, and wrongly even) */
	static const uint64_t xs[] = { 0, 1, ~0ull, 0x8000000000000000ull, 0x7fffffffffffffffull, 65504, 65520, 70000,
		0xffffffff, 0x80000000, 0x7fffffff, 12345, (uint64_t)-12345, 1ull << 40, (1ull << 62) | (1ull << 51) | 1,
		(uint64_t)-((1ll << 62) | (1ll << 51) | 1), (1ull << 63) | (1ull << 52) | 1, (1ull << 53) | (1ull << 42) | 1 };

	for (int i = 0; i < 31; i++) {
		s->x[i] = (rnd() % 3 == 0) ? xs[rnd() % (sizeof(xs) / sizeof(xs[0]))] : rnd() >> (rnd() % 64);
	}
	for (int i = 0; i < 32; i++) {
		const uint64_t k = rnd() % 4;
		__uint128_t v = 0;
		for (int l = 0; l < 8; l++) {
			if (k < 2) {
				v |= (__uint128_t)half() << (16 * l);
			} else if (k == 2 && l < 4) {
				v |= (__uint128_t)wide(0) << (32 * l);
			} else if (k == 3 && l < 2) {
				v |= (__uint128_t)wide(1) << (64 * l);
			}
		}
		s->v[i] = v;
	}
	s->nzcv = (rnd() & 15) << 28;
	s->fpcr = (rnd() & 3) << 22 | ((rnd() & 1) ? A64FP_DN : 0) | ((rnd() % 4 == 0) ? A64FP_FZ : 0) |
	    ((rnd() % 8 == 0) ? 1u << 26 : 0) | ((fz16_ok && rnd() % 4 == 0) ? A64FP_FZ16 : 0);
	s->fpsr = (rnd() % 4 == 0) ? (rnd() & 0x9f) : 0;
}

struct class {
	const char      *group;         /* the scenario's */
	const char      *name;
	uint32_t        mask, value;
	int             fhm;            /* FMLAL's: the processor may lack FHM though it has FP16 */
	uint32_t        mostly_zero;    /* fields an encoding of the class has zero but for 1 draw in 8 */
};

/* every class of the ARM ARM's with FP16 or FHM forms: the mask's bits are the value's, the rest drawn */
static const struct class classes[] = {
	{ "scalar", "fp 1-source", 0xffe07c00, 0x1ee04000, 0, 0x00100000 },
	{ "scalar", "fp 2-source", 0xffe00c00, 0x1ee00800, 0, 0 },
	{ "scalar", "fp compare", 0xffe0fc00, 0x1ee02000, 0, 0x00000007 },
	{ "scalar", "fp immediate", 0xffe01c00, 0x1ee01000, 0, 0x000003e0 },
	{ "scalar", "fp conditional compare", 0xffe00c00, 0x1ee00400, 0, 0 },
	{ "scalar", "fp conditional select", 0xffe00c00, 0x1ee00c00, 0, 0 },
	{ "scalar", "fp 3-source", 0xffc00000, 0x1fc00000, 0, 0 },
	{ "scalar", "fp <-> integer", 0x7fe0fc00, 0x1ee00000, 0, 0 },
	{ "scalar", "fp <-> fixed point", 0x7fe00000, 0x1ec00000, 0, 0x00060000 },
	{ "vector", "three same", 0x9f60c400, 0x0e400400, 0, 0 },
	{ "vector", "scalar three same", 0xdf60c400, 0x5e400400, 0, 0 },
	{ "vector", "two-register misc.", 0x9f7e0c00, 0x0e780800, 0, 0 },
	{ "vector", "scalar two-register misc.", 0xdf7e0c00, 0x5e780800, 0, 0 },
	{ "vector", "scalar pairwise", 0xff7e0c00, 0x5e300800, 0, 0 },
	{ "vector", "across lanes max/min nm", 0xbf7ffc00, 0x0e30c800, 0, 0 },
	{ "vector", "across lanes max/min", 0xbf7ffc00, 0x0e30f800, 0, 0 },
	{ "element", "by element", 0x9fc00400, 0x0f000000, 0, 0 },
	{ "element", "scalar by element", 0xdfc00400, 0x5f000000, 0, 0 },
	{ "element", "fmov (vector, immediate)", 0xbff8fc00, 0x0f00fc00, 0, 0 },
	{ "element", "fixed-point conversions (vector)", 0x9fff0400, 0x0f000400, 0, 0 },
	{ "element", "fixed-point conversions (scalar)", 0xdfff0400, 0x5f000400, 0, 0 },
	{ "fmlal", "fmlal", 0xbf60fc00, 0x0e20ec00, 1, 0 },
	{ "fmlal", "fmlal2", 0xbf60fc00, 0x2e20cc00, 1, 0 },
	{ "fmlal", "fmlal (by element)", 0x9fc03400, 0x0f800000, 1, 0 },
	{ "fcma", "fcadd", 0xbf20ec00, 0x2e00e400, 0, 0 },
	{ "fcma", "fcmla", 0xbf20e400, 0x2e00c400, 0, 0 },
	{ "fcma", "fcmla (by element)", 0xbf009400, 0x2f001000, 0, 0 },
	{ "integer", "sdot, udot", 0x9fe0fc00, 0x0e809400, 0, 0 },
	{ "integer", "sdot, udot (by element)", 0x9fc0f400, 0x0f80e000, 0, 0 },
	{ "integer", "sqrdmlah, sqrdmlsh", 0xbf20f400, 0x2e008400, 0, 0 },
	{ "integer", "sqrdmlah, sqrdmlsh (scalar)", 0xff20f400, 0x7e008400, 0, 0 },
	{ "integer", "sqrdmlah, sqrdmlsh (by element)", 0xbf00d400, 0x2f00d000, 0, 0 },
	{ "integer", "sqrdmlah, sqrdmlsh (scalar, by element)", 0xff00d400, 0x7f00d000, 0, 0 },
	{ "integer", "sha512h, sha512h2, sha512su1, rax1", 0xffe0f000, 0xce608000, 0, 0 },
	{ "integer", "sha512su0", 0xfffffc00, 0xcec08000, 0, 0 },
	{ "integer", "eor3, bcax", 0xffc08000, 0xce000000, 0, 0 },
	{ "integer", "xar", 0xffe00000, 0xce800000, 0, 0 },
	{ "jscvt", "fjcvtzs", 0xfffffc00, 0x1e7e0000, 0, 0 },
};

/*
 * A double as JavaScript's numbers are, for FJCVTZS: integers and halves about every edge of the 32 bits (2^31 either
 * way, 2^32, 2^52, 2^63, 2^84, where the low 32 bits of the integer part run out), fractions of either sign below 1,
 * zeros, denormals, infinities and NaNs, and any bits
 */
static uint64_t
js_double(void)
{
	/* (the edges as powers of two; the test is built with general registers only, so the doubles are made of bits) */
	static const unsigned edges[] = { 0, 1, 10, 31, 32, 52, 53, 63, 64, 84, 85, 1000 };
	static const uint64_t bits[] = { 0, 1ull << 63, 1, 0x800fffffffffffffull, 0x7ff0000000000000ull,
		0xfff0000000000000ull, 0x7ff8000000000000ull, 0xfff4000000000001ull, 0x7fefffffffffffffull,
		0x3fe0000000000000ull, 0xbfefffffffffffffull, 0x0010000000000000ull, 0x41dfffffffc00000ull,
		0xc1e0000000000000ull, 0xc1e0000000100000ull, 0x41e0000000000000ull };
	const uint64_t k = rnd() % 8, sign = (rnd() & 1) ? 1ull << 63 : 0;

	if (k == 0) {
		return bits[rnd() % (sizeof(bits) / sizeof(bits[0]))];
	}
	if (k == 1) {
		return rnd();
	}
	if (k == 2) {
		/* below 1: 2^-61 .. 1 */
		return sign | (uint64_t)(1022 - rnd() % 61) << 52 | (rnd() & ((1ull << 52) - 1));
	}
	/* twice the value: an edge (2^p, or an integer below 2000), an integer or two off it, a half off that */
	const unsigned p = edges[rnd() % (sizeof(edges) / sizeof(edges[0]))];
	unsigned __int128 twice = k == 3 ? (unsigned __int128)(rnd() % 2000) << 1 :
	    p >= 120 ? (unsigned __int128)1 << 120 : (unsigned __int128)1 << (p + 1);
	const int off = (int)(rnd() % 5) - 2;
	twice = off < 0 && twice < (unsigned __int128)(-2 * off) ? 0 : twice + (__int128)(2 * off);
	twice += rnd() % 3 == 0;
	if (twice == 0) {
		return sign;
	}
	/* twice the value is 2^t and below: the value's exponent t - 1 (and 1000's edge: 2^1000 by the exponent alone) */
	int t = 127;
	while (!((twice >> t) & 1)) {
		t--;
	}
	const uint64_t mant = (uint64_t)(t >= 52 ? twice >> (t - 52) : twice << (52 - t)) & ((1ull << 52) - 1);
	const unsigned e = (unsigned)(t - 1 + 1023) + (p == 1000 && k != 3 ? 1000 - 120 : 0);
	return sign | (uint64_t)e << 52 | mant;
}

/* an encoding of the class, made one the draw is about where the class's space has others too */
static int
encoding(const struct class *k, uint32_t *insn)
{
	uint32_t i = k->value | ((uint32_t)rnd() & ~k->mask);

	if (rnd() % 8 != 0) {
		i &= ~k->mostly_zero;
	}
	if (k->mask == 0xffe07c00 && (((i >> 15) & 63) == 4 || ((i >> 15) & 63) == 5)) {
		return 0;       /* FCVT of a half to single or double: ARMv8.0's */
	}
	if ((k->mask == 0x9fc00400 || k->mask == 0xdfc00400) && rnd() % 4 != 0) {
		static const uint32_t ops[] = { 1, 5, 9 };     /* (FMLA, FMLS, FMUL, FMULX: the class's FP16 forms) */
		i = (i & ~0xf000u) | ops[rnd() % 3] << 12;
	}
	if (k->mask == 0x9fc00400 && !((i >> 29) & 1) && ((i >> 12) & 15) == 15) {
		return 0;       /* SUDOT (by element): I8MM's */
	}
	if (k->mask == 0x7fe00000 && rnd() % 8 != 0) {
		/* SCVTF, UCVTF, FCVTZS, FCVTZU (and a scale a 32-bit one has) */
		static const uint32_t forms[] = { 0x00000, 0x10000, 0x20000, 0x30000 };
		const uint32_t f = forms[rnd() % 4];
		i = (i & ~0x1f0000u) | (f >= 0x20000 ? f : 0x180000u | f);
		if (!(i >> 31)) {
			i |= 0x8000;
		}
	}
	if (k->mask == 0x9fff0400 || k->mask == 0xdfff0400) {
		/* immh 001x, immb at random; SCVTF/UCVTF or FCVTZS/FCVTZU */
		i = (i & ~0x00ff0000u) | (0x10u | (uint32_t)(rnd() & 15)) << 16;
		i = (i & ~0xf800u) | ((rnd() & 1) ? 0x1cu : 0x1fu) << 11;
	}
	if (k->mask == 0x9fc03400) {
		i = (i & ~0x8000u) | ((i >> 29) & 1) << 15;     /* (the 2 forms' U is the opcode's top bit) */
	}
	*insn = i;
	return 1;
}

/*
 * Encodings of the classes that are later extensions' (ARMv9.5's FAMINMAX, FP8's FSCALE, FDOT and FMLALL, ARMv9.6's
 * FPRCVT): a processor that has them (QEMU's max) does them, the emulator must not
 */
static int
other_extension(const struct class *k, uint32_t i)
{
	const unsigned u = (i >> 29) & 1, a = (i >> 23) & 1, op3 = (i >> 11) & 7, op4 = (i >> 12) & 15;

	if (k->mask == 0x9f60c400) {
		return (a && op3 == 3) || (u && a && op3 == 7);
	}
	if (k->mask == 0x9fc00400 || k->mask == 0xdfc00400) {
		return op4 != 1 && op4 != 5 && op4 != 9;
	}
	if (k->mask == 0x7fe0fc00) {
		return ((i >> 19) & 3) != 0 && ((i >> 16) & 7) >= 2;
	}
	return 0;
}

static int
same_state(const struct state *a, const struct state *b, char *why, size_t len)
{
	for (int i = 0; i < 31; i++) {
		if (a->x[i] != b->x[i]) {
			snprintf(why, len, "x%d %016llx, emulated %016llx", i, (unsigned long long)a->x[i],
			    (unsigned long long)b->x[i]);
			return 0;
		}
	}
	if (a->nzcv != b->nzcv || a->fpcr != b->fpcr || (a->fpsr & 0x0800009f) != (b->fpsr & 0x0800009f)) {
		snprintf(why, len, "nzcv %llx fpcr %llx fpsr %llx, emulated %llx %llx %llx", (unsigned long long)a->nzcv,
		    (unsigned long long)a->fpcr, (unsigned long long)a->fpsr, (unsigned long long)b->nzcv,
		    (unsigned long long)b->fpcr, (unsigned long long)b->fpsr);
		return 0;
	}
	for (int i = 0; i < 32; i++) {
		if (a->v[i] != b->v[i]) {
			snprintf(why, len, "v%d %016llx%016llx, emulated %016llx%016llx", i,
			    (unsigned long long)(a->v[i] >> 64), (unsigned long long)a->v[i],
			    (unsigned long long)(b->v[i] >> 64), (unsigned long long)b->v[i]);
			return 0;
		}
	}
	return 1;
}

static void
print_operands(const struct state *s, uint32_t insn)
{
	const unsigned d = insn & 31, n = (insn >> 5) & 31, m = (insn >> 16) & 31;

	printf("       before: fpcr %llx fpsr %llx nzcv %llx; v%u %016llx%016llx v%u %016llx%016llx v%u %016llx%016llx\n",
	    (unsigned long long)s->fpcr, (unsigned long long)s->fpsr, (unsigned long long)s->nzcv,
	    d, (unsigned long long)(s->v[d] >> 64), (unsigned long long)s->v[d],
	    n, (unsigned long long)(s->v[n] >> 64), (unsigned long long)s->v[n],
	    m, (unsigned long long)(s->v[m] >> 64), (unsigned long long)s->v[m]);
}

/* one class: draws, each on the processor (or trapped) and in the emulator */
static void
run_class(const struct class *k, int draws)
{
	long done = 0, refused = 0, others = 0;

	for (int t = 0; t < draws; t++) {
		uint32_t insn;
		if (!encoding(k, &insn)) {
			continue;
		}
		struct state before, hw, emu;
		draw(&before, has_fp16);
		if (strcmp(k->group, "jscvt") == 0 && rnd() % 8 != 0) {
			const unsigned n = (insn >> 5) & 31;
			before.v[n] = (before.v[n] >> 64) << 64 | js_double();
		}
		hw = before;
		emu = before;
		const long ills = sigills, declined = trapped_declined;
		run_native(insn, &hw);
		const int emulated = run_emulator(insn, &emu);
		const int refused_here = has_fp16 ? sigills != ills : trapped_declined != declined;
		char why[160];

		if (k->fhm && has_fp16 && !has_fhm) {
			continue;       /* (FP16 without FHM: the processor's refusal is not the encoding's) */
		}
		if (other_extension(k, insn)) {
			others++;
			CHECK(!emulated, "%s: %08x, a later extension's, done by the emulator", k->name, insn);
			continue;
		}
		if (refused_here) {
			refused++;
			CHECK(!emulated, "%s: %08x refused by the processor, done by the emulator", k->name, insn);
			continue;
		}
		done++;
		if (!emulated) {
			CHECK(0, "%s: %08x done by the processor, not by the emulator", k->name, insn);
			continue;
		}
		if (!same_state(&hw, &emu, why, sizeof(why))) {
			CHECK(0, "%s: %08x: %s", k->name, insn, why);
			if (failures <= 20) {
				print_operands(&before, insn);
			}
		}
	}
	printf("  %-34s %6ld done, %5ld refused, %5ld later extensions'\n", k->name, done, refused, others);
	CHECK(done > draws / 20, "%s: hardly any encoding done (%ld)", k->name, done);
}

static void
setup(void)
{
	has_fp16 = (getauxval(AT_HWCAP) & HWCAP_FPHP) != 0;
	has_fhm = (getauxval(AT_HWCAP) & HWCAP_ASIMDFHM) != 0;
	const size_t len = (size_t)((const char *)jit_end - (const char *)jit_begin);
	code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (code == MAP_FAILED) {
		perror("mmap");
		exit(2);
	}
	memcpy(code, jit_begin, len);
	code_insn = code + (jit_insn - jit_begin);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_ill;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGILL, &sa, NULL);
	printf("  the processor: %s\n", has_fp16 ? (has_fhm ? "FP16 and FHM: compared with it" : "FP16: compared with it") :
	    "no FP16: each one trapped and emulated, compared with the emulator called directly");
}

static void
scenario(const char *group, int draws)
{
	for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
		if (strcmp(classes[i].group, group) == 0) {
			seed = 0x9e3779b97f4a7c15ull * (uint64_t)(i + 1);
			run_class(&classes[i], draws);
		}
	}
}

static void scenario_scalar(void) { scenario("scalar", 6000); }
static void scenario_vector(void) { scenario("vector", 6000); }
static void scenario_element(void) { scenario("element", 6000); }
static void scenario_fmlal(void) { scenario("fmlal", 6000); }
static void scenario_fcma(void) { scenario("fcma", 6000); }
static void scenario_integer(void) { scenario("integer", 6000); }
static void scenario_jscvt(void) { scenario("jscvt", 20000); }

/* the trap's way, which the draws take only without FP16: the emulator's registers are the signal frame's */
static void
scenario_trapped(void)
{
	if (has_fp16) {
		printf("  (the processor has FP16: nothing traps)\n");
		return;
	}
	CHECK(trapped_done == 0, "traps before");
	seed = 1;
	run_class(&classes[1], 1000);
	CHECK(trapped_done > 400, "the instructions trapped and were done: %ld", trapped_done);
}

static const struct {
	const char *name;
	void (*fn)(void);
} scenarios[] = {
	{ "scalar", scenario_scalar },
	{ "vector", scenario_vector },
	{ "element", scenario_element },
	{ "fmlal", scenario_fmlal },
	{ "fcma", scenario_fcma },
	{ "integer", scenario_integer },
	{ "jscvt", scenario_jscvt },
	{ "trapped", scenario_trapped },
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
	setup();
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
